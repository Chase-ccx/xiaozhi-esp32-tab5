#include "tab5_audio_dsp.h"

#include <cmath>
#include <cstring>

#include <esp_log.h>

#define TAG "Tab5AudioDsp"

namespace {

// 软限幅：超过 knee 之后用三次曲线把峰值压回 ±1.0，避免 int16 回绕成爆音。
constexpr float kSoftClipKnee = 0.82f;
constexpr float kFullScale = 32767.0f;

inline int16_t SoftClip(int32_t x) {
    float v = static_cast<float>(x) / kFullScale;
    const float a = std::fabs(v);
    if (a <= kSoftClipKnee) {
        return static_cast<int16_t>(x);
    }
    // 把 [knee,∞) 映射到 [knee,1)，斜率在 knee 处保持 1，避免可闻的折点。
    const float over = a - kSoftClipKnee;
    const float span = 1.0f - kSoftClipKnee;
    float mapped = kSoftClipKnee + span * std::tanh(over / span);
    if (mapped > 1.0f) {
        mapped = 1.0f;
    }
    if (v < 0.0f) {
        mapped = -mapped;
    }
    return static_cast<int16_t>(std::lround(mapped * kFullScale));
}

}  // namespace

Tab5AudioDsp::~Tab5AudioDsp() { Close(); }

bool Tab5AudioDsp::Open(uint32_t sample_rate, uint8_t channels, uint8_t bits_per_sample) {
    Close();
    sample_rate_ = sample_rate;
    channels_ = channels;

    // ---- EQ：小喇叭"微笑曲线" ----------------------------------------------
    // Tab5 是单只小口径喇叭，60~120Hz 根本推不动，只会白耗功率并让中频发糊，
    // 所以低频补偿不能放在 100Hz 以下，必须抬到它真正能推动空气的 150~250Hz。
    // 这组参数是离线算过频响的（见 verify_response.py 的 candidate C）：
    //   高通 80Hz 切次低频 / 低架 240Hz +4.5dB 给厚度 / 峰值 800Hz -1.5dB 去闷 /
    //   峰值 2.9kHz +2.5dB 提清晰度 / 高架 7.2kHz +2dB 补空气感。
    // 120~260Hz 平均 +3.0dB，300~3000Hz 语音主体 +0.5dB，最大提升 +3.8dB @142Hz。
    eq_para_[0] = {.filter_type = ESP_AE_EQ_FILTER_HIGH_PASS, .fc = 80,  .q = 0.70f, .gain = 0.0f};
    eq_para_[1] = {.filter_type = ESP_AE_EQ_FILTER_LOW_SHELF, .fc = 240, .q = 0.80f, .gain = low_shelf_db_};
    eq_para_[2] = {.filter_type = ESP_AE_EQ_FILTER_PEAK,      .fc = 800, .q = 1.00f, .gain = -1.5f};
    eq_para_[3] = {.filter_type = ESP_AE_EQ_FILTER_PEAK,      .fc = 2900,.q = 1.20f, .gain = presence_db_};
    eq_para_[4] = {.filter_type = ESP_AE_EQ_FILTER_HIGH_SHELF,.fc = 7200,.q = 0.70f, .gain = air_db_};

    eq_cfg_.sample_rate = sample_rate;
    eq_cfg_.channel = channels;
    eq_cfg_.bits_per_sample = bits_per_sample;
    eq_cfg_.filter_num = kEqFilterNum;
    eq_cfg_.para = eq_para_;
    if (esp_ae_eq_open(&eq_cfg_, &eq_) != ESP_AE_ERR_OK || eq_ == nullptr) {
        ESP_LOGE(TAG, "EQ open failed");
        Close();
        return false;
    }

    // ---- DRC：把 TTS 的平均电平抬起来，同时留住顶上的余量 -------------------
    // 曲线是「输入 dB -> 输出 dB」：
    //   -20dB 以下保持 unity（不动），-20dB 以上按 5:1 压，
    //   所以 0dBFS 输入被压到 -16dBFS。
    // 再叠加 makeup_gain(+6dB)：小信号净 +6dB（明显变响），
    // 满幅信号落到 -10dBFS——这里特意多留了余量，因为后面还有 +3.76dB 的 EQ
    // 峰值提升（142Hz），加完是 -6.2dBFS，离软限幅拐点（-1.72dBFS）还有 4.5dB。
    // 注：x 全部取整数，规避 esp_audio_effects v1.4.3 之前「曲线点排序时把
    // float 坐标截断成 int」导致曲线错乱的问题（我们锁的是 ~1.3.0）。
    drc_points_[0] = {.x = -100.0f, .y = -100.0f};
    drc_points_[1] = {.x = -40.0f, .y = -40.0f};
    drc_points_[2] = {.x = -20.0f, .y = -20.0f};
    drc_points_[3] = {.x = 0.0f, .y = -16.0f};

    drc_para_.point = drc_points_;
    drc_para_.point_num = kDrcPointNum;
    drc_para_.makeup_gain = makeup_db_;
    drc_para_.knee_width = 3.0f;
    drc_para_.attack_time = 8;
    drc_para_.release_time = 200;
    // 官方文档要求 hold_time "better less than attack_time and release_time"，
    // 所以这里取 5ms，不跟 attack(8ms) 打架。
    drc_para_.hold_time = 5;

    drc_cfg_.sample_rate = sample_rate;
    drc_cfg_.channel = channels;
    drc_cfg_.bits_per_sample = bits_per_sample;
    drc_cfg_.drc_para = drc_para_;
    if (esp_ae_drc_open(&drc_cfg_, &drc_) != ESP_AE_ERR_OK || drc_ == nullptr) {
        ESP_LOGE(TAG, "DRC open failed");
        Close();
        return false;
    }

    buffer_.reserve(kChunkSamples * channels);
    ESP_LOGI(TAG, "Opened: %uHz ch=%u bit=%u, eq=%d bands, makeup=%.1fdB",
             static_cast<unsigned>(sample_rate), channels, bits_per_sample, kEqFilterNum,
             static_cast<double>(makeup_db_));
    return true;
}

void Tab5AudioDsp::Close() {
    if (eq_ != nullptr) {
        esp_ae_eq_close(eq_);
        eq_ = nullptr;
    }
    if (drc_ != nullptr) {
        esp_ae_drc_close(drc_);
        drc_ = nullptr;
    }
}

const int16_t* Tab5AudioDsp::Process(const int16_t* in, int samples) {
    if (in == nullptr || samples <= 0) {
        return in;
    }

    // 无论效果器是否成功打开，都先拷贝一份：esp_codec_dev_write() 在启用软件音量时
    // 会“原地”改写传入缓冲（其注释明确要求输入可写），所以绝不能把上游的 const 指针
    // 直接透传出去。
    const size_t total = static_cast<size_t>(samples) * (channels_ ? channels_ : 1);
    buffer_.resize(total);
    std::memcpy(buffer_.data(), in, total * sizeof(int16_t));
    if (!IsOpen()) {
        return buffer_.data();
    }

    int16_t* pcm = buffer_.data();

    // 分块处理，避免一次性长缓冲带来的 cache/时延抖动；效果器内部支持任意帧长。
    //
    // 顺序是「先压后塑形」：DRC → EQ → 软限幅。
    // 反过来的 EQ → DRC 虽然也是常见做法，但 3.8dB 的低频提升会先把接近满幅的
    // 信号推过 0dBFS，而 esp_ae_eq 内部处理的是 int16，超出的部分当场就被截掉，
    // 后面再压缩也救不回来。先让 DRC 把满幅压到 -10dBFS 腾出空间，EQ 的提升就
    // 落在这段空间里（-10 + 3.8 = -6.2dBFS），全程不会产生中间级削波。
    const int chunk = kChunkSamples;
    int offset = 0;
    while (offset < samples) {
        const int n = (samples - offset) < chunk ? (samples - offset) : chunk;
        int16_t* frame = pcm + static_cast<size_t>(offset) * channels_;
        if (drc_ != nullptr) {
            esp_ae_drc_process(drc_, static_cast<uint32_t>(n), frame, frame);
        }
        if (eq_ != nullptr) {
            esp_ae_eq_process(eq_, static_cast<uint32_t>(n), frame, frame);
        }
        offset += n;
    }

    ApplySoftClip(pcm, samples);
    return pcm;
}

void Tab5AudioDsp::ApplySoftClip(int16_t* data, int samples) {
    const size_t total = static_cast<size_t>(samples) * channels_;
    for (size_t i = 0; i < total; ++i) {
        data[i] = SoftClip(data[i]);
    }
}

void Tab5AudioDsp::SetMakeupGain(float db) {
    if (db < -10.0f) db = -10.0f;
    if (db > 10.0f) db = 10.0f;
    makeup_db_ = db;
    if (drc_ != nullptr) {
        esp_ae_drc_set_makeup_gain(drc_, db);
    }
}

void Tab5AudioDsp::SetLowShelfGain(float db) {
    low_shelf_db_ = db;
    esp_ae_eq_filter_para_t para = eq_para_[1];
    para.gain = db;
    eq_para_[1] = para;
    if (eq_ != nullptr) {
        esp_ae_eq_set_filter_para(eq_, 1, &para);
    }
}

void Tab5AudioDsp::SetHighShelfGain(float db) {
    air_db_ = db;
    esp_ae_eq_filter_para_t para = eq_para_[4];
    para.gain = db;
    eq_para_[4] = para;
    if (eq_ != nullptr) {
        esp_ae_eq_set_filter_para(eq_, 4, &para);
    }
}

void Tab5AudioDsp::SetBassPresence(float low_shelf_db, float presence_db, float air_db) {
    SetLowShelfGain(low_shelf_db);
    SetHighShelfGain(air_db);
    presence_db_ = presence_db;
    esp_ae_eq_filter_para_t para = eq_para_[3];
    para.gain = presence_db;
    eq_para_[3] = para;
    if (eq_ != nullptr) {
        esp_ae_eq_set_filter_para(eq_, 3, &para);
    }
}

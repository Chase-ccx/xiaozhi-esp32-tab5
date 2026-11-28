#ifndef _TAB5_AUDIO_DSP_H
#define _TAB5_AUDIO_DSP_H

#include <cstdint>
#include <vector>

#include "esp_ae_drc.h"
#include "esp_ae_eq.h"

// Tab5 输出侧"听感增强"处理链：
//   DRC（压缩 + 响度补偿）-> EQ（微笑曲线）-> 软限幅
//
// 顺序说明：DRC 在前是有意的。esp_ae_eq 按 int16 处理，若先做 +3.8dB 的 EQ 提升，
// 接近满幅的语音会在 EQ 内部就被截断（会产生很脏的失真，且后面救不回来）。
// 先让 DRC 把满幅压到 -10dBFS，EQ 的提升就落在腾出来的空间里。
//
// 只处理单声道 16bit PCM。原因：Tab5 的 EnableOutput() 用的是 channel=1，
// esp_codec_dev 的 i2s data_if 会把它改写成 channel=2 + channel_mask=slot0，
// 也就是只有 slot0 有波形；这里若擅自改成双声道/复制样本，
// 对 BTL 差分功放（L+ / R-）反而是相减，可能直接没声音。
// 所以电平靠 DRC + EQ 拿，不靠"复制成立体声"。
class Tab5AudioDsp {
public:
    Tab5AudioDsp() = default;
    ~Tab5AudioDsp();

    bool Open(uint32_t sample_rate, uint8_t channels, uint8_t bits_per_sample);
    void Close();
    bool IsOpen() const { return eq_ != nullptr && drc_ != nullptr; }

    // 输入不被修改；返回内部缓冲区指针（已处理）。samples = 每通道帧数。
    const int16_t* Process(const int16_t* in, int samples);

    // 运行时调音入口（音量界面/调试用）
    void SetMakeupGain(float db);
    void SetLowShelfGain(float db);
    void SetHighShelfGain(float db);
    void SetBassPresence(float low_shelf_db, float presence_db, float air_db);

private:
    static constexpr int kEqFilterNum = 5;
    static constexpr int kChunkSamples = 2048;

    void ApplySoftClip(int16_t* data, int samples);

    esp_ae_eq_handle_t eq_ = nullptr;
    esp_ae_drc_handle_t drc_ = nullptr;

    esp_ae_eq_filter_para_t eq_para_[kEqFilterNum] = {};
    esp_ae_eq_cfg_t eq_cfg_ = {};

    static constexpr int kDrcPointNum = 4;
    esp_ae_drc_curve_point drc_points_[kDrcPointNum] = {};
    esp_ae_drc_para_t drc_para_ = {};
    esp_ae_drc_cfg_t drc_cfg_ = {};

    std::vector<int16_t> buffer_;
    uint32_t sample_rate_ = 0;
    uint8_t channels_ = 0;

    // 默认值按"单只小口径喇叭 + 24kHz Opus 语音"调，频响已用 verify_response.py 离线验算：
    // 120~260Hz 平均 +3.0dB（厚度），300~3000Hz 语音主体 +0.5dB，峰值 +3.8dB @142Hz。
    // makeup 给 6dB：配合 DRC 曲线（0dBFS→-13dBFS + 6dB = -7dBFS），
    // 离软限幅拐点 -1.7dBFS 还有 5dB 余量，所以 "更响但不破音"。
    float low_shelf_db_ = 4.5f;
    float presence_db_ = 2.5f;
    float air_db_ = 2.0f;
    float makeup_db_ = 6.0f;
};

#endif  // _TAB5_AUDIO_DSP_H

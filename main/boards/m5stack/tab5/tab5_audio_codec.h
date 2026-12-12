#ifndef _TAB5_AUDIO_CODEC_H
#define _TAB5_AUDIO_CODEC_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

#include "audio_codec.h"
#include <esp_codec_dev.h>
#include <esp_codec_dev_defaults.h>

#include "tab5_audio_dsp.h"
#include "tab5_usb_audio.h"


class Tab5AudioCodec : public AudioCodec {
private:
    const audio_codec_data_if_t* data_if_ = nullptr;
    const audio_codec_ctrl_if_t* out_ctrl_if_ = nullptr;
    const audio_codec_if_t* out_codec_if_ = nullptr;
    const audio_codec_ctrl_if_t* in_ctrl_if_ = nullptr;
    const audio_codec_if_t* in_codec_if_ = nullptr;
    const audio_codec_gpio_if_t* gpio_if_ = nullptr;

    esp_codec_dev_handle_t output_dev_ = nullptr;
    bool tx_dev_open_ = false;
    int tx_channels_ = 1;
    std::vector<int16_t> tx_buffer_;
    esp_codec_dev_handle_t input_dev_ = nullptr;

    // 输出侧听感处理链（EQ + DRC + 软限幅），见 tab5_audio_dsp.h。
    // 只在"用板载小喇叭"时启用；走 USB 音响时整链旁路，见 Write()。
    Tab5AudioDsp dsp_;

    // USB 音响（UAC 1.0）输出通道，见 tab5_usb_audio.h
    Tab5UsbAudio usb_;

    // 板载功放 SPK_EN 开关，由板级代码注入（PI4IOE1 P1，codec 类拿不到 io expander）
    std::function<void(bool)> speaker_enable_cb_;

    // 软件音量：喇叭通道的全部衰减都在 PCM 上做，ES8388 的 DAC 数字音量固定在 0dB。
    // 只用硬件寄存器时 0x00..0xC0 覆盖 96dB，落到 20%~80% 只剩两三个真实台阶，
    // 再被 DSP 里固定的 +6dB 补偿抵消，听感上就是"60% 和 80% 一样响"。
    float sw_gain_ = 1.0f;
    std::vector<int16_t> sw_buffer_;

    // 软件回声参考：本板 TDM 第 2 通道实测恒为 0（没有硬件回环），AEC 拿不到
    // 自己的播放信号就等于没开。把真正送进喇叭的 PCM 留一份环形缓冲，读麦克风时
    // 延迟一小段填回参考通道，AEC 才有东西可减。
    static constexpr size_t kRefRingFrames = 24000;  // 1s @ 24kHz
    static constexpr int kRefDelayFrames = 720;      // 30ms
    std::vector<int16_t> ref_ring_ = std::vector<int16_t>(kRefRingFrames, 0);
    std::vector<int16_t> raw4_;  // 4 槽原始帧（诊断 TDM 映射用）
    std::atomic<size_t> ref_wpos_{0};

    void DumpEs7210Registers();
    void PushReference(const int16_t* pcm, int samples);
    void InjectReference(int16_t* dest, int samples);

    void UpdateSwGain(int volume);
    void ApplySoftwareVolume(const int16_t* in, int16_t* out, int samples);

    void CreateDuplexChannels(gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din);
    void ConfigureEs8388AnalogStage();

    virtual int Read(int16_t* dest, int samples) override;
    virtual int Write(const int16_t* data, int samples) override;

public:
    Tab5AudioCodec(void* i2c_master_handle, int input_sample_rate, int output_sample_rate,
        gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din,
        gpio_num_t pa_pin, uint8_t es8388_addr, uint8_t es7210_addr, bool input_reference);
    virtual ~Tab5AudioCodec();

    virtual void SetOutputVolume(int volume) override;
    virtual void EnableInput(bool enable) override;
    virtual void EnableOutput(bool enable) override;

    // 板级注入：切板载功放（PI4IOE1 P1 = SPK_EN）。USB 音响接管输出时会被拉低，
    // 避免"音响和板载喇叭一起响"。
    void SetSpeakerEnableCallback(std::function<void(bool)> cb);

    // 供调试/音效界面使用
    Tab5AudioDsp& dsp() { return dsp_; }
    Tab5UsbAudio& usb() { return usb_; }
};

#endif // _TAB5_AUDIO_CODEC_H

#include "tab5_audio_codec.h"

#include <cmath>

#include <esp_log.h>
#include <driver/i2c.h>
#include <driver/i2s_tdm.h>

#define TAG "Tab5AudioCodec"

// ES8388 模拟输出级音量寄存器（0x00=-30dB, 0x1E=0dB, 0x21=+3dB）
#define ES8388_REG_DACCONTROL24 0x2E  // L1 (HP_L)
#define ES8388_REG_DACCONTROL25 0x2F  // R1 (HP_R)
#define ES8388_REG_DACCONTROL26 0x30  // L2 (SPK_L)
#define ES8388_REG_DACCONTROL27 0x31  // R2 (SPK_R)
#define ES8388_OUT_VOL_0DB      0x1E

Tab5AudioCodec::Tab5AudioCodec(void* i2c_master_handle, int input_sample_rate, int output_sample_rate,
    gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din,
    gpio_num_t pa_pin, uint8_t es8388_addr, uint8_t es7210_addr, bool input_reference) {
    duplex_ = true; // 是否双工
    input_reference_ = input_reference; // 是否使用参考输入，实现回声消除
    input_channels_ = input_reference_ ? 2 : 1; // 输入通道数
    input_sample_rate_ = input_sample_rate;
    output_sample_rate_ = output_sample_rate;
    input_gain_ = 30;

    CreateDuplexChannels(mclk, bclk, ws, dout, din);

    // Do initialize of related interface: data_if, ctrl_if and gpio_if
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = rx_handle_,
        .tx_handle = tx_handle_,
    };
    data_if_ = audio_codec_new_i2s_data(&i2s_cfg);
    assert(data_if_ != NULL);

    // Output
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = (i2c_port_t)1,
        .addr = es8388_addr,
        .bus_handle = i2c_master_handle,
    };
    out_ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(out_ctrl_if_ != NULL);

    gpio_if_ = audio_codec_new_gpio();
    assert(gpio_if_ != NULL);
    es8388_codec_cfg_t es8388_cfg = {};
    es8388_cfg.ctrl_if = out_ctrl_if_;
    es8388_cfg.gpio_if = gpio_if_;
    es8388_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    es8388_cfg.master_mode = true;
    es8388_cfg.pa_pin = -1; // PI4IOE1 P1 控制 
    es8388_cfg.pa_reverted = false;
    es8388_cfg.hw_gain.pa_voltage = 5.0;
    es8388_cfg.hw_gain.codec_dac_voltage = 3.3;
    out_codec_if_ = es8388_codec_new(&es8388_cfg);
    assert(out_codec_if_ != NULL);

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = out_codec_if_,
        .data_if = data_if_,
    };
    output_dev_ = esp_codec_dev_new(&dev_cfg);
    assert(output_dev_ != NULL);

    // Input
    i2c_cfg.addr = es7210_addr;
    in_ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(in_ctrl_if_ != NULL);

    es7210_codec_cfg_t es7210_cfg = {};
    es7210_cfg.ctrl_if = in_ctrl_if_;
    es7210_cfg.mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4;
    in_codec_if_ = es7210_codec_new(&es7210_cfg);
    assert(in_codec_if_ != NULL);

    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
    dev_cfg.codec_if = in_codec_if_;
    input_dev_ = esp_codec_dev_new(&dev_cfg);
    assert(input_dev_ != NULL);

    // USB 音响通道：非阻塞启动，后台任务去装 usb_host + uac_host。
    // 起动失败不影响板载喇叭，Write() 会自动回落到 ES8388。
    if (!usb_.Start()) {
        ESP_LOGW(TAG, "USB audio unavailable, use onboard speaker only");
    }

    // 基类构造时已从 NVS 读到上次的音量，这里换算成软件增益，开机即生效。
    UpdateSwGain(output_volume_);

    ESP_LOGI(TAG, "Tab5 AudioDevice initialized");
}

Tab5AudioCodec::~Tab5AudioCodec() {
    usb_.Stop();
    dsp_.Close();
    ESP_ERROR_CHECK(esp_codec_dev_close(output_dev_));
    esp_codec_dev_delete(output_dev_);
    ESP_ERROR_CHECK(esp_codec_dev_close(input_dev_));
    esp_codec_dev_delete(input_dev_);

    audio_codec_delete_codec_if(in_codec_if_);
    audio_codec_delete_ctrl_if(in_ctrl_if_);
    audio_codec_delete_codec_if(out_codec_if_);
    audio_codec_delete_ctrl_if(out_ctrl_if_);
    audio_codec_delete_gpio_if(gpio_if_);
    audio_codec_delete_data_if(data_if_);
}

void Tab5AudioCodec::SetSpeakerEnableCallback(std::function<void(bool)> cb) {
    speaker_enable_cb_ = cb;
    usb_.OnSpeakerAttached([this](bool attach_music) {
        // 音响接管输出时关掉板载功放，避免两个声源同时响。
        // 注意 pin 名与语义：attach=true 表示"USB 音响已就绪"。
        if (speaker_enable_cb_) {
            speaker_enable_cb_(!attach_music);
        }
    });
}

void Tab5AudioCodec::CreateDuplexChannels(gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din) {
    assert(input_sample_rate_ == output_sample_rate_);

    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = 6,
        .dma_frame_num = 240,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle_, &rx_handle_));

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)output_sample_rate_,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_STD_SLOT_BOTH,
            .ws_width = I2S_DATA_BIT_WIDTH_16BIT,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false
        },
        .gpio_cfg = {
            .mclk = mclk,
            .bclk = bclk,
            .ws = ws,
            .dout = dout,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false
            }
        }
    };

    i2s_tdm_config_t tdm_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)input_sample_rate_,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
            .bclk_div = 8,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = i2s_tdm_slot_mask_t(I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
            .ws_width = I2S_TDM_AUTO_WS_WIDTH,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = false,
            .big_endian = false,
            .bit_order_lsb = false,
            .skip_mask = false,
            .total_slot = I2S_TDM_AUTO_SLOT_NUM
        },
        .gpio_cfg = {
            .mclk = mclk,
            .bclk = bclk,
            .ws = ws,
            .dout = I2S_GPIO_UNUSED,
            .din = din,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false
            }
        }
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_tdm_mode(rx_handle_, &tdm_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_));
    ESP_ERROR_CHECK(i2s_channel_enable(rx_handle_));
    ESP_LOGI(TAG, "Duplex channels created");
}

// ES8388 的模拟输出级（L1/R1 = 0x2E/0x2F，L2/R2 = 0x30/0x31）在驱动 open() 里
// 分别被写成 0x1E(0dB) / 0x1E(0dB) / 0x00(-30dB) / 0x00(-30dB)。
// Tab5 走的是 L1/R1 这条，本来就是 0dB，所以这里只做两件"确保"的事：
//   1) L1/R1 明确保持在 0dB（防止别处误改）；
//   2) 显式解除 DAC 静音——对比通用 es8388_audio_codec.cc:199，它在 EnableOutput
//      里调了 esp_codec_dev_set_out_mute(false)，而 Tab5 这份从来没有，只靠
//      驱动 es8388_start() 里那次 set_voice_mute(false) 兜着。
// 故意不动 L2/R2：驱动把它们留在 -30dB，若喇叭实际挂在 SPK 输出上，把它们抬到
// 0dB 等于瞬间 +30dB，风险不值得。真要试验，把 kAnalogVol 改成 0x21(+3dB)。
void Tab5AudioCodec::ConfigureEs8388AnalogStage() {
    if (out_ctrl_if_ == nullptr || output_dev_ == nullptr) {
        return;
    }
    const uint8_t kAnalogVol = ES8388_OUT_VOL_0DB;  // 0x1E = 0dB
    const int regs[] = {ES8388_REG_DACCONTROL24, ES8388_REG_DACCONTROL25};
    for (int reg : regs) {
        uint8_t value = kAnalogVol;
        int ret = out_ctrl_if_->write_reg(out_ctrl_if_, reg, 1, &value, 1);
        if (ret != 0) {
            ESP_LOGW(TAG, "Set ES8388 reg 0x%02X failed: %d", reg, ret);
        }
    }
    esp_codec_dev_set_out_mute(output_dev_, false);
    ESP_LOGI(TAG, "ES8388 analog stage: L1/R1 = 0dB, unmuted");
}

void Tab5AudioCodec::UpdateSwGain(int volume) {
    if (volume <= 0) {
        sw_gain_ = 0.0f;
        return;
    }
    // 感知均匀：-36dB（1%）到 0dB（100%）按 dB 线性分布。
    // 直观效果：50% ≈ -18dB，80% ≈ -7dB，相邻 10% 大约差 3.6dB，听得出来。
    const float db = (static_cast<float>(volume) - 100.0f) * 0.36f;
    sw_gain_ = powf(10.0f, db / 20.0f);
}

void Tab5AudioCodec::ApplySoftwareVolume(const int16_t* in, int16_t* out, int samples) {
    const float gain = sw_gain_;
    for (int i = 0; i < samples; ++i) {
        float v = static_cast<float>(in[i]) * gain;
        if (v > 32767.0f) {
            v = 32767.0f;
        } else if (v < -32768.0f) {
            v = -32768.0f;
        }
        out[i] = static_cast<int16_t>(v >= 0.0f ? v + 0.5f : v - 0.5f);
    }
}

void Tab5AudioCodec::SetOutputVolume(int volume) {
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    UpdateSwGain(volume);

    // 喇叭链：ES8388 的 DAC 数字音量固定拉到 0dB，衰减全部交给 PCM 软件增益。
    // 这样既避开了硬件寄存器的粗台阶，也不受每次 open 时被驱动重置成 0dB 的影响。
    if (output_enabled_) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_codec_dev_set_out_vol(output_dev_, 100));
    }
    // USB 音响：UAC Feature Unit 自身有连续的 dB 音量，保持原样下发。
    usb_.SetVolume(volume);
    AudioCodec::SetOutputVolume(volume);
    ESP_LOGI(TAG, "Set volume %d (%.1f dB, sw_gain %.3f)", volume,
             (volume == 0 ? -96.0f : (volume - 100) * 0.36f), sw_gain_);
}

void Tab5AudioCodec::EnableInput(bool enable) {
    if (enable == input_enabled_) {
        return;
    }
    if (enable) {
        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 16,
            .channel = 4,
            .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0),
            .sample_rate = (uint32_t)output_sample_rate_,
            .mclk_multiple = 0,
        };
        if (input_reference_) {
            fs.channel_mask |= ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1);
        }
        ESP_ERROR_CHECK(esp_codec_dev_open(input_dev_, &fs));
        DumpEs7210Registers();
        ESP_LOGI(TAG, "DIAG input open: ch=%d mask=0x%02x rate=%d",
                 (int)fs.channel, (unsigned)fs.channel_mask, (int)fs.sample_rate);
        ESP_ERROR_CHECK(esp_codec_dev_set_in_channel_gain(input_dev_, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0), input_gain_));
        DumpEs7210Registers();
    } else {
        ESP_LOGI(TAG, "DIAG input close");
        ESP_ERROR_CHECK(esp_codec_dev_close(input_dev_));
    }
    AudioCodec::EnableInput(enable);
}

void Tab5AudioCodec::EnableOutput(bool enable) {
    if (enable == output_enabled_) {
        return;
    }
    if (enable) {
        // Play 16bit 1 channel
        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 16,
            .channel = 2,
            .channel_mask = 0,
            .sample_rate = (uint32_t)output_sample_rate_,
            .mclk_multiple = 0,
        };
        if (!tx_dev_open_) {
            ESP_ERROR_CHECK(esp_codec_dev_open(output_dev_, &fs));
            tx_dev_open_ = true;
            tx_channels_ = (int)fs.channel;
        }
        ESP_LOGI(TAG, "DIAG output open: ch=%d rate=%d", (int)fs.channel, (int)fs.sample_rate);
        ConfigureEs8388AnalogStage();
        // 硬件通道固定 0dB：音量由 Write() 里的软件增益控制，见 SetOutputVolume()。
        ESP_ERROR_CHECK(esp_codec_dev_set_out_vol(output_dev_, 100));
        // 听感链：EQ + DRC + 软限幅；失败时自动退化为直通，不影响出声。
        // 只在首次打开时创建效果器：输出因静音超时被关掉又重开时（见 audio_service
        // 的 AUDIO_POWER_TIMEOUT_MS），保留已建好的 handle，避免反复 malloc/free
        // 带来的首帧延迟和滤波器状态重置。
        if (!dsp_.IsOpen()) {
            if (!dsp_.Open((uint32_t)output_sample_rate_, 1, 16)) {
                ESP_LOGW(TAG, "DSP open failed, falling back to pass-through");
            }
        }
    } else {
        // 注意：这里不关闭 DSP。句柄留着，下次 EnableOutput(true) 直接复用；
        // 生命周期由析构函数负责。
        // Duplex I2S: closing TX disables the shared channel and stalls RX, which
        // kills the microphone (and the wake word) until the next reboot. Keep the
        // device open while the input side is running; Write() is a no-op anyway
        // because output_enabled_ is false.
        if (input_enabled_) {
            ESP_LOGW(TAG, "output disabled, keep duplex I2S open for RX");
        } else {
            ESP_LOGI(TAG, "DIAG output close");
            ESP_ERROR_CHECK(esp_codec_dev_close(output_dev_));
            tx_dev_open_ = false;
        }
    }
    AudioCodec::EnableOutput(enable);
}

int Tab5AudioCodec::Read(int16_t* dest, int samples) {
    if (!input_enabled_) {
        return samples;
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_codec_dev_read(input_dev_, (void*)dest, samples * sizeof(int16_t)));
    // TEMP(v34): software reference injection disabled to isolate the wake-word failure.
    // InjectReference(dest, samples);

    // TEMP(v34): per-channel meter (ch0 vs ch1), no register writes.
    if (samples > 0) {
        static int64_t sum0 = 0, sum1 = 0;
        static int peak0 = 0, peak1 = 0;
        static int frames = 0;
        static int reads = 0;
        for (int i = 0; i + 1 < samples; i += 2) {
            const int a0 = dest[i] < 0 ? -dest[i] : dest[i];
            const int a1 = dest[i + 1] < 0 ? -dest[i + 1] : dest[i + 1];
            sum0 += a0;
            sum1 += a1;
            if (a0 > peak0) peak0 = a0;
            if (a1 > peak1) peak1 = a1;
            ++frames;
        }
        if (++reads >= 100) {
            ESP_LOGW(TAG, "MIC meter ch0 mean=%d peak=%d | ch1 mean=%d peak=%d",
                     frames > 0 ? (int)(sum0 / frames) : 0, peak0,
                     frames > 0 ? (int)(sum1 / frames) : 0, peak1);
            sum0 = sum1 = 0;
            peak0 = peak1 = 0;
            frames = 0;
            reads = 0;
        }
    }
    return samples;
}

void Tab5AudioCodec::DumpEs7210Registers() {
    if (in_ctrl_if_ == nullptr) {
        return;
    }
    for (int reg = 0x41; reg <= 0x4D; ++reg) {
        uint8_t value = 0;
        if (in_ctrl_if_->read_reg(in_ctrl_if_, reg, 1, &value, 1) == 0) {
            ESP_LOGI(TAG, "ES7210 reg 0x%02X = 0x%02X", reg, value);
        } else {
            ESP_LOGW(TAG, "ES7210 reg 0x%02X read failed", reg);
        }
    }
}

void Tab5AudioCodec::PushReference(const int16_t* pcm, int samples) {
    if (pcm == nullptr || samples <= 0) {
        return;
    }
    size_t pos = ref_wpos_.load(std::memory_order_relaxed);
    for (int i = 0; i < samples; ++i) {
        ref_ring_[pos] = pcm[i];
        if (++pos >= kRefRingFrames) {
            pos = 0;
        }
    }
    ref_wpos_.store(pos, std::memory_order_release);
}

void Tab5AudioCodec::InjectReference(int16_t* dest, int samples) {
    if (dest == nullptr || input_channels_ != 2 || samples < 2) {
        return;
    }
    const size_t wpos = ref_wpos_.load(std::memory_order_acquire);
    size_t idx = (wpos + kRefRingFrames - kRefDelayFrames) % kRefRingFrames;
    const int frames = samples / 2;
    for (int i = 0; i < frames; ++i) {
        dest[i * 2 + 1] = ref_ring_[idx];
        if (++idx >= kRefRingFrames) {
            idx = 0;
        }
    }
}

int Tab5AudioCodec::Write(const int16_t* data, int samples) {
    if (!output_enabled_) {
        return samples;
    }

    // 优先级：USB 音响 > 板载喇叭。
    //
    // USB 这条链路不经过 dsp_：EQ/DRC 那套曲线是给 1W 单只小口径喇叭补
    // 低频和清晰度的（240Hz +4.5dB 之类），而 A1 有自己的 60W 单元与 B&O App 里的 EQ，
    // 再叠一层只会变糊。电平交给 UAC Feature Unit 音量与 A1 自身。
    // 采样率也不用改：Write() 收到的是 codec 的 24kHz 单声道，
    // Tab5UsbAudio 内部做 24k->48k 上采与单声道->双声道交织，
    // 双工 I2S 仍然停在 24kHz，ES7210 与 AEC 不受影响。
    if (usb_.IsActive()) {
        if (usb_.Write(data, samples, output_sample_rate_) >= 0) {
            return samples;
        }
        ESP_LOGW(TAG, "USB write failed, fall back to onboard speaker");
    }

    // 板载喇叭：经 DSP 处理后再写；Process 内部会拷贝到自有缓冲，不会改写上游数据。
    // 音量放在 DSP 之后：DRC/限幅始终工作在标称电平上，衰减不会被固定补偿抵消，
    // 所以 20%、50%、80% 之间是稳的 dB 台阶（见 SetOutputVolume）。
    const int16_t* pcm = dsp_.Process(data, samples);
    if (sw_gain_ < 0.999f) {
        if (static_cast<int>(sw_buffer_.size()) < samples) {
            sw_buffer_.resize(samples);
        }
        ApplySoftwareVolume(pcm, sw_buffer_.data(), samples);
        pcm = sw_buffer_.data();
    }
    PushReference(pcm, samples);
    if (tx_channels_ == 2) {
        // Duplex stream: TX must stay 2 channels to match the RX configuration.
        if (tx_buffer_.size() < (size_t)samples * 2) {
            tx_buffer_.resize((size_t)samples * 2);
        }
        for (int i = 0; i < samples; ++i) {
            tx_buffer_[i * 2] = pcm[i];
            tx_buffer_[i * 2 + 1] = pcm[i];
        }
        ESP_ERROR_CHECK_WITHOUT_ABORT(
            esp_codec_dev_write(output_dev_, (void*)tx_buffer_.data(), samples * 2 * sizeof(int16_t)));
    } else {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_codec_dev_write(output_dev_, (void*)pcm,
                                                          samples * sizeof(int16_t)));
    }
    return samples;
}

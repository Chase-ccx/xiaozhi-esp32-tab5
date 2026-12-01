#include "tab5_usb_audio.h"

#include <cstdio>
#include <cstring>

#include <esp_log.h>
#include <esp_err.h>
#include <esp_timer.h>

#include "usb/usb_host.h"

#define TAG "Tab5UsbAudio"

// UAC 环缓冲大小（字节）。
//
// 经验：xRingbufferSend() 在 RINGBUF_TYPE_BYTEBUF 下要求**连续**空间够大，
// 且一次提交的长度超过整个环容量时永远失败（等多久都没用，不是"满了"而是"装不下"）。
// 所以这里有两道保险：
//   1) 环本身给足：16384 B 在 48kHz/16bit/2ch（192000 B/s）下约 85ms；
//   2) Write() 里把大块切成 <= kMaxChunkBytes 的小块再提交（见下）。
// 小智一帧是 60ms，48k 双声道展开后是 11520 字节，超过初版的 8192，
// 这就是初版"插上音响完全没声音"的根因。
// 本机实测：小智一帧 60ms，48k 双声道展开后是 11520 字节。环只给 16384 B 时，
// 生产者每 60ms 一次突发、消费者每毫秒抽 192 B，环几乎每次都被抽干，任何一次
// 网络/解码抖动（哪怕 10ms）都会让 UAC 驱动的 URB 提交失败 → 可听的断续。
// 给到 32768 B（约 170ms）纯粹是"容错容量"，不增加常态延迟：环里有多少数据由
// 生产者决定，容量只决定能扛多大的抖动尖峰。
static constexpr uint32_t kRingBufferBytes = 32768;

// 环里数据降到这个水位以下时，驱动会发一次 TX_DONE 事件（我们不用它，仅留档）。
// 必须 < kRingBufferBytes。
static constexpr uint32_t kRingBufferThreshold = 4096;

// 单次 xRingbufferSend 的最大长度。取 2 的幂且是 4 的倍数（一个立体声帧 4 字节），
// 保证不会把音频帧切断。4096 B = 1024 帧 = 21ms，远大于驱动的 urb_size（约 576 B）。
static constexpr uint32_t kMaxChunkBytes = 4096;

// 写入超时。设备拔出时环不再被消费，靠这个超时把控制权交还音频任务。
static constexpr uint32_t kWriteTimeoutMs = 200;

// 探测设备时的首选采样率顺序（小智侧是 24kHz，优先 48k 上采）
static constexpr uint32_t kPreferredRates[] = {48000, 44100, 32000, 24000, 16000};

// ---------------------------------------------------------------------------
// 调试辅助：把每个接入的 USB 设备的设备/配置描述符原样 dump 出来。
//
// 背景：A1 插到 Tab5 上被 hub 驱动按 bDeviceClass=0x09 判成 Hub，且 uac-host
// 在它的配置描述符里找不到音频接口；而 Windows（C-to-C 直连）看到的是
// DevClass_00 复合设备 + 音频接口 + 2 个 HID。两边完全对不上，需要真相。
// 这里注册一个独立的 usb_host client，设备接入时读取真实描述符并打印。
// ---------------------------------------------------------------------------
namespace {

usb_host_client_handle_t s_dbg_client = nullptr;
QueueHandle_t s_dbg_queue = nullptr;

void DebugClientEvent(const usb_host_client_event_msg_t* event_msg, void* /*arg*/) {
    if (event_msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        uint8_t addr = event_msg->new_dev.address;
        if (s_dbg_queue != nullptr) {
            xQueueSend(s_dbg_queue, &addr, 0);
        }
    }
}

void DebugDumpDevice(uint8_t addr) {
    usb_device_handle_t dev = nullptr;
    esp_err_t err = usb_host_device_open(s_dbg_client, addr, &dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "[dbg] open addr=%d failed: %s", addr, esp_err_to_name(err));
        return;
    }
    const usb_device_desc_t* dd = nullptr;
    if (usb_host_get_device_descriptor(dev, &dd) == ESP_OK && dd != nullptr) {
        ESP_LOGI(TAG, "[dbg] addr=%d VID=0x%04X PID=0x%04X bcdUSB=0x%04X class=0x%02X sub=0x%02X prot=0x%02X cfgs=%d",
                 addr, dd->idVendor, dd->idProduct, dd->bcdUSB,
                 dd->bDeviceClass, dd->bDeviceSubClass, dd->bDeviceProtocol,
                 dd->bNumConfigurations);
    }
    const usb_config_desc_t* cfg = nullptr;
    if (usb_host_get_active_config_descriptor(dev, &cfg) == ESP_OK && cfg != nullptr) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(cfg);
        const int total = cfg->wTotalLength;
        ESP_LOGI(TAG, "[dbg] addr=%d config descriptor: %d bytes", addr, total);
        for (int off = 0; off < total; off += 32) {
            char line[3 * 32 + 1];
            int pos = 0;
            const int n = (total - off < 32) ? (total - off) : 32;
            for (int i = 0; i < n; ++i) {
                pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", p[off + i]);
            }
            line[pos > 0 ? pos - 1 : 0] = '\0';
            ESP_LOGI(TAG, "[dbg] cfg+%04X: %s", off, line);
        }
    }
    usb_host_device_close(s_dbg_client, dev);
}

}  // namespace

Tab5UsbAudio::~Tab5UsbAudio() {
    Stop();
}

bool Tab5UsbAudio::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) {
        return true;
    }
    if (event_queue_ == nullptr) {
        event_queue_ = xQueueCreate(8, sizeof(Event));
        if (event_queue_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create event queue");
            return false;
        }
    }
    if (host_ready_ == nullptr) {
        host_ready_ = xSemaphoreCreateBinary();
        if (host_ready_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create semaphore");
            return false;
        }
    }
    // 4KB 栈：usb_host_install + 事件循环，官方 bsp_usb.c 用的也是 4096
    if (xTaskCreate(HostTaskEntry, "tab5_usb_host", 4096, this, 5, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create USB host task");
        return false;
    }
    // 5KB 栈：uac_host_install + open/start 里有多层调用与 printf 参数表
    if (xTaskCreate(ControlTaskEntry, "tab5_usb_ctl", 5120, this, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create UAC control task");
        return false;
    }
    started_ = true;
    ESP_LOGI(TAG, "USB audio subsystem starting");
    return true;
}

void Tab5UsbAudio::Stop() {
    // 只做"驱动层"收尾；USB Host 库保持安装状态（见头文件说明）。
    std::lock_guard<std::mutex> lock(mutex_);
    if (handle_ != nullptr) {
        if (active_) {
            uac_host_device_stop(handle_);
        }
        uac_host_device_close(handle_);
        handle_ = nullptr;
    }
    active_ = false;
    ReleaseResampler();
    NotifySpeaker(false);
}

void Tab5UsbAudio::HostTaskEntry(void* arg) {
    static_cast<Tab5UsbAudio*>(arg)->HostTask();
}

void Tab5UsbAudio::ControlTaskEntry(void* arg) {
    static_cast<Tab5UsbAudio*>(arg)->ControlTask();
}

void Tab5UsbAudio::HostTask() {
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LOWMED,
    };
    esp_err_t ret = usb_host_install(&host_config);
    if (ret != ESP_OK) {
        // ESP_ERR_INVALID_STATE = 别的模块已经装过了，此时直接复用
        ESP_LOGW(TAG, "usb_host_install: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "USB Host library installed");
    }
    xSemaphoreGive(host_ready_);

    // 调试 client：接入设备的描述符 dump（见上方 namespace 注释）
    s_dbg_queue = xQueueCreate(4, sizeof(uint8_t));
    if (s_dbg_queue != nullptr) {
        usb_host_client_config_t dbg_cfg = {
            .is_synchronous = false,
            .max_num_event_msg = 8,
            // 注意：不显式初始化 flags —— 该字段是 esp-usb 较新版本才加的，
            // 跳过它（自动零初始化）可以同时兼容新旧版本的组件。
            .async = {
                .client_event_callback = DebugClientEvent,
                .callback_arg = nullptr,
            },
        };
        if (usb_host_client_register(&dbg_cfg, &s_dbg_client) == ESP_OK) {
            ESP_LOGI(TAG, "Debug descriptor client registered");
        } else {
            ESP_LOGW(TAG, "Debug client not registered");
        }
    }

    while (true) {
        uint32_t event_flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (s_dbg_client != nullptr) {
            usb_host_client_handle_events(s_dbg_client, 0);
            uint8_t dbg_addr = 0;
            while (xQueueReceive(s_dbg_queue, &dbg_addr, 0) == pdTRUE) {
                DebugDumpDevice(dbg_addr);
            }
        }
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
        // 不退出：允许音响反复拔插。真正的清理在应用重启时由 USB Host 库完成。
    }
}

void Tab5UsbAudio::ControlTask() {
    // 等 USB Host 装好，否则 uac_host_install 里注册 client 会失败
    xSemaphoreTake(host_ready_, portMAX_DELAY);

    uac_host_driver_config_t uac_config = {
        .create_background_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = 0,
        .callback = DriverCallback,
        .callback_arg = this,
    };
    esp_err_t ret = uac_host_install(&uac_config);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "UAC host driver installed");
    } else if (ret == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "UAC host driver already installed");
    } else {
        ESP_LOGE(TAG, "uac_host_install failed: %s", esp_err_to_name(ret));
        vTaskDelete(nullptr);
        return;
    }

    Event evt = {};
    while (true) {
        if (xQueueReceive(event_queue_, &evt, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (evt.kind == 0) {
            HandleConnect(evt.addr, evt.iface_num);
        } else {
            HandleDisconnect();
        }
    }
}

void Tab5UsbAudio::DriverCallback(uint8_t addr, uint8_t iface_num,
                                  const uac_host_driver_event_t event, void* arg) {
    auto* self = static_cast<Tab5UsbAudio*>(arg);
    if (self == nullptr || self->event_queue_ == nullptr) {
        return;
    }
    // 只关心"喇叭方向"。RX_CONNECTED 是麦克风方向，A1 会同时上报两个逻辑设备，
    // 我们不用它的麦（板载 ES7210 双麦 + AEC 更稳）。
    if (event == UAC_HOST_DRIVER_EVENT_TX_CONNECTED) {
        ESP_LOGI(TAG, "UAC speaker interface connected: addr=%d iface=%d", addr, iface_num);
    } else if (event == UAC_HOST_DRIVER_EVENT_RX_CONNECTED) {
        ESP_LOGI(TAG, "UAC mic interface connected (ignored): addr=%d iface=%d", addr, iface_num);
        return;  // 麦克风方向不入队，避免先拿 mic 的 iface 去当喇叭打开
    } else {
        return;
    }
    Event evt = {.addr = addr, .iface_num = iface_num, .kind = 0};
    // 回调跑在 UAC 自己的事件任务里，绝不能在这里做 open/start（会死锁），只投队列。
    if (xQueueSend(self->event_queue_, &evt, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Event queue full, drop connect event");
    }
}

void Tab5UsbAudio::DeviceCallback(uac_host_device_handle_t handle,
                                  const uac_host_device_event_t event, void* arg) {
    auto* self = static_cast<Tab5UsbAudio*>(arg);
    (void)handle;
    if (self == nullptr || self->event_queue_ == nullptr) {
        return;
    }
    if (event == UAC_HOST_DRIVER_EVENT_DISCONNECTED) {
        Event evt = {.addr = 0, .iface_num = 0, .kind = 1};
        if (xQueueSend(self->event_queue_, &evt, 0) != pdTRUE) {
            ESP_LOGW(TAG, "Event queue full, drop disconnect event");
        }
    } else if (event == UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR) {
        ESP_LOGW(TAG, "UAC transfer error");
    }
}

bool Tab5UsbAudio::SelectFormat(uint32_t* rate, uint8_t* channels, uint8_t* bits) {
    uac_host_dev_info_t info = {};
    if (uac_host_get_device_info(handle_, &info) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get UAC device info");
        return false;
    }
    ESP_LOGI(TAG, "UAC speaker found: iface=%d alts=%d", info.iface_num, info.iface_alt_num);
    uac_host_printf_device_param(handle_);

    // 两轮：先找 16bit 且支持 48000 的 alt（A1 二代实测就是这个），
    // 找不到再退而求其次取第一个能用的 PCM alt。
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 1; i <= info.iface_alt_num; ++i) {
            uac_host_dev_alt_param_t alt = {};
            if (uac_host_get_device_alt_param(handle_, (uint8_t)i, &alt) != ESP_OK) {
                continue;
            }
            if (alt.format != UAC_TYPE_I_PCM || alt.channels == 0 || alt.bit_resolution == 0) {
                continue;
            }
            if (pass == 0 && alt.bit_resolution != 16) {
                continue;
            }
            uint32_t chosen = 0;
            for (uint32_t want : kPreferredRates) {
                if (alt.sample_freq_type == 0) {
                    if (want >= alt.sample_freq_lower && want <= alt.sample_freq_upper) {
                        chosen = want;
                        break;
                    }
                } else {
                    // sample_freq[] 的条数是 sample_freq_type，但数组长度按 Kconfig
                    // CONFIG_UAC_FREQ_NUM_MAX(=4) 截断，这里做一次上限保护。
                    uint8_t n = alt.sample_freq_type > UAC_FREQ_NUM_MAX ? UAC_FREQ_NUM_MAX
                                                                        : alt.sample_freq_type;
                    bool hit = false;
                    for (uint8_t k = 0; k < n; ++k) {
                        if (alt.sample_freq[k] == want) {
                            chosen = want;
                            hit = true;
                            break;
                        }
                    }
                    if (hit) {
                        break;
                    }
                }
            }
            if (chosen == 0) {
                // 没有偏好率可用，就取设备自报的第一个
                chosen = (alt.sample_freq_type == 0) ? alt.sample_freq_lower : alt.sample_freq[0];
            }
            if (chosen == 0) {
                continue;
            }
            *rate = chosen;
            *channels = alt.channels;
            *bits = alt.bit_resolution;
            ESP_LOGI(TAG, "Selected alt %d: %u Hz / %d bit / %d ch", i,
                     static_cast<unsigned>(chosen), (int)alt.bit_resolution, (int)alt.channels);
            return true;
        }
    }
    ESP_LOGE(TAG, "No usable PCM alt setting found");
    return false;
}

void Tab5UsbAudio::HandleConnect(uint8_t addr, uint8_t iface_num) {
    uint32_t rate = 0;
    uint8_t channels = 0;
    uint8_t bits = 0;

    std::lock_guard<std::mutex> lock(mutex_);
    if (handle_ != nullptr) {
        // 已经开着一个（例如多口 Hub 上又插了一个），忽略后来的
        ESP_LOGW(TAG, "UAC device already open, ignore new one");
        return;
    }

    uac_host_device_config_t dev_cfg = {
        .addr = addr,
        .iface_num = iface_num,
        .buffer_size = kRingBufferBytes,
        .buffer_threshold = kRingBufferThreshold,
        .callback = DeviceCallback,
        .callback_arg = this,
    };
    esp_err_t ret = uac_host_device_open(&dev_cfg, &handle_);
    if (ret != ESP_OK || handle_ == nullptr) {
        ESP_LOGE(TAG, "Failed to open UAC device: %s", esp_err_to_name(ret));
        handle_ = nullptr;
        return;
    }

    if (!SelectFormat(&rate, &channels, &bits)) {
        uac_host_device_close(handle_);
        handle_ = nullptr;
        return;
    }

    uac_host_stream_config_t stream_cfg = {
        .channels = channels,
        .bit_resolution = bits,
        .sample_freq = rate,
        // 不用 FLAG_STREAM_SUSPEND_AFTER_START：插上就开始跑，
        // 没有声音时写的是静音帧，不会占用额外逻辑。
        .flags = 0,
    };
    ret = uac_host_device_start(handle_, &stream_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "uac_host_device_start failed: %s", esp_err_to_name(ret));
        uac_host_device_close(handle_);
        handle_ = nullptr;
        return;
    }

    dev_rate_ = static_cast<int>(rate);
    dev_channels_ = channels;
    dev_bits_ = bits;
    active_ = true;
    // 不是所有 UAC 设备都实现 Feature Unit 音量，失败不影响放音
    if (uac_host_device_set_volume(handle_, (uint8_t)volume_) != ESP_OK) {
        ESP_LOGI(TAG, "Device does not accept UAC volume, use local DSP gain instead");
    }
    if (uac_host_device_set_mute(handle_, false) != ESP_OK) {
        ESP_LOGD(TAG, "set_mute not supported");
    }

    ReleaseResampler();
    NotifySpeaker(true);
    ESP_LOGI(TAG, "USB speaker ready: %d Hz / %d ch / %d bit", dev_rate_, dev_channels_, dev_bits_);
}

void Tab5UsbAudio::HandleDisconnect() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (handle_ != nullptr) {
        // 断开时驱动内部已经把 transfer 取消了，这里只做资源回收
        uac_host_device_stop(handle_);
        uac_host_device_close(handle_);
        handle_ = nullptr;
    }
    bool was_active = active_;
    active_ = false;
    dev_rate_ = dev_channels_ = dev_bits_ = 0;
    ReleaseResampler();
    if (was_active) {
        NotifySpeaker(false);
        ESP_LOGW(TAG, "USB speaker disconnected, fall back to onboard speaker");
    }
}

bool Tab5UsbAudio::EnsureResampler(int src_rate) {
    if (src_rate == dev_rate_) {
        // 同率，不需要重采样（小智侧是 24k，A1 是 48k，走不到这里）
        ReleaseResampler();
        return true;
    }
    if (resampler_ != nullptr && resampler_src_rate_ == src_rate) {
        return true;
    }
    ReleaseResampler();
    esp_ae_rate_cvt_cfg_t cfg = {
        .src_rate = (uint32_t)src_rate,
        .dest_rate = (uint32_t)dev_rate_,
        .channel = 1,
        .bits_per_sample = ESP_AE_BIT16,
        // complexity 3 = 最高质量。24k->48k 是整数倍上采，
        // 用最高档能把镜像频点压得更干净，代价是几十 kHz 的算力，对 360MHz 的 P4 可忽略。
        .complexity = 3,
        .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,
    };
    if (esp_ae_rate_cvt_open(&cfg, &resampler_) != ESP_AE_ERR_OK || resampler_ == nullptr) {
        resampler_ = nullptr;
        ESP_LOGE(TAG, "Failed to create resampler %d -> %d", src_rate, dev_rate_);
        return false;
    }
    resampler_src_rate_ = src_rate;
    ESP_LOGI(TAG, "Resampler created: %d -> %d Hz", src_rate, dev_rate_);
    return true;
}

void Tab5UsbAudio::ReleaseResampler() {
    if (resampler_ != nullptr) {
        esp_ae_rate_cvt_close(resampler_);
        resampler_ = nullptr;
    }
    resampler_src_rate_ = 0;
}

int Tab5UsbAudio::Write(const int16_t* mono, int frames, int src_rate) {
    if (mono == nullptr || frames <= 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || handle_ == nullptr || dev_rate_ == 0) {
        return -1;
    }
    if (!EnsureResampler(src_rate)) {
        return -1;
    }

    const int16_t* pcm = mono;
    uint32_t out_frames = (uint32_t)frames;
    if (resampler_ != nullptr) {
        uint32_t max_out = 0;
        if (esp_ae_rate_cvt_get_max_out_sample_num(resampler_, (uint32_t)frames, &max_out) !=
                ESP_AE_ERR_OK ||
            max_out == 0) {
            return -1;
        }
        mono_buf_.resize(max_out);
        uint32_t actual = max_out;
        esp_ae_err_t r = esp_ae_rate_cvt_process(resampler_, (esp_ae_sample_t)mono, (uint32_t)frames,
                                                (esp_ae_sample_t)mono_buf_.data(), &actual);
        if (r != ESP_AE_ERR_OK) {
            return -1;
        }
        mono_buf_.resize(actual);
        if (actual == 0) {
            return 0;
        }
        pcm = mono_buf_.data();
        out_frames = actual;
    }

    // UAC 侧要的是交织后的 N 声道。A1 报 2 声道，把单声道复制到 L/R。
    // （这里的"复制"与之前板载 BTL 功放的顾虑无关：USB 是纯数字链路，
    //  两个声道各自独立送到音响的左右单元，不会出现差分相减。）
    size_t samples = (size_t)out_frames * (size_t)dev_channels_;
    interleaved_buf_.resize(samples);
    if (dev_channels_ == 1) {
        std::memcpy(interleaved_buf_.data(), pcm, (size_t)out_frames * sizeof(int16_t));
    } else {
        for (uint32_t i = 0; i < out_frames; ++i) {
            const int16_t s = pcm[i];
            for (int c = 0; c < dev_channels_; ++c) {
                interleaved_buf_[(size_t)i * dev_channels_ + c] = s;
            }
        }
    }

    // 分块提交：xRingbufferSend() 一次要一块**连续**空间，长度超过环容量时必然失败。
    // 一帧 60ms 在 48k/2ch 下是 11520 字节，所以切成 <= kMaxChunkBytes 的小块。
    const size_t total_bytes = samples * sizeof(int16_t);
    const uint8_t* src = reinterpret_cast<const uint8_t*>(interleaved_buf_.data());
    size_t offset = 0;
    while (offset < total_bytes) {
        size_t chunk = total_bytes - offset;
        if (chunk > kMaxChunkBytes) {
            chunk = kMaxChunkBytes;
        }
        esp_err_t ret = uac_host_device_write(handle_, (uint8_t*)(src + offset), (uint32_t)chunk,
                                             pdMS_TO_TICKS(kWriteTimeoutMs));
        if (ret != ESP_OK) {
            // ESP_FAIL = 环缓冲满（设备这边消费不过来），丢帧比阻塞音频任务好；
            // ESP_ERR_INVALID_STATE = 设备已掉线，交给断开事件去清理。
            if (ret == ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "UAC device gone during write");
                active_ = false;
            } else {
                write_fail_count_++;
                ESP_LOGW(TAG, "uac_host_device_write failed at %u/%u: %s",
                         (unsigned)offset, (unsigned)total_bytes, esp_err_to_name(ret));
            }
            return -1;
        }
        offset += chunk;
    }

    // 每 5 秒一行统计：0 失败 + 用户仍听到断续 => 问题不在写入侧。
    write_ok_frames_ += out_frames;
    const int64_t now_us = esp_timer_get_time();
    if (stats_last_us_ == 0) {
        stats_last_us_ = now_us;
    } else if (now_us - stats_last_us_ >= 5 * 1000 * 1000) {
        ESP_LOGI(TAG, "USB audio stats: %u frames sent, %u write failures in %lld ms",
                 (unsigned)write_ok_frames_, (unsigned)write_fail_count_,
                 (long long)((now_us - stats_last_us_) / 1000));
        write_ok_frames_ = 0;
        write_fail_count_ = 0;
        stats_last_us_ = now_us;
    }
    return (int)out_frames;
}

void Tab5UsbAudio::SetVolume(int volume) {
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 100) {
        volume = 100;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    volume_ = volume;
    if (handle_ != nullptr && active_) {
        uac_host_device_set_volume(handle_, (uint8_t)volume);
    }
}

bool Tab5UsbAudio::IsActive() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
}

int Tab5UsbAudio::SampleRate() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return dev_rate_;
}

int Tab5UsbAudio::Channels() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return dev_channels_;
}

void Tab5UsbAudio::OnSpeakerAttached(std::function<void(bool)> cb) {
    bool attached = false;
    std::function<void(bool)> notify;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        speaker_cb_ = std::move(cb);
        attached = speaker_attached_;
        notify = speaker_cb_;
    }
    // 回调注册晚于设备就绪时，补发一次当前状态，否则板载功放不会被关掉。
    // 注意这里已经放开 mutex_：Notifying 的回调会去写 I2C，
    // 不能在持锁状态下做（I2C 慢，且板级代码可能反过来回调本类）。
    if (attached && notify) {
        notify(true);
    }
}

bool Tab5UsbAudio::SpeakerAttached() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return speaker_attached_;
}

void Tab5UsbAudio::NotifySpeaker(bool attached) {
    // 调用点都已持有 mutex_，这里不能再 lock；回调只做 GPIO 写寄存器，
    // 不能反过来调本类的方法。
    speaker_attached_ = attached;
    if (speaker_cb_) {
        speaker_cb_(attached);
    }
}

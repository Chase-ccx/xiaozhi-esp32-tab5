#ifndef _TAB5_USB_AUDIO_H
#define _TAB5_USB_AUDIO_H

#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_ae_rate_cvt.h"
#include "usb/uac_host.h"

// Tab5 -> USB 音响（UAC 1.0）输出通道。
//
// 背景：Tab5 的 ESP32-C6 只有 BLE，没有 Classic BR/EDR，所以 A2DP 走不通；
// 但 B&O Beosound A1 2nd Gen 的 USB-C 口是真正的 UAC 1.0 声卡
// （Windows 免驱枚举，端点格式实测 48000Hz / 16bit / 2ch），
// 于是 Tab5 作为 USB Host 直接把 PCM 喂给它，全数字、无二次编码。
//
// 本类只负责"把 24kHz 单声道 PCM 变成设备要的格式并写出去"，
// 上行的麦克风仍然走板载 ES7210（A1 的麦经 UAC 也能录，但小智的双麦 + AEC
// 与输出同处一个 I2S 时钟域，稳定性更好，所以不用它）。
//
// 线程模型（与 esp-usb 官方 usb_audio_player 例程一致）：
//   usb_lib 任务：usb_host_install() + 循环 usb_host_lib_handle_events()
//   usb_ctl 任务：等 host 装好 -> uac_host_install() -> 消费本类的事件队列，
//                 在**任务上下文**里做 open/start/close（不能在驱动回调里做，
//                 那会阻塞 UAC 的事件任务，导致控制传输死锁）
class Tab5UsbAudio {
public:
    Tab5UsbAudio() = default;
    ~Tab5UsbAudio();

    Tab5UsbAudio(const Tab5UsbAudio&) = delete;
    Tab5UsbAudio& operator=(const Tab5UsbAudio&) = delete;

    // 幂等、非阻塞：首次调用会拉起后台任务，USB Host 与 UAC 驱动在任务里安装，
    // 函数本身立刻返回，不阻塞开机流程。
    bool Start();

    // 彻底关闭：仅在析构时使用。USB Host 库一旦安装就不在这里卸载，
    // 因为反复 install/uninstall 在带 Wi-Fi + SDIO(esp_hosted) 的 P4 上
    // 容易和中断分配打架；正常拔插音响只走 device close。
    void Stop();

    bool IsActive() const;   // 音响已连接且流已启动
    int SampleRate() const;  // 协商出来的设备采样率（未连接时返回 0）
    int Channels() const;    // 协商出来的通道数

    // 上一次 NotifySpeaker() 广播出去的状态。注册回调晚于插拔时会用到：
    // 音响在回调注册之前就绪的话，通知已经发过了，需要补发一次。
    bool SpeakerAttached() const;

    // mono: 单声道 int16 PCM；frames: 每通道帧数；src_rate: 输入采样率。
    // 内部按需重采样到设备率，再复制成设备通道数后写 UAC。
    // 返回实际写入的帧数；音响未就绪返回 -1（调用方应回落到板载喇叭）。
    int Write(const int16_t* mono, int frames, int src_rate);

    // 0..100，透传给设备的 Feature Unit 音量（A1 支持 UAC Volume Control）。
    void SetVolume(int volume);

    // 音响插拔通知（用于把板载功放 SPK_EN 拉低/拉高）。
    void OnSpeakerAttached(std::function<void(bool)> cb);

private:
    struct Event {
        uint8_t addr;
        uint8_t iface_num;
        uint8_t kind;  // 0 = connected(TX), 1 = disconnected
    };

    static void HostTaskEntry(void* arg);
    static void ControlTaskEntry(void* arg);
    static void DriverCallback(uint8_t addr, uint8_t iface_num,
                               const uac_host_driver_event_t event, void* arg);
    static void DeviceCallback(uac_host_device_handle_t handle,
                               const uac_host_device_event_t event, void* arg);

    void HostTask();
    void ControlTask();
    void HandleConnect(uint8_t addr, uint8_t iface_num);
    void HandleDisconnect();
    bool SelectFormat(uint32_t* rate, uint8_t* channels, uint8_t* bits);
    bool EnsureResampler(int src_rate);
    void ReleaseResampler();
    void NotifySpeaker(bool attached);

    mutable std::mutex mutex_;
    uac_host_device_handle_t handle_ = nullptr;
    bool active_ = false;
    bool started_ = false;
    int dev_rate_ = 0;
    int dev_channels_ = 0;
    int dev_bits_ = 0;
    int volume_ = 70;

    esp_ae_rate_cvt_handle_t resampler_ = nullptr;
    int resampler_src_rate_ = 0;

    std::vector<int16_t> mono_buf_;
    std::vector<int16_t> interleaved_buf_;

    QueueHandle_t event_queue_ = nullptr;
    SemaphoreHandle_t host_ready_ = nullptr;

    std::function<void(bool)> speaker_cb_;
    bool speaker_attached_ = false;

    // 诊断：每 5 秒打一行统计，用来区分"断续"来自写入侧还是 USB 侧。
    // write_fail = uac_host_device_write 返回错误（环满/掉线）；
    // 若这里 0 失败但仍能听到断续，问题在驱动 URB 提交（见 patched/uac_host.c 的
    // TX underrun 日志）或更上游的网络/解码。
    uint32_t write_fail_count_ = 0;
    uint32_t write_ok_frames_ = 0;
    int64_t stats_last_us_ = 0;
};

#endif  // _TAB5_USB_AUDIO_H

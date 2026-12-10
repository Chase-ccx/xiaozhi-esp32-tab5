#ifndef MUSIC_PLAYER_H
#define MUSIC_PLAYER_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// 设备端音乐播放器。
//
// 设计目标：不依赖任何外部音乐服务，自己找音源、自己解码、自己把 PCM 写进
// 音频 codec，因此离线（只连 Wi-Fi）也能放歌，且完全不走对话服务器。
//
// 流程：关键词 -> 在线搜索出歌曲 -> 拿 MP3 直链 -> 后台任务流式解码
//      -> 重采样到 codec 输出采样率（24kHz 单声道）-> AudioCodec::OutputData()
class MusicPlayer {
public:
    static MusicPlayer& GetInstance();

    // 解析音源并在后台开始播放（返回时音频可能还没出声）。
    // 返回值：false 表示解析失败，原因见 GetLastError()。
    bool Play(const std::string& keyword);

    // 从网易云「我喜欢的音乐」里随机放一首（需要已登录）。
    bool PlayLiked();

    // 停止播放并等待后台任务退出。
    void Stop();

    bool IsPlaying() const { return playing_.load(); }

    std::string GetCurrentTitle();
    std::string GetLastError();

private:
    MusicPlayer() = default;
    ~MusicPlayer();
    MusicPlayer(const MusicPlayer&) = delete;
    MusicPlayer& operator=(const MusicPlayer&) = delete;

    struct Track {
        std::string title;
        std::string artist;
        std::string url;
    };

    bool Resolve(const std::string& keyword, Track* track);
    bool ResolveLiked(Track* track);
    bool StartTrack(const Track& track);
    bool ResolveKuwo(const std::string& keyword, Track* track);
    bool ResolveNetease(const std::string& keyword, Track* track);

    void Run();
    static void TaskEntry(void* arg);

    void SetError(const std::string& error);

    std::mutex stream_mutex_;  // 保证同一时刻只有一个流任务在跑
    std::mutex state_mutex_;   // 保护 title_ / error_
    // 每次 Play/Stop 都推进代数，后台任务发现代数变化就自行退出。
    std::atomic<uint32_t> generation_{0};
    std::atomic<bool> playing_{false};
    TaskHandle_t task_ = nullptr;
    uint32_t task_gen_ = 0;
    std::string title_;
    std::string error_;
    std::string url_;
};

#endif  // MUSIC_PLAYER_H
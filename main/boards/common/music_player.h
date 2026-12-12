#ifndef MUSIC_PLAYER_H
#define MUSIC_PLAYER_H

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class LvglImage;

// 设备端音乐播放器：网易云（登录后 320k）优先、酷我兜底，带队列、暂停、上一首/下一首。
// 屏幕上的音乐界面由 MusicScreen 轮询 GetSnapshot()/TakeCover()/GetLyricLines() 渲染。
class MusicPlayer {
public:
    struct LyricLine {
        int time_ms = 0;
        std::string text;
    };

    struct Snapshot {
        bool active = false;   // 有播放任务在跑（暂停也算 active）
        bool paused = false;
        bool can_previous = false;  // 队列里还有别的歌
        bool can_next = false;
        std::string title;
        std::string artist;
        uint32_t position_ms = 0;
        uint32_t duration_ms = 0;
        uint32_t lyric_version = 0;  // 变了说明歌词换了，界面要重读
    };

    static MusicPlayer& GetInstance();

    // 按歌名搜一首并开始放（会先搜出一个小队列，方便上一首/下一首）。
    bool Play(const std::string& keyword);
    // 放「我喜欢的音乐」里的一首，并把整页装进队列。
    bool PlayLiked();
    void Stop();

    bool TogglePause();  // 返回切换后是否处于暂停；用户显式切换会同时取消语音占用
    // 和小智说话时先拿走播放（避免麦克风同时收到歌声被当成说话），对话结束自动接着放。
    void HoldForVoice();
    void ReleaseVoiceHold();
    bool IsVoiceHeld() const { return voice_hold_.load(); }
    // 用户明确暂停/停止：取消占用，对话结束后不要再自动恢复播放。
    void CancelVoiceHold();
    // 对话中点歌/切歌：新歌先静音排队，本轮回复一结束立刻出声。
    void DeferPlaybackUntilReply();
    bool ResumeAfterReplyPending() const { return resume_after_reply_.load(); }
    // 音乐正在真实出声（活跃、未暂停、未被对话占用）。
    bool IsAudible() const { return active_.load() && !paused_.load() && !voice_hold_.load(); }
    bool Next();
    bool Previous();

    bool IsActive();
    Snapshot GetSnapshot();
    std::vector<LyricLine> GetLyricLines();
    // 取走待显示的封面（只返回一次，取走后指针置空）
    std::unique_ptr<LvglImage> TakeCover();

    std::string GetCurrentTitle();
    std::string GetLastError();

    ~MusicPlayer();

private:
    MusicPlayer() = default;
    MusicPlayer(const MusicPlayer&) = delete;
    MusicPlayer& operator=(const MusicPlayer&) = delete;

    enum class Source {
        kNetease,
        kKuwo,
    };

    struct Track {
        Source source = Source::kNetease;
        std::string title;
        std::string artist;
        std::string song_id;   // 网易云歌曲 id
        std::string kuwo_rid;  // 酷我 rid
        std::string cover_url;
        std::string url;  // 解析出来的直链（空的说明还没解析）
        int duration_ms = 0;
    };

    struct TaskContext {
        MusicPlayer* player = nullptr;
        Track track;
        uint32_t generation = 0;
    };

    bool BuildNeteaseQueue(const std::string& keyword);
    bool BuildKuwoQueue(const std::string& keyword);
    bool BuildLikedQueue();
    bool ResolveNetease(const std::string& keyword, Track* track);
    bool ResolveKuwo(const std::string& keyword, Track* track);
    bool ResolveUrl(Track* track);
    bool StartIndex(size_t index);
    void StartTask(const Track& track);
    void FetchArtworkAndLyric(const Track& track);
    void SetError(const std::string& error);
    void ClearArtwork();

    static void TaskEntry(void* arg);
    void Run(TaskContext* context);

    std::mutex queue_mutex_;
    std::vector<Track> queue_;
    std::atomic<size_t> queue_index_{0};

    std::atomic<bool> active_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> voice_hold_{false};
    std::atomic<bool> voice_hold_did_pause_{false};  // hold 时真的是我们按下的暂停（说完要恢复）
    std::atomic<bool> resume_after_reply_{false};    // 回复一结束就恢复播放（点歌/切歌场景）
    std::atomic<uint32_t> position_ms_{0};
    std::atomic<uint32_t> duration_ms_{0};
    std::atomic<uint32_t> generation_{0};
    std::atomic<uint32_t> lyric_version_{0};

    TaskHandle_t task_ = nullptr;
    std::mutex stream_mutex_;  // 同一时刻只允许一个播放任务

    std::mutex state_mutex_;
    std::string title_;
    std::string artist_;
    std::string error_;

    std::mutex lyric_mutex_;
    std::vector<LyricLine> lyric_;

    std::mutex art_mutex_;
    std::unique_ptr<LvglImage> cover_;
};

#endif  // MUSIC_PLAYER_H
#ifndef NETEASE_ACCOUNT_H
#define NETEASE_ACCOUNT_H

#include <mutex>
#include <string>
#include <vector>

// 网易云账号：扫码登录、cookie 持久化、会员取流。
//
// 设计要点：
// - 只走网易云的三个老接口（unikey / qr client login / enhance player url），它们不需要
//   weapi/eapi 的 AES+RSA 加密，带 cookie 就能用，因此固件里不用移植加密库。
// - cookie 存在 NVS（命名空间 netease），掉电不丢；只有失效时才需要重新扫码。
// - 登录态判定分三种：未登录过 / 已登录 / 已过期（有 cookie 但服务端不认）。
class NeteaseAccount {
public:
    enum class State {
        kAnonymous = 0,  // 从来没登录过
        kLoggedIn,       // 有 cookie
        kExpired,        // 有 cookie，但被判定失效，需要重新扫码
    };

    enum class Poll {
        kNotStarted = 0,  // 没有进行中的登录
        kWaiting,         // 二维码待扫描
        kScanned,         // 已扫描，手机上待确认
        kConfirmed,       // 授权成功，cookie 已保存
        kExpired,         // 二维码过期
    };

    static NeteaseAccount& Get();

    State state();
    std::string Describe();

    bool HasCookie();

    // 用现有 cookie 打一次账号接口：true = 仍然有效；false = 取不到有效账号。
    // 网络问题不会改状态；只有服务端明确不认这个 cookie 时才标成 kExpired。
    bool ValidateCookie(std::string* error);

    // 用一段手动粘贴的 cookie 登录（扫码链路不通时的兜底），会先校验 MUSIC_U 是否有效
    bool SetCookie(const std::string& cookie, std::string* error);

    // 启动扫码登录：拿 unikey、把二维码画到屏幕上、起后台任务轮询。
    // 返回 false 表示启动失败（原因见 last_error）。
    bool StartQrLogin();
    // 换一张新二维码（旧 key 过期时自动续），返回新的扫码地址
    bool RefreshQrKey(std::string* qr_url);
    void CancelQrLogin();
    Poll PollQrLogin();
    std::string last_error();

    void Logout();

    // 用当前 cookie 取歌曲直链（320k）。cookie 失效时会自动把状态标成 kExpired。
    bool ResolvePlayUrl(const std::string& song_id, std::string* url);

    struct LikedSong {
        std::string id;
        std::string title;
        std::string artist;
        std::string cover_url;
        int duration_ms = 0;
    };

    // 从「我喜欢的音乐」里随机挑一首（带歌名/歌手）。没登录或歌单为空时返回 false，
    // 原因见 last_error()。uid 和歌单 id 会缓存，之后每次只发一次很小的请求。
    bool PickLikedSong(LikedSong* song);

    // 取「我喜欢的音乐」里最多 limit 首（含歌名/歌手/封面/时长），每次一条请求。
    bool FetchLikedPage(std::vector<LikedSong>* songs, int limit);

private:
    NeteaseAccount() = default;
    NeteaseAccount(const NeteaseAccount&) = delete;
    NeteaseAccount& operator=(const NeteaseAccount&) = delete;

    void EnsureLoadedLocked();
    void SaveCookieLocked();
    void SetError(const std::string& error);

    std::mutex mutex_;
    bool loaded_ = false;
    State state_ = State::kAnonymous;
    std::string cookie_;
    std::string login_key_;
    std::string error_;
    // 「我喜欢的音乐」相关缓存（登录后查一次，退出登录时清掉）
    std::string uid_;
    std::string liked_playlist_id_;
    int liked_track_count_ = 0;
};

#endif  // NETEASE_ACCOUNT_H
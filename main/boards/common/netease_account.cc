#include "netease_account.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>

#include <http.h>

#include <atomic>
#include <cstring>
#include <memory>

#include "board.h"
#include "display.h"

namespace {

constexpr const char* TAG = "NeteaseAcct";

constexpr const char* kNvsNamespace = "netease";
constexpr const char* kNvsKeyCookie = "cookie";

constexpr const char* kUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/124.0.0.0 Safari/537.36";
constexpr const char* kReferer = "https://music.163.com/";
// 带上 os=pc，服务端才会在扫码成功的响应里直接回 cookie 字段
constexpr const char* kAnonCookie = "os=pc; appver=2.9.7;";

constexpr int kPollIntervalMs = 2000;
constexpr int kPollMaxTries = 90;  // 约 3 分钟

std::atomic<bool> s_login_task_running{false};
int64_t s_last_auto_qr_us = 0;

using CJsonPtr = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

bool JsonString(const cJSON* root, const char* key, std::string* out) {
    const cJSON* item = cJSON_GetObjectItem(const_cast<cJSON*>(root), key);
    if (!cJSON_IsString(item) || item->valuestring == nullptr) {
        return false;
    }
    *out = item->valuestring;
    return true;
}

int JsonInt(const cJSON* root, const char* key, int fallback) {
    const cJSON* item = cJSON_GetObjectItem(const_cast<cJSON*>(root), key);
    return cJSON_IsNumber(item) ? static_cast<int>(item->valuedouble) : fallback;
}

// POST 表单请求。cookie 为空时不带 Cookie 头。
std::string PostForm(Http& http, const std::string& url, const std::string& body,
                     const std::string& cookie) {
    http.SetTimeout(8000);
    http.SetHeader("User-Agent", kUserAgent);
    http.SetHeader("Referer", kReferer);
    http.SetHeader("Content-Type", "application/x-www-form-urlencoded");
    http.SetHeader("Cookie", cookie.empty() ? std::string(kAnonCookie) : cookie);
    http.SetContent(std::string(body));
    if (auto opened = http.Open("POST", url); !opened) {
        ESP_LOGW(TAG, "open failed: %s", opened.error().ToString().c_str());
        return {};
    }
    auto status = http.GetStatusCode();
    if (!status || *status != 200) {
        ESP_LOGW(TAG, "http %d for %s", status ? *status : -1, url.c_str());
        http.Close();
        return {};
    }
    std::string text = http.ReadAll();
    http.Close();
    return text;
}

std::string GetWithCookie(Http& http, const std::string& url, const std::string& cookie) {
    http.SetTimeout(8000);
    http.SetHeader("User-Agent", kUserAgent);
    http.SetHeader("Referer", kReferer);
    http.SetHeader("Cookie", cookie);
    if (auto opened = http.Open("GET", url); !opened) {
        ESP_LOGW(TAG, "open failed: %s", opened.error().ToString().c_str());
        return {};
    }
    auto status = http.GetStatusCode();
    if (!status || *status != 200) {
        ESP_LOGW(TAG, "http %d for %s", status ? *status : -1, url.c_str());
        http.Close();
        return {};
    }
    std::string text = http.ReadAll();
    http.Close();
    return text;
}

void LoginTaskEntry(void* arg) {
    std::unique_ptr<std::string> qr_url(static_cast<std::string*>(arg));
    auto* display = Board::GetInstance().GetDisplay();

    if (display != nullptr && qr_url != nullptr) {
        if (!display->ShowQrCode("登录网易云音乐", "用手机网易云 App 扫码登录", qr_url->c_str())) {
            ESP_LOGW(TAG, "display does not support qr code");
        }
    }

    int outcome = 0;  // 0 超时 1 成功 2 过期
    int polls = 0;
    int refreshes = 0;
    int qr_seq = 1;
    int last_code = -1;
    bool scanned_notified = false;
    const int64_t started_ms = esp_timer_get_time() / 1000;
    // key 只有 5 分钟寿命：过期就换新码，最多换 10 次（约 30 分钟），用户什么时候
    // 拿起手机都有活码可扫。每换一张屏幕上的提示带序号，方便对着日志排查。
    constexpr int kMaxQrRefreshes = 10;
    for (int i = 0; i < kPollMaxTries && qr_url != nullptr; ++i) {
        // 扫过之后大概率马上确认，把轮询间隔压短，别让用户以为卡住了
        vTaskDelay(pdMS_TO_TICKS(scanned_notified ? 500 : kPollIntervalMs));
        ++polls;
        auto result = NeteaseAccount::Get().PollQrLogin();
        const int code = (result == NeteaseAccount::Poll::kConfirmed)  ? 803
                         : (result == NeteaseAccount::Poll::kScanned)  ? 802
                         : (result == NeteaseAccount::Poll::kExpired)  ? 800
                                                                     : -1;
        // 只在状态跳变时打日志，避免 2 秒一条把串口刷满
        if (code != last_code) {
            ESP_LOGI(TAG, "qr state -> %d at %us (qr #%d, poll #%d)", code,
                     static_cast<unsigned>((esp_timer_get_time() - started_ms * 1000) / 1000000),
                     qr_seq, polls);
            last_code = code;
        }
        if (result == NeteaseAccount::Poll::kConfirmed) {
            outcome = 1;
            break;
        }
        if (result == NeteaseAccount::Poll::kScanned) {
            if (!scanned_notified) {
                scanned_notified = true;
                ESP_LOGI(TAG, "qr scanned, waiting for confirm");
                if (display != nullptr) {
                    display->ShowQrCode("登录网易云音乐", "已扫码，请在手机上点「确认登录」",
                                        qr_url->c_str());
                }
            }
            continue;
        }
        if (result == NeteaseAccount::Poll::kExpired) {
            std::string fresh;
            if (refreshes < kMaxQrRefreshes &&
                NeteaseAccount::Get().RefreshQrKey(&fresh)) {
                ESP_LOGW(TAG, "qr key expired after %d polls, refreshing (#%d)", polls, refreshes);
                ++refreshes;
                ++qr_seq;
                polls = 0;
                last_code = -1;
                if (display != nullptr) {
                    char hint[96];
                    snprintf(hint, sizeof(hint), "第 %d 张码，用手机网易云 App 扫这个", qr_seq);
                    display->ShowQrCode("登录网易云音乐", hint, fresh.c_str());
                }
                continue;
            }
            outcome = 2;
            break;
        }
    }

    if (display != nullptr) {
        display->HideQrCode();
        if (outcome == 1) {
            display->ShowNotification("网易云登录成功", 3000);
        } else if (outcome == 2) {
            display->ShowNotification("二维码已过期，请重新登录", 3000);
        } else {
            display->ShowNotification("登录超时，请重试", 3000);
        }
    }

    ESP_LOGI(TAG, "login task finished, outcome=%d after %d polls", outcome, polls);
    s_login_task_running.store(false);
    vTaskDelete(nullptr);
}

}  // namespace

NeteaseAccount& NeteaseAccount::Get() {
    static NeteaseAccount instance;
    return instance;
}

void NeteaseAccount::EnsureLoadedLocked() {
    if (loaded_) {
        return;
    }
    loaded_ = true;

    nvs_handle_t handle = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        state_ = State::kAnonymous;
        return;
    }

    size_t length = 0;
    if (nvs_get_str(handle, kNvsKeyCookie, nullptr, &length) == ESP_OK && length > 1) {
        std::string buffer(length, '\0');
        if (nvs_get_str(handle, kNvsKeyCookie, buffer.data(), &length) == ESP_OK) {
            cookie_.assign(buffer.c_str());
        }
    }
    nvs_close(handle);

    state_ = cookie_.empty() ? State::kAnonymous : State::kLoggedIn;
    if (!cookie_.empty()) {
        ESP_LOGI(TAG, "loaded netease cookie (%u bytes)", static_cast<unsigned>(cookie_.size()));
    }
}

void NeteaseAccount::SaveCookieLocked() {
    nvs_handle_t handle = 0;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGE(TAG, "failed to open nvs namespace");
        return;
    }
    if (cookie_.empty()) {
        nvs_erase_key(handle, kNvsKeyCookie);
    } else {
        nvs_set_str(handle, kNvsKeyCookie, cookie_.c_str());
    }
    nvs_commit(handle);
    nvs_close(handle);
}

void NeteaseAccount::SetError(const std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    error_ = error;
}

std::string NeteaseAccount::last_error() {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_;
}

NeteaseAccount::State NeteaseAccount::state() {
    std::lock_guard<std::mutex> lock(mutex_);
    EnsureLoadedLocked();
    return state_;
}

bool NeteaseAccount::HasCookie() {
    std::lock_guard<std::mutex> lock(mutex_);
    EnsureLoadedLocked();
    return !cookie_.empty();
}

bool NeteaseAccount::ValidateCookie(std::string* error) {
    std::string cookie;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        EnsureLoadedLocked();
        cookie = cookie_;
    }
    if (cookie.empty()) {
        if (error != nullptr) {
            *error = "还没登录";
        }
        return false;
    }
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        if (error != nullptr) {
            *error = "没有网络";
        }
        return false;
    }
    auto http = network->CreateHttp(3);
    if (!http) {
        if (error != nullptr) {
            *error = "创建 HTTP 客户端失败";
        }
        return false;
    }
    http->SetTimeout(8000);
    http->SetHeader("User-Agent", kUserAgent);
    http->SetHeader("Referer", kReferer);
    http->SetHeader("Cookie", cookie);
    if (auto opened = http->Open("GET", "https://music.163.com/api/nuser/account/get"); !opened) {
        http->Close();
        if (error != nullptr) {
            *error = "连不上网易云";
        }
        return false;
    }

    std::string body;
    char buf[512];
    while (body.size() < 32 * 1024) {
        auto read = http->Read(buf, sizeof(buf));
        if (!read || *read <= 0) {
            break;
        }
        body.append(buf, static_cast<size_t>(*read));
    }
    http->Close();

    CJsonPtr root(cJSON_Parse(body.c_str()), cJSON_Delete);
    const cJSON* account = root ? cJSON_GetObjectItem(root.get(), "account") : nullptr;
    const int uid = cJSON_IsObject(account) ? JsonInt(account, "id", 0) : 0;
    if (uid > 0) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            uid_ = std::to_string(uid);
            if (state_ == State::kExpired) {
                state_ = State::kLoggedIn;
            }
        }
        return true;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = State::kExpired;
    }
    if (error != nullptr) {
        *error = "cookie 已失效";
    }
    ESP_LOGW(TAG, "stored cookie rejected, body=%.160s", body.c_str());
    return false;
}

std::string NeteaseAccount::Describe() {
    std::lock_guard<std::mutex> lock(mutex_);
    EnsureLoadedLocked();
    switch (state_) {
        case State::kLoggedIn:
            return "网易云已登录（会员音质 320k 可用）";
        case State::kExpired:
            return "网易云登录已过期，需要重新扫码";
        default:
            return "还没有登录网易云";
    }
}

bool NeteaseAccount::RefreshQrKey(std::string* qr_url) {
    if (qr_url == nullptr) {
        return false;
    }

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        SetError("没有网络");
        return false;
    }
    auto http = network->CreateHttp(3);
    if (!http) {
        SetError("创建 HTTP 客户端失败");
        return false;
    }

    const std::string body =
        PostForm(*http, "https://music.163.com/api/login/qrcode/unikey", "type=1", "");
    CJsonPtr root(cJSON_Parse(body.c_str()), cJSON_Delete);
    if (!root) {
        ESP_LOGW(TAG, "unikey bad response, body=%.160s", body.c_str());
        SetError("网易云登录接口没有返回可解析的内容");
        return false;
    }
    std::string key;
    if (!JsonString(root.get(), "unikey", &key) || key.empty()) {
        ESP_LOGW(TAG, "unikey missing, body=%.160s", body.c_str());
        SetError("没有拿到登录二维码 key，稍后再试");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        login_key_ = key;
        error_.clear();
    }

    *qr_url = "https://music.163.com/login?codekey=" + key;
    ESP_LOGI(TAG, "qr key ready, unikey=%s url=%s", key.c_str(), qr_url->c_str());
    return true;
}

bool NeteaseAccount::StartQrLogin() {
    if (s_login_task_running.load()) {
        SetError("扫码登录已经开始了，请直接用手机扫屏幕上的二维码");
        return false;
    }

    std::string qr_url;
    if (!RefreshQrKey(&qr_url)) {
        return false;
    }

    auto* arg = new std::string(qr_url);
    s_login_task_running.store(true);
    if (xTaskCreate(&LoginTaskEntry, "netease_login", 8192, arg, 4, nullptr) != pdPASS) {
        s_login_task_running.store(false);
        delete arg;
        SetError("创建登录任务失败");
        return false;
    }
    ESP_LOGI(TAG, "qr login started");
    return true;
}

void NeteaseAccount::CancelQrLogin() {
    std::lock_guard<std::mutex> lock(mutex_);
    login_key_.clear();
}

NeteaseAccount::Poll NeteaseAccount::PollQrLogin() {
    std::string key;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        key = login_key_;
    }
    if (key.empty()) {
        return Poll::kNotStarted;
    }

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return Poll::kWaiting;
    }
    auto http = network->CreateHttp(3);
    if (!http) {
        return Poll::kWaiting;
    }

    const std::string body = PostForm(*http, "https://music.163.com/api/login/qrcode/client/login",
                                      "key=" + key + "&type=1", "");
    if (body.empty()) {
        return Poll::kWaiting;  // 网络抖一下不算失败，下一轮继续
    }

    CJsonPtr root(cJSON_Parse(body.c_str()), cJSON_Delete);
    if (!root) {
        return Poll::kWaiting;
    }

    const int code = JsonInt(root.get(), "code", 0);
    ESP_LOGI(TAG, "qr poll code=%d body=%.120s", code, body.c_str());
    switch (code) {
        case 800:
            CancelQrLogin();
            return Poll::kExpired;
        case 802:
            return Poll::kScanned;
        case 803: {
            std::string cookie;
            JsonString(root.get(), "cookie", &cookie);
            if (cookie.empty()) {
                // 部分接口版本把凭据放在 data 下，这里一并兜住
                const cJSON* data = cJSON_GetObjectItem(root.get(), "data");
                if (cJSON_IsObject(data)) {
                    JsonString(data, "cookie", &cookie);
                }
            }
            // 打全一点：803 却拿不到凭据时，只有整包体才能看出服务器到底给了什么
            ESP_LOGI(TAG, "qr confirmed, cookie_len=%u body=%.600s", (unsigned)cookie.size(),
                     body.c_str());
            if (cookie.empty()) {
                SetError("扫码成功但没有拿到登录凭据");
                CancelQrLogin();
                return Poll::kExpired;
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                cookie_ = cookie;
                state_ = State::kLoggedIn;
                login_key_.clear();
                error_.clear();
                SaveCookieLocked();
            }
            ESP_LOGI(TAG, "netease login ok, cookie saved");
            return Poll::kConfirmed;
        }
        default:
            break;
    }
    return Poll::kWaiting;
}

bool NeteaseAccount::SetCookie(const std::string& cookie, std::string* error) {
    auto fail = [error](const char* why) {
        if (error != nullptr) {
            *error = why;
        }
        return false;
    };

    std::string trimmed;
    trimmed.reserve(cookie.size());
    for (char ch : cookie) {
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == '"' || ch == '\'') {
            continue;
        }
        trimmed.push_back(ch);
    }
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == ';')) {
        trimmed.erase(trimmed.begin());
    }
    if (trimmed.find("MUSIC_U=") == std::string::npos) {
        return fail("这段内容里没有 MUSIC_U，请从浏览器里整段复制 cookie");
    }
    if (trimmed.size() > 4096) {
        return fail("cookie 太长");
    }

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return fail("没有网络");
    }
    auto http = network->CreateHttp(3);
    if (!http) {
        return fail("创建 HTTP 客户端失败");
    }
    http->SetTimeout(10000);
    http->SetHeader("User-Agent", kUserAgent);
    http->SetHeader("Referer", kReferer);
    http->SetHeader("Cookie", trimmed);
    if (auto opened = http->Open("GET", "https://music.163.com/api/nuser/account/get"); !opened) {
        http->Close();
        return fail("连不上网易云");
    }

    std::string body;
    char buf[512];
    while (body.size() < 64 * 1024) {
        auto read = http->Read(buf, sizeof(buf));
        if (!read || *read <= 0) {
            break;
        }
        body.append(buf, static_cast<size_t>(*read));
    }
    http->Close();

    CJsonPtr root(cJSON_Parse(body.c_str()), cJSON_Delete);
    const cJSON* account = root ? cJSON_GetObjectItem(root.get(), "account") : nullptr;
    const int uid = cJSON_IsObject(account) ? JsonInt(account, "id", 0) : 0;
    if (uid <= 0) {
        ESP_LOGW(TAG, "cookie rejected, body=%.200s", body.c_str());
        return fail("cookie 无效或已过期，请重新复制");
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        cookie_ = trimmed;
        uid_ = std::to_string(uid);
        state_ = State::kLoggedIn;
        login_key_.clear();
        error_.clear();
        SaveCookieLocked();
    }
    ESP_LOGI(TAG, "cookie accepted, uid=%d", uid);
    return true;
}

void NeteaseAccount::Logout() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        EnsureLoadedLocked();
        cookie_.clear();
        login_key_.clear();
        uid_.clear();
        liked_playlist_id_.clear();
        liked_track_count_ = 0;
        state_ = State::kAnonymous;
        SaveCookieLocked();
    }
    ESP_LOGI(TAG, "netease cookie cleared");
}

bool NeteaseAccount::PickLikedSong(LikedSong* song) {
    if (song == nullptr) {
        return false;
    }

    std::string cookie;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        EnsureLoadedLocked();
        cookie = cookie_;
    }
    if (cookie.empty()) {
        SetError("还没有登录网易云，先说\"登录网易云\"扫码");
        return false;
    }

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        SetError("没有网络");
        return false;
    }

    std::string uid;
    std::string playlist_id;
    int track_count = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        uid = uid_;
        playlist_id = liked_playlist_id_;
        track_count = liked_track_count_;
    }

    // 1) 取 uid：cookie 还有效才能拿到 account.id
    if (uid.empty()) {
        auto http = network->CreateHttp(3);
        if (!http) {
            SetError("创建 HTTP 客户端失败");
            return false;
        }
        const std::string body =
            GetWithCookie(*http, "https://music.163.com/api/nuser/account/get", cookie);
        CJsonPtr root(body.empty() ? nullptr : cJSON_Parse(body.c_str()), cJSON_Delete);
        if (!root) {
            SetError("网易云账号信息接口没有返回内容");
            return false;
        }
        const int code = JsonInt(root.get(), "code", 0);
        if (code == 301 || code == -462) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                state_ = State::kExpired;
            }
            SetError("网易云登录已过期，说\"登录网易云\"重新扫码");
            return false;
        }
        std::string fetched;
        cJSON* account = cJSON_GetObjectItem(root.get(), "account");
        if (cJSON_IsObject(account)) {
            cJSON* id = cJSON_GetObjectItem(account, "id");
            if (cJSON_IsNumber(id)) {
                fetched = std::to_string(static_cast<long long>(id->valuedouble));
            }
        }
        if (fetched.empty()) {
            SetError("没有拿到网易云用户 id");
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            uid_ = fetched;
        }
        uid = fetched;
    }

    // 2) 找「我喜欢的音乐」歌单（specialType==5，或名字里带"喜欢"）
    if (playlist_id.empty()) {
        auto http = network->CreateHttp(3);
        if (!http) {
            SetError("创建 HTTP 客户端失败");
            return false;
        }
        const std::string url =
            "https://music.163.com/api/user/playlist?uid=" + uid + "&limit=1000&offset=0";
        const std::string body = GetWithCookie(*http, url, cookie);
        CJsonPtr root(body.empty() ? nullptr : cJSON_Parse(body.c_str()), cJSON_Delete);
        if (!root) {
            SetError("读取网易云歌单列表失败");
            return false;
        }
        cJSON* playlists = cJSON_GetObjectItem(root.get(), "playlist");
        for (cJSON* p = cJSON_IsArray(playlists) ? playlists->child : nullptr; p != nullptr;
             p = p->next) {
            const int special = JsonInt(p, "specialType", 0);
            std::string name;
            JsonString(p, "name", &name);
            if (special != 5 && name.find("喜欢") == std::string::npos) {
                continue;
            }
            cJSON* id = cJSON_GetObjectItem(p, "id");
            if (!cJSON_IsNumber(id)) {
                continue;
            }
            playlist_id = std::to_string(static_cast<long long>(id->valuedouble));
            track_count = JsonInt(p, "trackCount", 0);
            break;
        }
        if (playlist_id.empty()) {
            SetError("没有找到「我喜欢的音乐」歌单");
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            liked_playlist_id_ = playlist_id;
            liked_track_count_ = track_count;
        }
        ESP_LOGI(TAG, "liked playlist id=%s (%d songs)", playlist_id.c_str(), track_count);
    }

    // 3) 曲目数缺失（缓存老/刚收藏）就补一次
    if (track_count <= 0) {
        auto http = network->CreateHttp(3);
        if (http) {
            const std::string url =
                "https://music.163.com/api/v6/playlist/detail?id=" + playlist_id + "&n=0&s=0";
            const std::string body = GetWithCookie(*http, url, cookie);
            CJsonPtr root(body.empty() ? nullptr : cJSON_Parse(body.c_str()), cJSON_Delete);
            if (root) {
                cJSON* pl = cJSON_GetObjectItem(root.get(), "playlist");
                if (cJSON_IsObject(pl)) {
                    track_count = JsonInt(pl, "trackCount", 0);
                    std::lock_guard<std::mutex> lock(mutex_);
                    liked_track_count_ = track_count;
                }
            }
        }
    }
    if (track_count <= 0) {
        SetError("「我喜欢的音乐」还是空的");
        return false;
    }

    // 4) 随机一首：v6 playlist/detail 支持 n/s 分页，只取一条，响应很小
    for (int attempt = 0; attempt < 3; ++attempt) {
        const int offset = static_cast<int>(esp_random() % static_cast<uint32_t>(track_count));
        auto http = network->CreateHttp(4);
        if (!http) {
            SetError("创建 HTTP 客户端失败");
            return false;
        }
        const std::string url = "https://music.163.com/api/v6/playlist/detail?id=" + playlist_id +
                                "&n=1&s=" + std::to_string(offset);
        const std::string body = GetWithCookie(*http, url, cookie);
        CJsonPtr root(body.empty() ? nullptr : cJSON_Parse(body.c_str()), cJSON_Delete);
        cJSON* pl = root ? cJSON_GetObjectItem(root.get(), "playlist") : nullptr;
        cJSON* tracks = cJSON_IsObject(pl) ? cJSON_GetObjectItem(pl, "tracks") : nullptr;
        cJSON* t = cJSON_IsArray(tracks) ? tracks->child : nullptr;
        if (t == nullptr || !cJSON_IsObject(t)) {
            continue;
        }
        cJSON* id = cJSON_GetObjectItem(t, "id");
        std::string title;
        std::string artist;
        JsonString(t, "name", &title);
        cJSON* ar = cJSON_GetObjectItem(t, "ar");
        if (!cJSON_IsArray(ar)) {
            ar = cJSON_GetObjectItem(t, "artists");
        }
        if (cJSON_IsArray(ar) && ar->child != nullptr) {
            JsonString(ar->child, "name", &artist);
        }
        if (!cJSON_IsNumber(id) || title.empty()) {
            continue;
        }
        song->id = std::to_string(static_cast<long long>(id->valuedouble));
        song->title = title;
        song->artist = artist;
        ESP_LOGI(TAG, "liked pick: %s - %s (%s)", artist.c_str(), title.c_str(), song->id.c_str());
        return true;
    }

    // 5) track/all 不可用时的兜底：拉前 100 首简介，从里面随机
    {
        auto http = network->CreateHttp(4);
        if (http) {
            const std::string url =
                "https://music.163.com/api/v6/playlist/detail?id=" + playlist_id + "&n=100&s=0";
            const std::string body = GetWithCookie(*http, url, cookie);
            CJsonPtr root(body.empty() ? nullptr : cJSON_Parse(body.c_str()), cJSON_Delete);
            cJSON* pl = root ? cJSON_GetObjectItem(root.get(), "playlist") : nullptr;
            cJSON* tracks = cJSON_IsObject(pl) ? cJSON_GetObjectItem(pl, "tracks") : nullptr;
            if (cJSON_IsArray(tracks)) {
                int count = 0;
                for (cJSON* t = tracks->child; t != nullptr; t = t->next) {
                    if (cJSON_IsObject(t)) {
                        ++count;
                    }
                }
                if (count > 0) {
                    const int want = static_cast<int>(esp_random() % static_cast<uint32_t>(count));
                    cJSON* t = tracks->child;
                    for (int i = 0; t != nullptr && i < want; t = t->next) {
                        if (cJSON_IsObject(t)) {
                            ++i;
                        }
                    }
                    if (t != nullptr) {
                        cJSON* id = cJSON_GetObjectItem(t, "id");
                        std::string title;
                        std::string artist;
                        JsonString(t, "name", &title);
                        cJSON* ar = cJSON_GetObjectItem(t, "ar");
                        if (cJSON_IsArray(ar) && ar->child != nullptr) {
                            JsonString(ar->child, "name", &artist);
                        }
                        if (cJSON_IsNumber(id) && !title.empty()) {
                            song->id = std::to_string(static_cast<long long>(id->valuedouble));
                            song->title = title;
                            song->artist = artist;
                            ESP_LOGI(TAG, "liked pick (detail): %s - %s", artist.c_str(),
                                     title.c_str());
                            return true;
                        }
                    }
                }
            }
        }
    }

    SetError("读取「我喜欢的音乐」失败，稍后再试");
    return false;
}

bool NeteaseAccount::FetchLikedPage(std::vector<LikedSong>* songs, int limit) {
    if (songs == nullptr) {
        return false;
    }
    songs->clear();
    if (limit <= 0) {
        return false;
    }

    std::string cookie;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        EnsureLoadedLocked();
        cookie = cookie_;
    }
    if (cookie.empty()) {
        SetError("还没有登录网易云，先说\"登录网易云\"扫码");
        return false;
    }
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        SetError("没有网络");
        return false;
    }

    std::string uid;
    std::string playlist_id;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        uid = uid_;
        playlist_id = liked_playlist_id_;
    }

    // uid：cookie 还有效才能拿到 account.id
    if (uid.empty()) {
        auto http = network->CreateHttp(3);
        if (!http) {
            SetError("创建 HTTP 客户端失败");
            return false;
        }
        const std::string body =
            GetWithCookie(*http, "https://music.163.com/api/nuser/account/get", cookie);
        CJsonPtr root(body.empty() ? nullptr : cJSON_Parse(body.c_str()), cJSON_Delete);
        if (!root) {
            SetError("网易云账号信息接口没有返回内容");
            return false;
        }
        const int code = JsonInt(root.get(), "code", 0);
        if (code == 301 || code == -462) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                state_ = State::kExpired;
            }
            SetError("网易云登录已过期，说\"登录网易云\"重新扫码");
            return false;
        }
        cJSON* account = cJSON_GetObjectItem(root.get(), "account");
        cJSON* id = cJSON_IsObject(account) ? cJSON_GetObjectItem(account, "id") : nullptr;
        if (cJSON_IsNumber(id)) {
            uid = std::to_string(static_cast<long long>(id->valuedouble));
            std::lock_guard<std::mutex> lock(mutex_);
            uid_ = uid;
        }
    }
    if (uid.empty()) {
        SetError("没有拿到网易云用户 id");
        return false;
    }

    // 找「我喜欢的音乐」歌单（specialType==5，或名字带"喜欢"）
    if (playlist_id.empty()) {
        auto http = network->CreateHttp(3);
        if (!http) {
            SetError("创建 HTTP 客户端失败");
            return false;
        }
        const std::string url =
            "https://music.163.com/api/user/playlist?uid=" + uid + "&limit=1000&offset=0";
        const std::string body = GetWithCookie(*http, url, cookie);
        CJsonPtr root(body.empty() ? nullptr : cJSON_Parse(body.c_str()), cJSON_Delete);
        if (!root) {
            SetError("读取网易云歌单列表失败");
            return false;
        }
        cJSON* playlists = cJSON_GetObjectItem(root.get(), "playlist");
        for (cJSON* p = cJSON_IsArray(playlists) ? playlists->child : nullptr; p != nullptr;
             p = p->next) {
            const int special = JsonInt(p, "specialType", 0);
            std::string name;
            JsonString(p, "name", &name);
            if (special != 5 && name.find("喜欢") == std::string::npos) {
                continue;
            }
            cJSON* id = cJSON_GetObjectItem(p, "id");
            if (!cJSON_IsNumber(id)) {
                continue;
            }
            playlist_id = std::to_string(static_cast<long long>(id->valuedouble));
            break;
        }
        if (playlist_id.empty()) {
            SetError("没有找到「我喜欢的音乐」歌单");
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        liked_playlist_id_ = playlist_id;
    }

    // 一次取一页（v6 playlist/detail 的 n/s 分页），只要歌单前 limit 首
    auto http = network->CreateHttp(5);
    if (!http) {
        SetError("创建 HTTP 客户端失败");
        return false;
    }
    const std::string url = "https://music.163.com/api/v6/playlist/detail?id=" + playlist_id +
                            "&n=" + std::to_string(limit) + "&s=0";
    const std::string body = GetWithCookie(*http, url, cookie);
    CJsonPtr root(body.empty() ? nullptr : cJSON_Parse(body.c_str()), cJSON_Delete);
    cJSON* pl = root ? cJSON_GetObjectItem(root.get(), "playlist") : nullptr;
    cJSON* tracks = cJSON_IsObject(pl) ? cJSON_GetObjectItem(pl, "tracks") : nullptr;
    if (cJSON_IsArray(tracks)) {
        for (cJSON* t = tracks->child; t != nullptr; t = t->next) {
            if (!cJSON_IsObject(t)) {
                continue;
            }
            cJSON* id = cJSON_GetObjectItem(t, "id");
            std::string title;
            JsonString(t, "name", &title);
            if (!cJSON_IsNumber(id) || title.empty()) {
                continue;
            }
            LikedSong song;
            song.id = std::to_string(static_cast<long long>(id->valuedouble));
            song.title = title;
            cJSON* ar = cJSON_GetObjectItem(t, "ar");
            if (!cJSON_IsArray(ar)) {
                ar = cJSON_GetObjectItem(t, "artists");
            }
            if (cJSON_IsArray(ar) && ar->child != nullptr) {
                JsonString(ar->child, "name", &song.artist);
            }
            cJSON* al = cJSON_GetObjectItem(t, "al");
            if (!cJSON_IsObject(al)) {
                al = cJSON_GetObjectItem(t, "album");
            }
            if (cJSON_IsObject(al)) {
                JsonString(al, "picUrl", &song.cover_url);
            }
            cJSON* dt = cJSON_GetObjectItem(t, "dt");
            if (!cJSON_IsNumber(dt)) {
                dt = cJSON_GetObjectItem(t, "duration");
            }
            if (cJSON_IsNumber(dt)) {
                song.duration_ms = static_cast<int>(dt->valuedouble);
            }
            songs->push_back(std::move(song));
            if (static_cast<int>(songs->size()) >= limit) {
                break;
            }
        }
    }
    if (songs->empty()) {
        SetError("「我喜欢的音乐」没取到歌");
        return false;
    }
    ESP_LOGI(TAG, "liked page: %u songs (playlist %s)", static_cast<unsigned>(songs->size()),
             playlist_id.c_str());
    return true;
}

bool NeteaseAccount::ResolvePlayUrl(const std::string& song_id, std::string* url) {
    if (url == nullptr || song_id.empty()) {
        return false;
    }

    std::string cookie;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        EnsureLoadedLocked();
        cookie = cookie_;
    }
    if (cookie.empty()) {
        return false;  // 未登录：交给匿名音源
    }

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return false;
    }
    auto http = network->CreateHttp(3);
    if (!http) {
        return false;
    }

    const std::string request =
        "https://music.163.com/api/song/enhance/player/url?ids=%5B" + song_id + "%5D&br=320000";
    const std::string body = GetWithCookie(*http, request, cookie);
    if (body.empty()) {
        return false;
    }

    CJsonPtr root(cJSON_Parse(body.c_str()), cJSON_Delete);
    if (!root) {
        return false;
    }
    cJSON* data = cJSON_GetObjectItem(root.get(), "data");
    if (!cJSON_IsArray(data) || data->child == nullptr) {
        return false;
    }
    cJSON* first = data->child;
    std::string resolved;
    if (JsonString(first, "url", &resolved) && !resolved.empty()) {
        *url = resolved;
        ESP_LOGI(TAG, "resolved 320k url for %s", song_id.c_str());
        return true;
    }

    // 拿不到直链：可能是会员过期、也可能只是这首要付费
    const int code = JsonInt(first, "code", 0);
    ESP_LOGW(TAG, "no playable url for %s (code=%d)", song_id.c_str(), code);
    if (code == 301 || code == 401 || code == 403 || code == -110) {
        bool expired = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ != State::kExpired) {
                state_ = State::kExpired;
                expired = true;
            }
        }
        if (expired) {
            ESP_LOGW(TAG, "netease cookie looks expired");
            // 只在过期时才把二维码弹出来，且 5 分钟内不重复弹
            const int64_t now = esp_timer_get_time();
            if (now - s_last_auto_qr_us > 300LL * 1000 * 1000 && !s_login_task_running.load()) {
                s_last_auto_qr_us = now;
                StartQrLogin();
            }
        }
    }
    return false;
}
#include "netease_account.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>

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
template <typename HttpT>
std::string PostForm(HttpT& http, const std::string& url, const std::string& body,
                     const std::string& cookie) {
    http.SetTimeout(8000);
    http.SetHeader("User-Agent", kUserAgent);
    http.SetHeader("Referer", kReferer);
    http.SetHeader("Content-Type", "application/x-www-form-urlencoded");
    http.SetHeader("Cookie", cookie.empty() ? std::string(kAnonCookie) : cookie);
    http.SetContent(body);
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

template <typename HttpT>
std::string GetWithCookie(HttpT& http, const std::string& url, const std::string& cookie) {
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
    for (int i = 0; i < kPollMaxTries && qr_url != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(kPollIntervalMs));
        auto result = NeteaseAccount::Get().PollQrLogin();
        if (result == NeteaseAccount::Poll::kConfirmed) {
            outcome = 1;
            break;
        }
        if (result == NeteaseAccount::Poll::kExpired) {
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

    ESP_LOGI(TAG, "login task finished, outcome=%d", outcome);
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

bool NeteaseAccount::StartQrLogin() {
    if (s_login_task_running.load()) {
        SetError("扫码登录已经开始了，请直接用手机扫屏幕上的二维码");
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
        SetError("网易云登录接口没有返回可解析的内容");
        return false;
    }
    std::string key;
    if (!JsonString(root.get(), "unikey", &key) || key.empty()) {
        SetError("没有拿到登录二维码 key，稍后再试");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        login_key_ = key;
        error_.clear();
    }

    auto* arg = new std::string("https://music.163.com/login?codekey=" + key);
    s_login_task_running.store(true);
    if (xTaskCreate(&LoginTaskEntry, "netease_login", 8192, arg, 4, nullptr) != pdPASS) {
        s_login_task_running.store(false);
        delete arg;
        SetError("创建登录任务失败");
        return false;
    }
    ESP_LOGI(TAG, "qr login started, unikey=%s", key.c_str());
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

void NeteaseAccount::Logout() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        EnsureLoadedLocked();
        cookie_.clear();
        login_key_.clear();
        state_ = State::kAnonymous;
        SaveCookieLocked();
    }
    ESP_LOGI(TAG, "netease cookie cleared");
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
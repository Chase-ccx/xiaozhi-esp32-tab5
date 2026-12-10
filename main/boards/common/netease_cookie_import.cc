#include "netease_cookie_import.h"

#include <cstring>
#include <string>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <esp_err.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "netease_account.h"

namespace {

constexpr const char* kTag = "NeteaseImport";
constexpr uint16_t kBeaconPort = 8765;
constexpr size_t kMaxCookieBytes = 2048;

struct HttpBuffer {
    std::string body;
    bool too_big = false;
};

esp_err_t OnHttpEvent(esp_http_client_event_t* evt) {
    auto* buffer = static_cast<HttpBuffer*>(evt->user_data);
    if (buffer == nullptr || evt->event_id != HTTP_EVENT_ON_DATA) {
        return ESP_OK;
    }
    if (buffer->body.size() + static_cast<size_t>(evt->data_len) > kMaxCookieBytes) {
        buffer->too_big = true;
        return ESP_OK;
    }
    buffer->body.append(static_cast<const char*>(evt->data), evt->data_len);
    return ESP_OK;
}

std::string Trim(std::string text) {
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) {
        text.pop_back();
    }
    size_t start = 0;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t')) {
        ++start;
    }
    return text.substr(start);
}

// 等一条广播，返回发广播那台电脑的 IP 和它的 HTTP 端口。
bool WaitForBeacon(std::string* host, std::string* port, int timeout_ms, std::string* error) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        *error = "建不了 UDP socket";
        return false;
    }

    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(kBeaconPort);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        *error = "绑定 8765 端口失败";
        ::close(fd);
        return false;
    }

    const int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000;
    char packet[96];
    bool found = false;
    while (esp_timer_get_time() < deadline) {
        const int64_t left = deadline - esp_timer_get_time();
        timeval tv{};
        tv.tv_sec = static_cast<time_t>(left / 1000000);
        tv.tv_usec = static_cast<suseconds_t>(left % 1000000);
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        sockaddr_in from{};
        socklen_t from_len = sizeof(from);
        const int n = ::recvfrom(fd, packet, sizeof(packet) - 1, 0,
                                 reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n <= 0) {
            break;
        }
        packet[n] = '\0';
        const std::string payload(packet);
        if (payload.rfind("XIAOZHI_COOKIE", 0) != 0) {
            continue;
        }
        *host = inet_ntoa(from.sin_addr);
        const size_t space = payload.find(' ');
        *port = space == std::string::npos ? std::to_string(kBeaconPort)
                                           : Trim(payload.substr(space + 1));
        found = true;
        break;
    }
    ::close(fd);
    if (!found) {
        *error = "没有收到电脑端广播（电脑上的推送脚本没开？防火墙？）";
    }
    return found;
}

}  // namespace

namespace netease_import {

bool ImportCookie(std::string* error, int timeout_ms) {
    std::string message;
    if (error == nullptr) {
        error = &message;
    }

    std::string host;
    std::string port;
    ESP_LOGI(kTag, "waiting for cookie beacon on udp/%u", static_cast<unsigned>(kBeaconPort));
    if (!WaitForBeacon(&host, &port, timeout_ms, error)) {
        return false;
    }
    ESP_LOGI(kTag, "beacon from %s:%s", host.c_str(), port.c_str());

    const std::string url = "http://" + host + ":" + port + "/netease_cookie.txt";
    HttpBuffer buffer;
    esp_http_client_config_t config{};
    config.url = url.c_str();
    config.timeout_ms = 8000;
    config.event_handler = OnHttpEvent;
    config.user_data = &buffer;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        *error = "HTTP 客户端初始化失败";
        return false;
    }
    const esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        *error = std::string("取 cookie 失败：") + esp_err_to_name(err);
        return false;
    }
    if (status != 200) {
        *error = "电脑端返回了 HTTP " + std::to_string(status);
        return false;
    }
    if (buffer.too_big) {
        *error = "cookie 太长";
        return false;
    }

    const std::string cookie = Trim(buffer.body);
    if (cookie.find("MUSIC_U=") == std::string::npos) {
        *error = "取回的内容里没有 MUSIC_U";
        return false;
    }
    ESP_LOGI(kTag, "got cookie (%u bytes), validating", static_cast<unsigned>(cookie.size()));
    if (!NeteaseAccount::Get().SetCookie(cookie, error)) {
        return false;
    }
    ESP_LOGI(kTag, "cookie imported and saved");
    return true;
}

namespace {

void AutoImportTask(void*) {
    // 开机先等 WiFi 连上，再去找电脑，避免白等一轮广播超时。
    vTaskDelay(pdMS_TO_TICKS(16000));
    for (int attempt = 0; attempt < 3; ++attempt) {
        auto& account = NeteaseAccount::Get();
        bool need_import = !account.HasCookie();
        if (!need_import) {
            std::string why;
            if (!account.ValidateCookie(&why)) {
                ESP_LOGW(kTag, "stored cookie check failed: %s", why.c_str());
                need_import = account.state() == NeteaseAccount::State::kExpired;
            }
        }
        if (!need_import) {
            ESP_LOGI(kTag, "local cookie ok, skip lan import");
            break;
        }
        std::string error;
        if (ImportCookie(&error, 8000)) {
            ESP_LOGI(kTag, "auto import from lan succeeded");
            break;
        }
        ESP_LOGW(kTag, "auto import attempt %d failed: %s", attempt + 1, error.c_str());
        vTaskDelay(pdMS_TO_TICKS(6000));
    }
    vTaskDelete(nullptr);
}

}  // namespace

void StartLanAutoImport() {
    if (xTaskCreate(AutoImportTask, "cookie_lan", 10240, nullptr, 3, nullptr) != pdPASS) {
        ESP_LOGW(kTag, "failed to start auto import task");
    }
}

}  // namespace netease_import
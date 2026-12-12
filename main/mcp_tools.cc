#include "mcp_tools.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <nvs.h>

#include <algorithm>
#include <cstring>
#include <iterator>

#include "application.h"
#include "board.h"
#include "display.h"
#include "lvgl_image.h"
#include "lvgl_theme.h"
#include "mcp_server.h"
#include "music_player.h"
#include "netease_account.h"
#include "netease_cookie_import.h"
#include "settings.h"
#include "web_search_format.h"

#define TAG "MCP"

namespace {

constexpr char kWebSearchToolName[] = "self.web.search";
constexpr char kTavilyApiKeyNvsKey[] = "tavily_api_key";
constexpr char kBochaApiKeyNvsKey[] = "bocha_api_key";
// NVS key 名最长 15 字符，"deepseek_api_key" 超长，用 "deepseek_key"。
constexpr char kDeepSeekApiKeyNvsKey[] = "deepseek_key";

bool IsValidApiKey(std::string_view key, std::size_t max_length) {
    return key.size() <= max_length &&
           std::all_of(key.begin(), key.end(), [](unsigned char c) { return c > ' ' && c < 0x7f; });
}

std::string LoadApiKey(const char* nvs_key, std::size_t max_length) {
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) != ESP_OK) {
        return {};
    }
    std::string key(max_length + 1, '\0');
    std::size_t size = key.size();
    auto error = nvs_get_str(nvs, nvs_key, key.data(), &size);
    nvs_close(nvs);
    if (error != ESP_OK) {
        return {};
    }
    key.resize(std::strlen(key.c_str()));
    return IsValidApiKey(key, max_length) ? key : "";
}

std::string LoadTavilyApiKey() {
    return LoadApiKey(kTavilyApiKeyNvsKey, McpTools::kTavilyApiKeyMaxLength);
}

std::string LoadBochaApiKey() {
    return LoadApiKey(kBochaApiKeyNvsKey, McpTools::kBochaApiKeyMaxLength);
}

std::string LoadDeepSeekApiKey() {
    return LoadApiKey(kDeepSeekApiKeyNvsKey, McpTools::kDeepSeekApiKeyMaxLength);
}

esp_err_t StoreApiKey(const char* nvs_key, const std::string& key, std::size_t max_length) {
    if (!IsValidApiKey(key, max_length)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t nvs;
    auto result = nvs_open("wifi", NVS_READWRITE, &nvs);
    if (result != ESP_OK) {
        return result;
    }
    if (!key.empty()) {
        result = nvs_set_str(nvs, nvs_key, key.c_str());
    } else {
        result = nvs_erase_key(nvs, nvs_key);
        if (result == ESP_ERR_NVS_NOT_FOUND) {
            result = ESP_OK;
        }
    }
    if (result == ESP_OK) {
        result = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return result;
}

ToolResult SearchTavilyQuery(const std::string& query) {
    auto key = LoadTavilyApiKey();
    if (key.empty()) {
        return std::unexpected("Tavily API key has been cleared");
    }

    CJsonUniquePtr request(cJSON_CreateObject());
    if (!request || !cJSON_AddStringToObject(request.get(), "query", query.c_str()) ||
        !cJSON_AddNumberToObject(request.get(), "max_results", 3) ||
        !cJSON_AddBoolToObject(request.get(), "include_answer", true)) {
        return std::unexpected("Could not create Tavily request");
    }
    CJsonStringUniquePtr body(cJSON_PrintUnformatted(request.get()));
    if (!body) {
        return std::unexpected("Could not encode Tavily request");
    }

    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(4) : nullptr;
    if (!http) {
        return std::unexpected("Network unavailable");
    }
    http->SetTimeout(8000);
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Authorization", "Bearer " + key);
    http->SetContent(std::string(body.get()));
    if (auto opened = http->Open("POST", "https://api.tavily.com/search"); !opened) {
        return std::unexpected("Could not connect to Tavily: " + opened.error().ToString());
    }

    auto status = http->GetStatusCode();
    if (!status) {
        return std::unexpected("Could not read Tavily status: " + status.error().ToString());
    }
    if (*status != 200) {
        return std::unexpected("Tavily returned HTTP " + std::to_string(*status));
    }
    auto response = ReadBounded(*http, kMaxWebSearchResponseBytes);
    http->Close();
    if (!response) {
        return std::unexpected(std::move(response.error()));
    }
    auto result = FormatWebSearchResults(*response, query);
    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return std::move(*result);
}

ToolResult SearchBochaQuery(const std::string& query) {
    auto key = LoadBochaApiKey();
    if (key.empty()) {
        return std::unexpected("Bocha API key has been cleared");
    }

    CJsonUniquePtr request(cJSON_CreateObject());
    if (!request || !cJSON_AddStringToObject(request.get(), "query", query.c_str()) ||
        !cJSON_AddNumberToObject(request.get(), "count", 5) ||
        !cJSON_AddBoolToObject(request.get(), "summary", true) ||
        !cJSON_AddStringToObject(request.get(), "freshness", "noLimit")) {
        return std::unexpected("Could not create Bocha request");
    }
    CJsonStringUniquePtr body(cJSON_PrintUnformatted(request.get()));
    if (!body) {
        return std::unexpected("Could not encode Bocha request");
    }

    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(4) : nullptr;
    if (!http) {
        return std::unexpected("Network unavailable");
    }
    http->SetTimeout(8000);
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Authorization", "Bearer " + key);
    http->SetContent(std::string(body.get()));
    if (auto opened = http->Open("POST", "https://api.bochaai.com/v1/web-search"); !opened) {
        return std::unexpected("Could not connect to Bocha: " + opened.error().ToString());
    }

    auto status = http->GetStatusCode();
    if (!status) {
        return std::unexpected("Could not read Bocha status: " + status.error().ToString());
    }
    if (*status != 200) {
        return std::unexpected("Bocha returned HTTP " + std::to_string(*status));
    }
    auto response = ReadBounded(*http, kMaxWebSearchResponseBytes);
    http->Close();
    if (!response) {
        return std::unexpected(std::move(response.error()));
    }
    auto result = FormatBochaWebSearchResults(*response, query);
    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return std::move(*result);
}

ToolResult SearchDeepSeekQuery(const std::string& query) {
    auto key = LoadDeepSeekApiKey();
    if (key.empty()) {
        return std::unexpected("DeepSeek API key has been cleared");
    }

    // DeepSeek 搜索接口限制 query 最长 128 个 Unicode 字符；按字节截断只会更短，安全。
    const std::string clamped = TruncateUtf8(query, 128);
    CJsonUniquePtr request(cJSON_CreateObject());
    if (!request || !cJSON_AddStringToObject(request.get(), "query", clamped.c_str()) ||
        !cJSON_AddNumberToObject(request.get(), "count", 5) ||
        !cJSON_AddBoolToObject(request.get(), "need_content", false)) {
        return std::unexpected("Could not create DeepSeek request");
    }
    CJsonStringUniquePtr body(cJSON_PrintUnformatted(request.get()));
    if (!body) {
        return std::unexpected("Could not encode DeepSeek request");
    }

    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(4) : nullptr;
    if (!http) {
        return std::unexpected("Network unavailable");
    }
    http->SetTimeout(8000);
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Authorization", "Bearer " + key);
    http->SetContent(std::string(body.get()));
    if (auto opened = http->Open("POST", "https://api.deepseek.com/v1/tools/search"); !opened) {
        return std::unexpected("Could not connect to DeepSeek: " + opened.error().ToString());
    }

    auto status = http->GetStatusCode();
    if (!status) {
        return std::unexpected("Could not read DeepSeek status: " + status.error().ToString());
    }
    if (*status != 200) {
        return std::unexpected("DeepSeek returned HTTP " + std::to_string(*status));
    }
    auto response = ReadBounded(*http, kMaxWebSearchResponseBytes);
    http->Close();
    if (!response) {
        return std::unexpected(std::move(response.error()));
    }
    auto result = FormatDeepSeekWebSearchResults(*response, query);
    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return std::move(*result);
}

ToolResult SearchWeb(const PropertyList& properties) {
    auto query = properties["query"].value<std::string>();
    if (query.find_first_not_of(" \t\r\n") == std::string::npos) {
        return std::unexpected("Enter a search query");
    }
    // 优先 DeepSeek Search（用户指定），其次博查（国内可达、中文好），最后 Tavily。
    if (!LoadDeepSeekApiKey().empty()) {
        return SearchDeepSeekQuery(query);
    }
    if (!LoadBochaApiKey().empty()) {
        return SearchBochaQuery(query);
    }
    if (!LoadTavilyApiKey().empty()) {
        return SearchTavilyQuery(query);
    }
    return std::unexpected(
        "Web search is not configured on this device yet. Tell the user in Chinese: "
        "搜索功能还没配置密钥，请在设备的 WiFi 配网设置页填入 DeepSeek、博查(Bocha)或 Tavily 的 API Key，"
        "或在电脑上运行密钥推送脚本让设备自动取走密钥，配置后无需重启即可使用。");
}

void SetWebSearchToolEnabled(McpServer& server, bool enabled) {
    server.RemoveTool(kWebSearchToolName);
    if (!enabled) {
        return;
    }
    server.AddTool(
        kWebSearchToolName,
        "Search the web from this device using the configured search account. "
        "Provide a concise search query. Returns an answer and source URLs with snippets.",
        PropertyList({Property("query", kPropertyTypeString).SetMaxLength(400)}), SearchWeb);
}

}  // namespace

bool McpTools::HasTavilyApiKey() { return !LoadTavilyApiKey().empty(); }

bool McpTools::HasBochaApiKey() { return !LoadBochaApiKey().empty(); }

bool McpTools::HasDeepSeekApiKey() { return !LoadDeepSeekApiKey().empty(); }

bool McpTools::HasWebSearchProvider() {
    return HasDeepSeekApiKey() || HasBochaApiKey() || HasTavilyApiKey();
}

esp_err_t McpTools::SaveTavilyApiKey(const std::string& key) {
    const bool was_configured = HasWebSearchProvider();
    const auto result = StoreApiKey(kTavilyApiKeyNvsKey, key, kTavilyApiKeyMaxLength);
    if (result == ESP_OK && was_configured != HasWebSearchProvider()) {
        SetWebSearchToolEnabled(McpServer::GetInstance(), HasWebSearchProvider());
    }
    return result;
}

esp_err_t McpTools::SaveBochaApiKey(const std::string& key) {
    const bool was_configured = HasWebSearchProvider();
    const auto result = StoreApiKey(kBochaApiKeyNvsKey, key, kBochaApiKeyMaxLength);
    if (result == ESP_OK && was_configured != HasWebSearchProvider()) {
        SetWebSearchToolEnabled(McpServer::GetInstance(), HasWebSearchProvider());
    }
    return result;
}

esp_err_t McpTools::SaveDeepSeekApiKey(const std::string& key) {
    const bool was_configured = HasWebSearchProvider();
    const auto result = StoreApiKey(kDeepSeekApiKeyNvsKey, key, kDeepSeekApiKeyMaxLength);
    if (result == ESP_OK && was_configured != HasWebSearchProvider()) {
        SetWebSearchToolEnabled(McpServer::GetInstance(), HasWebSearchProvider());
    }
    return result;
}

void McpServer::AddCommonTools() {
    // *Important* To speed up the response time, we add the common tools to the beginning of
    // the tools list to utilize the prompt cache.
    // **重要** 为了提升响应速度，我们把常用的工具放在前面，利用 prompt cache 的特性。

    // Backup the original tools list and restore it after adding the common tools.
    decltype(tools_) original_tools;
    {
        std::lock_guard lock(tools_mutex_);
        original_tools.swap(tools_);
    }
    auto& board = Board::GetInstance();

    // Do not add custom tools here.
    // Custom tools must be added in the board's InitializeTools function.

    AddTool("self.get_device_status",
            "Provides the real-time information of the device, including the current status of the "
            "audio speaker, screen, battery, network, and why the device last restarted.\n"
            "Use this tool for: \n"
            "1. Answering questions about current condition (e.g. what is the current volume of "
            "the audio speaker?)\n"
            "2. Answering why the device rebooted or restarted - whether it was powered on, "
            "reset by its button, or crashed. This is about the device, not about the "
            "conversation.\n"
            "3. As the first step to control the device (e.g. turn up / down the volume of the "
            "audio speaker, etc.)",
            PropertyList(), [&board](const PropertyList& properties) -> ReturnValue {
                return board.GetDeviceStatusJson();
            });

    AddTool("self.audio_speaker.set_volume",
            "Set the speaker volume as a percentage. 0 = silent, 50 = medium, 100 = loudest. "
            "Pass the number the user said verbatim (e.g. 用户说 80% -> volume=80, 说一半 -> 50, "
            "说最大 -> 100); never scale it down to a 0-10 range. If the current volume is unknown, "
            "call `self.get_device_status` first.",
            PropertyList({Property("volume", kPropertyTypeInteger, 0, 100)}),
            [&board](const PropertyList& properties) -> ReturnValue {
                auto codec = board.GetAudioCodec();
                codec->SetOutputVolume(properties["volume"].value<int>());
                return true;
            });

    auto backlight = board.GetBacklight();
    if (backlight) {
        AddTool("self.screen.set_brightness",
                "Set the screen brightness as a percentage. 0 = darkest, 50 = medium, "
                "100 = brightest. Pass the number the user said verbatim (用户说 80% -> "
                "brightness=80); never scale it down to a 0-10 range.",
                PropertyList({Property("brightness", kPropertyTypeInteger, 0, 100)}),
                [backlight](const PropertyList& properties) -> ReturnValue {
                    uint8_t brightness =
                        static_cast<uint8_t>(properties["brightness"].value<int>());
                    backlight->SetBrightness(brightness, true);
                    return true;
                });
    }

#ifdef HAVE_LVGL
    auto display = board.GetDisplay();
    if (display && display->GetTheme() != nullptr) {
        AddTool("self.screen.set_theme",
                "Set the theme of the screen. The theme can be `light` or `dark`.",
                PropertyList({Property("theme", kPropertyTypeString)}),
                [display](const PropertyList& properties) -> ReturnValue {
                    auto theme_name = properties["theme"].value<std::string>();
                    auto& theme_manager = LvglThemeManager::GetInstance();
                    auto theme = theme_manager.GetTheme(theme_name);
                    if (theme != nullptr) {
                        display->SetTheme(theme);
                        return true;
                    }
                    return false;
                });
    }

    auto camera = board.GetCamera();
    if (camera) {
        AddTool("self.camera.take_photo",
                "Always remember you have a camera. If the user asks you to see something, use "
                "this tool to take a photo and then explain it.\n"
                "Args:\n"
                "  `question`: The question that you want to ask about the photo.\n"
                "Return:\n"
                "  A JSON object that provides the photo information.",
                PropertyList({Property("question", kPropertyTypeString)}),
                [](const PropertyList& properties, const McpRequestContext& context) -> ToolResult {
                    auto camera = Board::GetInstance().GetCamera();
                    if (camera == nullptr) {
                        return std::unexpected("Camera unavailable");
                    }
                    // Lower the priority to do the camera capture
                    TaskPriorityReset priority_reset(1);

                    if (!camera->Capture()) {
                        return std::unexpected("Failed to capture photo");
                    }
                    auto question = properties["question"].value<std::string>();
                    auto result = context.vision ? camera->Explain(question, context.vision->url,
                                                                   context.vision->token)
                                                 : camera->Explain(question);
                    if (!result) {
                        return std::unexpected(std::move(result.error()));
                    }
                    return std::move(*result);
                });
    }
#endif

    // 常注册：没配密钥时返回可操作的提示，模型能明确告知用户怎么配置，
    // 而不是"没有搜索工具"被当成搜索坏了。
    SetWebSearchToolEnabled(*this, true);

    // 本机音乐播放：自己解析音源、自己解码，不经过对话服务器。
    // 音乐播放：只在 ESP32-P4（Tab5）上编译进固件
#if CONFIG_IDF_TARGET_ESP32P4
    AddTool("self.music.play",
            "Play a song on this device's own speaker. The device looks the song up online and "
            "plays it locally, so the audio never goes through the server. Pass the song title, "
            "optionally with the artist, e.g. `周杰伦 晴天`. Returns the resolved track name. "
            "Execute immediately; never ask the user to confirm. Afterwards reply with at most "
            "one very short sentence (e.g. 好的，马上播放) and do not describe the song.",
            PropertyList({Property("keyword", kPropertyTypeString).SetMaxLength(120)}),
            [](const PropertyList& properties) -> ToolResult {
                auto& player = MusicPlayer::GetInstance();
                // 对话中先静音排队，本轮回复一结束立刻出声（application 在 tts stop 释放）。
                player.DeferPlaybackUntilReply();
                if (!player.Play(properties["keyword"].value<std::string>())) {
                    player.CancelVoiceHold();
                    return std::unexpected(player.GetLastError());
                }
                Application::GetInstance().SyncMusicAudioPolicy();
                return "Now playing: " + player.GetCurrentTitle();
            });

    AddTool("self.music.stop",
            "Stop the music that is currently playing on this device. Execute immediately; "
            "never ask the user to confirm. Afterwards reply with at most one very short sentence.",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                MusicPlayer::GetInstance().Stop();
                return true;
            });

    AddTool("self.music.liked",
            "Play a random song from the user's own NetEase Cloud Music liked-songs playlist "
            "(我喜欢的音乐). Use this when the user asks to play 我喜欢的歌 or something from their "
            "liked list. Requires the NetEase account to be logged in on this device; if login is "
            "missing, call self.netease.login first. Execute immediately; never ask the user to "
            "confirm. Afterwards reply with at most one very short sentence.",
            PropertyList(), [](const PropertyList& properties) -> ToolResult {
                auto& player = MusicPlayer::GetInstance();
                player.DeferPlaybackUntilReply();
                if (!player.PlayLiked()) {
                    player.CancelVoiceHold();
                    return std::unexpected(player.GetLastError());
                }
                Application::GetInstance().SyncMusicAudioPolicy();
                return "Now playing: " + player.GetCurrentTitle();
            });

    AddTool("self.netease.set_cookie",
            "Log the device in to NetEase Cloud Music by pasting a raw browser cookie "
            "(must contain MUSIC_U). Only use this when the user explicitly pastes a cookie; "
            "the normal way to log in is self.netease.login (scan the QR code on the screen).",
            PropertyList({Property("cookie", kPropertyTypeString).SetMaxLength(4096)}),
            [](const PropertyList& properties) -> ToolResult {
                std::string error;
                if (!NeteaseAccount::Get().SetCookie(properties["cookie"].value<std::string>(),
                                                    &error)) {
                    return std::unexpected(error);
                }
                return std::string("网易云已经登录：") + NeteaseAccount::Get().Describe();
            });

    AddTool("self.netease.import",
            "Import the NetEase Cloud Music login from a small helper running on the user's own "
            "computer in the same Wi-Fi. Use this when the user wants to be logged in to NetEase "
            "Cloud Music: scanning the QR code no longer works because the server rejects it, so "
            "the cookie has to be pushed from the computer. It waits up to 12 seconds for the "
            "helper's broadcast and then fetches the cookie from it.",
            PropertyList(), [](const PropertyList&) -> ToolResult {
                std::string error;
                if (!netease_import::ImportCookie(&error)) {
                    return std::unexpected("没有取到电脑推送的登录：" + error);
                }
                return std::string("网易云已登录：") + NeteaseAccount::Get().Describe();
            });

    AddTool("self.music.control",
            "Control the music playing on this device. action is one of: pause, resume, next, "
            "previous, stop, status. Use status when the user asks what is playing right now. "
            "Execute the action immediately; never ask the user to confirm. Afterwards reply with "
            "at most one very short sentence (e.g. 好的 / 已暂停) and do not repeat track details "
            "unless the user asked for status.",
            PropertyList({Property("action", kPropertyTypeString).SetMaxLength(16)}),
            [](const PropertyList& properties) -> ToolResult {
                auto& player = MusicPlayer::GetInstance();
                const auto action = properties["action"].value<std::string>();

                if (action == "pause" || action == "resume") {
                    const bool want_paused = action == "pause";
                    if (want_paused) {
                        if (player.IsVoiceHeld()) {
                            // 对话占用已把音乐静音；用户要的是暂停 → 对话结束后不要自动恢复。
                            player.CancelVoiceHold();
                            return std::string("已暂停");
                        }
                        auto snapshot = player.GetSnapshot();
                        if (snapshot.active && !snapshot.paused) {
                            player.TogglePause();
                        }
                        return std::string("已暂停");
                    }
                    // resume：先释放对话占用（占用按过暂停的话立即恢复播放）。
                    if (player.IsVoiceHeld()) {
                        player.ReleaseVoiceHold();
                    }
                    auto snapshot = player.GetSnapshot();
                    if (snapshot.active && snapshot.paused) {
                        player.TogglePause();
                    }
                    snapshot = player.GetSnapshot();
                    if (!snapshot.active || snapshot.paused) {
                        return std::string("当前没有在播放");
                    }
                    Application::GetInstance().SyncMusicAudioPolicy();
                    return std::string("正在播放：") + snapshot.title;
                }
                if (action == "next") {
                    player.DeferPlaybackUntilReply();
                    if (!player.Next()) {
                        player.CancelVoiceHold();
                        return std::unexpected(std::string("后面没有歌了"));
                    }
                    Application::GetInstance().SyncMusicAudioPolicy();
                    return std::string("切到下一首：") + player.GetCurrentTitle();
                }
                if (action == "previous") {
                    player.DeferPlaybackUntilReply();
                    if (!player.Previous()) {
                        player.CancelVoiceHold();
                        return std::unexpected(std::string("前面没有歌了"));
                    }
                    Application::GetInstance().SyncMusicAudioPolicy();
                    return std::string("切到上一首：") + player.GetCurrentTitle();
                }
                if (action == "stop") {
                    player.Stop();
                    player.CancelVoiceHold();
                    return std::string("已停止播放");
                }
                if (action == "status") {
                    const auto snapshot = player.GetSnapshot();
                    if (!snapshot.active) {
                        return std::string("现在没有在放歌");
                    }
                    const auto format_ms = [](uint32_t ms) {
                        return std::to_string(ms / 60000) + ":" + (ms % 60000 < 10000 ? "0" : "") +
                               std::to_string((ms % 60000) / 1000);
                    };
                    return std::string(snapshot.paused ? "暂停中：" : "正在播放：") + snapshot.title +
                           " - " + snapshot.artist + "（" + format_ms(snapshot.position_ms) + " / " +
                           format_ms(snapshot.duration_ms) + "）";
                }
                return std::unexpected(std::string("不认识的 action：") + action +
                                       "，可用 pause/resume/next/previous/stop/status");
            });

    // 网易云账号：扫码登录后播放默认走官方 320k 直链，cookie 存 NVS，只有过期才需要重扫。
    AddTool("self.netease.login",
            "Log in to NetEase Cloud Music on this device by showing a login QR code on the "
            "screen. Ask the user to scan it with the NetEase app on their phone. Only needed when "
            "the account is not logged in or the saved login has expired.",
            PropertyList(), [](const PropertyList& properties) -> ToolResult {
                auto& account = NeteaseAccount::Get();
                if (account.state() == NeteaseAccount::State::kLoggedIn) {
                    return "网易云已经登录过了（" + account.Describe() + "），不需要重新扫码";
                }
                if (!account.StartQrLogin()) {
                    return std::unexpected(account.last_error());
                }
                return "登录二维码已经显示在屏幕上，请用手机网易云 App 扫码（3 分钟内有效），"
                       "扫完会自动提示登录成功";
            });

    AddTool("self.netease.logout", "Log out of the NetEase Cloud Music account on this device.",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                NeteaseAccount::Get().Logout();
                return "已退出网易云登录";
            });
#endif

    // Restore the original tools list to the end of the tools list
    std::lock_guard lock(tools_mutex_);
    tools_.insert(tools_.end(), std::make_move_iterator(original_tools.begin()),
                  std::make_move_iterator(original_tools.end()));
}

void McpServer::AddUserOnlyTools() {
    // System tools
    AddUserOnlyTool("self.get_system_info", "Get the system information", PropertyList(),
                    [this](const PropertyList& properties) -> ReturnValue {
                        auto& board = Board::GetInstance();
                        return board.GetSystemInfoJson();
                    });

    AddUserOnlyTool("self.reboot", "Reboot the system", PropertyList(),
                    [this](const PropertyList& properties) -> ReturnValue {
                        auto& app = Application::GetInstance();
                        app.Schedule([&app]() {
                            ESP_LOGW(TAG, "User requested reboot");
                            vTaskDelay(pdMS_TO_TICKS(1000));

                            app.Reboot();
                        });
                        return true;
                    });

    // Firmware upgrade
    AddUserOnlyTool(
        "self.upgrade_firmware",
        "Upgrade firmware from a specific URL. This will download and install the firmware, then "
        "reboot the device.",
        PropertyList({Property("url", kPropertyTypeString,
                               "The URL of the firmware binary file to download and install")}),
        [this](const PropertyList& properties) -> ReturnValue {
            auto url = properties["url"].value<std::string>();
            ESP_LOGI(TAG, "User requested firmware upgrade from URL: %s", url.c_str());

            auto& app = Application::GetInstance();
            app.Schedule([url, &app]() {
                bool success = app.UpgradeFirmware(url);
                if (!success) {
                    ESP_LOGE(TAG, "Firmware upgrade failed");
                }
            });

            return true;
        });

    // Display control
#ifdef HAVE_LVGL
    auto display = Board::GetInstance().GetDisplay();
    if (display != nullptr && display->SupportsGuiOperations()) {
        AddUserOnlyTool("self.screen.get_info",
                        "Information about the screen, including width, height, etc.",
                        PropertyList(), [display](const PropertyList& properties) -> ReturnValue {
                            cJSON* json = cJSON_CreateObject();
                            cJSON_AddNumberToObject(json, "width", display->width());
                            cJSON_AddNumberToObject(json, "height", display->height());
                            cJSON_AddBoolToObject(json, "monochrome", display->IsMonochrome());
                            return json;
                        });

#if CONFIG_LV_USE_SNAPSHOT
        AddUserOnlyTool(
            "self.screen.snapshot", "Snapshot the screen and upload it to a specific URL",
            PropertyList({Property("url", kPropertyTypeString),
                          Property("quality", kPropertyTypeInteger, 80, 1, 100)}),
            [display](const PropertyList& properties) -> ToolResult {
                auto url = properties["url"].value<std::string>();
                auto quality = properties["quality"].value<int>();

                std::string jpeg_data;
                if (!display->SnapshotToJpeg(jpeg_data, quality)) {
                    return std::unexpected("Failed to snapshot screen");
                }

                ESP_LOGI(TAG, "Upload snapshot %u bytes to %s", jpeg_data.size(), url.c_str());

                // 构造multipart/form-data请求体
                std::string boundary = "----ESP32_SCREEN_SNAPSHOT_BOUNDARY";

                auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);
                http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
                if (auto opened = http->Open("POST", url); !opened) {
                    return std::unexpected("Failed to open URL: " + url + " (" +
                                           opened.error().ToString() + ")");
                }
                auto write_or_fail = [&http](const char* data,
                                             size_t size) -> std::optional<std::string> {
                    if (auto written = http->Write(data, size); !written) {
                        return written.error().ToString();
                    }
                    return std::nullopt;
                };
                {
                    // 文件字段头部
                    std::string file_header;
                    file_header += "--" + boundary + "\r\n";
                    file_header +=
                        "Content-Disposition: form-data; name=\"file\"; "
                        "filename=\"screenshot.jpg\"\r\n";
                    file_header += "Content-Type: image/jpeg\r\n";
                    file_header += "\r\n";
                    if (auto error = write_or_fail(file_header.c_str(), file_header.size());
                        error) {
                        http->Close();
                        return std::unexpected("Failed to upload screenshot: " + *error);
                    }
                }

                // JPEG数据
                if (auto error = write_or_fail((const char*)jpeg_data.data(), jpeg_data.size());
                    error) {
                    http->Close();
                    return std::unexpected("Failed to upload screenshot: " + *error);
                }

                {
                    // multipart尾部
                    std::string multipart_footer;
                    multipart_footer += "\r\n--" + boundary + "--\r\n";
                    if (auto error =
                            write_or_fail(multipart_footer.c_str(), multipart_footer.size());
                        error) {
                        http->Close();
                        return std::unexpected("Failed to upload screenshot: " + *error);
                    }
                }
                if (auto error = write_or_fail("", 0); error) {
                    http->Close();
                    return std::unexpected("Failed to upload screenshot: " + *error);
                }

                auto upload_status = http->GetStatusCode();
                if (!upload_status) {
                    return std::unexpected(upload_status.error().ToString());
                }
                if (*upload_status != 200) {
                    return std::unexpected("Unexpected status code: " +
                                           std::to_string(*upload_status));
                }
                std::string result = http->ReadAll();
                http->Close();
                ESP_LOGI(TAG, "Snapshot screen result: %s", result.c_str());
                return true;
            });

        AddUserOnlyTool(
            "self.screen.preview_image", "Preview an image on the screen",
            PropertyList({Property("url", kPropertyTypeString)}),
            [display](const PropertyList& properties) -> ToolResult {
                auto url = properties["url"].value<std::string>();
                auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);

                if (auto opened = http->Open("GET", url); !opened) {
                    return std::unexpected("Failed to open URL: " + url + " (" +
                                           opened.error().ToString() + ")");
                }
                auto status_code = http->GetStatusCode();
                if (!status_code) {
                    return std::unexpected(status_code.error().ToString());
                }
                if (*status_code != 200) {
                    return std::unexpected("Unexpected status code: " +
                                           std::to_string(*status_code));
                }

                size_t content_length = http->GetBodyLength();
                using BufferPtr = std::unique_ptr<char, decltype(&heap_caps_free)>;
                BufferPtr data(
                    static_cast<char*>(heap_caps_malloc(content_length, MALLOC_CAP_8BIT)),
                    heap_caps_free);
                if (data == nullptr) {
                    return std::unexpected("Failed to allocate memory for image: " + url);
                }
                size_t total_read = 0;
                while (total_read < content_length) {
                    auto ret = http->Read(data.get() + total_read, content_length - total_read);
                    if (!ret) {
                        return std::unexpected("Failed to download image: " + url);
                    }
                    if (*ret == 0) {
                        break;
                    }
                    total_read += *ret;
                }
                http->Close();

                auto image = std::make_unique<LvglAllocatedImage>(data.release(), total_read);
                if (!image->IsValid()) {
                    return std::unexpected("Downloaded image is invalid: " + url);
                }
                display->SetPreviewImage(std::move(image));
                return true;
            });
#endif  // CONFIG_LV_USE_SNAPSHOT
    }
#endif  // HAVE_LVGL

    // Assets download url (always registered — Settings storage works regardless of partition
    // layout)
    AddUserOnlyTool("self.assets.set_download_url", "Set the download url for the assets",
                    PropertyList({Property("url", kPropertyTypeString)}),
                    [](const PropertyList& properties) -> ReturnValue {
                        auto url = properties["url"].value<std::string>();
                        Settings settings("assets", true);
                        settings.SetString("download_url", url);
                        return true;
                    });
}

#include "music_player.h"

#include <esp_heap_caps.h>
#include <esp_log.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <cJSON.h>
#include <mp3dec.h>

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "display.h"
#include "netease_account.h"
#include "esp_ae_rate_cvt.h"

#define TAG "MusicPlayer"

namespace {

constexpr int kMp3BufferSize = 32 * 1024;  // MP3 码流缓冲（PSRAM）
constexpr int kTopUpTarget = 16 * 1024;    // 缓冲低于该值就补数据
constexpr int kTaskStackSize = 8192;
constexpr int kTaskPriority = 4;
constexpr int kMaxBytesWithoutFrame = 128 * 1024;  // 这么久还解不出帧就认为不是 MP3

constexpr char kUserAgent[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";

constexpr const char* kRejectedWords[] = {
    "伴奏", "纯音乐", "铃声", "铃声版", "翻唱", "KTV", "ktv", "dj版", "DJ版",
    "慢摇", "remix", "Remix", "instrumental", "Instrumental", "伴唱", "和声版",
};

std::string Trim(std::string s) {
    const char* ws = " \t\r\n";
    auto begin = s.find_first_not_of(ws);
    if (begin == std::string::npos) {
        return {};
    }
    auto end = s.find_last_not_of(ws);
    return s.substr(begin, end - begin + 1);
}

std::string ReplaceAll(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) {
        return s;
    }
    std::size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

std::string UrlEncode(const std::string& input) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(input.size() * 3);
    for (unsigned char c : input) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0f]);
        }
    }
    return out;
}

bool ContainsRejectedWord(const std::string& text) {
    for (const char* word : kRejectedWords) {
        if (text.find(word) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// 从酷我返回的“伪 JSON”（单引号、值里可能有 &nbsp;）里取一个字段。
bool ExtractPseudoField(const std::string& object, const char* key, std::string* out) {
    const std::string key_sq = std::string("'") + key + "'";
    const std::string key_dq = std::string("\"") + key + "\"";
    std::size_t pos = object.find(key_sq);
    if (pos == std::string::npos) {
        pos = object.find(key_dq);
        if (pos == std::string::npos) {
            return false;
        }
        pos += key_dq.size();
    } else {
        pos += key_sq.size();
    }
    while (pos < object.size() && (object[pos] == ' ' || object[pos] == '\t')) {
        ++pos;
    }
    if (pos >= object.size() || object[pos] != ':') {
        return false;
    }
    ++pos;
    while (pos < object.size() && (object[pos] == ' ' || object[pos] == '\t')) {
        ++pos;
    }
    if (pos >= object.size()) {
        return false;
    }
    const char quote = object[pos];
    if (quote != '\'' && quote != '"') {
        // 数字/布尔值
        std::size_t end = object.find_first_of(",}]\n", pos);
        *out = Trim(object.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
        return !out->empty();
    }
    ++pos;
    const std::size_t end = object.find(quote, pos);
    if (end == std::string::npos) {
        return false;
    }
    *out = object.substr(pos, end - pos);
    return true;
}

template <typename HttpT>
std::string HttpGetText(HttpT& http, const std::string& url, int timeout_ms, int* status_out) {
    if (status_out != nullptr) {
        *status_out = -1;
    }
    http.SetTimeout(timeout_ms);
    http.SetHeader("User-Agent", kUserAgent);
    if (auto opened = http.Open("GET", url); !opened) {
        ESP_LOGW(TAG, "open failed: %s", opened.error().ToString().c_str());
        return {};
    }
    auto status = http.GetStatusCode();
    if (status) {
        if (status_out != nullptr) {
            *status_out = *status;
        }
        if (*status != 200) {
            ESP_LOGW(TAG, "http %d for %s", *status, url.c_str());
            http.Close();
            return {};
        }
    }
    std::string body = http.ReadAll();
    http.Close();
    return body;
}

}  // namespace

MusicPlayer& MusicPlayer::GetInstance() {
    static MusicPlayer instance;
    return instance;
}

MusicPlayer::~MusicPlayer() { Stop(); }

void MusicPlayer::SetError(const std::string& error) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    error_ = error;
}

std::string MusicPlayer::GetCurrentTitle() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return title_;
}

std::string MusicPlayer::GetLastError() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return error_;
}

// ---------------------------------------------------------------- 音源解析

bool MusicPlayer::ResolveKuwo(const std::string& keyword, Track* track) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        SetError("没有网络");
        return false;
    }

    const std::string search_url =
        "http://search.kuwo.cn/r.s?all=" + UrlEncode(keyword) +
        "&ft=music&itemset=web_2013&client=kt&pn=0&rn=10&rformat=json&encoding=utf8";
    auto http = network->CreateHttp(3);
    if (!http) {
        SetError("创建 HTTP 失败");
        return false;
    }
    int status = 0;
    const std::string body = HttpGetText(*http, search_url, 8000, &status);
    if (body.empty()) {
        ESP_LOGW(TAG, "kuwo search empty (status %d)", status);
        return false;
    }

    std::size_t pos = body.find("'abslist'");
    if (pos == std::string::npos) {
        pos = body.find("\"abslist\"");
    }
    if (pos == std::string::npos) {
        ESP_LOGW(TAG, "kuwo: no abslist in response");
        return false;
    }

    std::string chosen_name;
    std::string chosen_artist;
    std::string chosen_rid;
    std::size_t cursor = pos;
    while (true) {
        const std::size_t begin = body.find('{', cursor);
        if (begin == std::string::npos) {
            break;
        }
        const std::size_t end = body.find('}', begin);
        if (end == std::string::npos) {
            break;
        }
        const std::string object = body.substr(begin, end - begin + 1);
        cursor = end + 1;

        std::string name;
        std::string artist;
        std::string rid;
        if (!ExtractPseudoField(object, "NAME", &name) ||
            !ExtractPseudoField(object, "MUSICRID", &rid)) {
            continue;
        }
        ExtractPseudoField(object, "ARTIST", &artist);
        name = Trim(ReplaceAll(ReplaceAll(name, "&nbsp;", " "), "\\/", "/"));
        artist = Trim(ReplaceAll(artist, "&nbsp;", " "));
        if (name.empty() || rid.empty()) {
            continue;
        }
        if (ContainsRejectedWord(name)) {
            continue;
        }
        chosen_name = name;
        chosen_artist = artist;
        chosen_rid = rid;
        break;
    }
    if (chosen_rid.empty()) {
        ESP_LOGW(TAG, "kuwo: no usable track for '%s'", keyword.c_str());
        return false;
    }

    const std::string url = "http://antiserver.kuwo.cn/anti.s?type=convert_url&format=mp3"
                            "&response=url&rid=" +
                            UrlEncode(chosen_rid);
    auto http2 = network->CreateHttp(3);
    if (!http2) {
        return false;
    }
    int status2 = 0;
    const std::string mp3_url = Trim(HttpGetText(*http2, url, 8000, &status2));
    if (mp3_url.rfind("http", 0) != 0) {
        ESP_LOGW(TAG, "kuwo: antiserver returned '%s' (status %d)", mp3_url.c_str(), status2);
        return false;
    }

    track->title = chosen_name;
    track->artist = chosen_artist;
    track->url = mp3_url;
    ESP_LOGI(TAG, "kuwo: %s - %s -> %s", chosen_artist.c_str(), chosen_name.c_str(),
             mp3_url.c_str());
    return true;
}

bool MusicPlayer::ResolveNetease(const std::string& keyword, Track* track) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        SetError("没有网络");
        return false;
    }
    const std::string search_url =
        "https://music.163.com/api/search/get/web?s=" + UrlEncode(keyword) +
        "&type=1&offset=0&limit=5";
    auto http = network->CreateHttp(3);
    if (!http) {
        return false;
    }
    int status = 0;
    const std::string body = HttpGetText(*http, search_url, 8000, &status);
    if (body.empty()) {
        return false;
    }

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body.c_str()), cJSON_Delete);
    if (!root) {
        return false;
    }
    cJSON* songs = cJSON_GetObjectItem(root.get(), "result");
    songs = songs != nullptr ? cJSON_GetObjectItem(songs, "songs") : nullptr;
    if (!cJSON_IsArray(songs)) {
        return false;
    }
    for (cJSON* song = songs->child; song != nullptr; song = song->next) {
        cJSON* id = cJSON_GetObjectItem(song, "id");
        cJSON* name = cJSON_GetObjectItem(song, "name");
        if (!cJSON_IsNumber(id) || !cJSON_IsString(name) || name->valuestring == nullptr) {
            continue;
        }
        if (ContainsRejectedWord(name->valuestring)) {
            continue;
        }
        std::string artist;
        cJSON* artists = cJSON_GetObjectItem(song, "artists");
        if (cJSON_IsArray(artists) && artists->child != nullptr) {
            cJSON* first = cJSON_GetObjectItem(artists->child, "name");
            if (cJSON_IsString(first) && first->valuestring != nullptr) {
                artist = first->valuestring;
            }
        }
        track->title = name->valuestring;
        track->artist = artist;
        const std::string song_id = std::to_string(static_cast<long long>(id->valuedouble));
        // 登录了网易云就取官方 320k 直链；没登录（或取不到）才退回匿名的 outer/url
        std::string play_url;
        if (NeteaseAccount::Get().ResolvePlayUrl(song_id, &play_url) && !play_url.empty()) {
            track->url = play_url;
        } else {
            track->url = "https://music.163.com/song/media/outer/url?id=" + song_id + ".mp3";
        }
        ESP_LOGI(TAG, "netease: %s - %s -> %s", artist.c_str(), track->title.c_str(),
                 track->url.c_str());
        return true;
    }
    return false;
}

bool MusicPlayer::Resolve(const std::string& keyword, Track* track) {
    // 登录了网易云就优先走网易云（会员 320k、曲库全）；否则酷我更稳，先用酷我。
    const bool prefer_netease = NeteaseAccount::Get().HasCookie();
    if (prefer_netease) {
        if (ResolveNetease(keyword, track)) {
            return true;
        }
        ESP_LOGW(TAG, "netease failed, trying kuwo");
        if (ResolveKuwo(keyword, track)) {
            return true;
        }
    } else {
        if (ResolveKuwo(keyword, track)) {
            return true;
        }
        ESP_LOGW(TAG, "kuwo failed, trying netease");
        if (ResolveNetease(keyword, track)) {
            return true;
        }
    }
    SetError("没有找到可播放的歌曲：" + keyword);
    return false;
}

// ---------------------------------------------------------------- 播放控制

bool MusicPlayer::Play(const std::string& keyword) {
    if (Trim(keyword).empty()) {
        SetError("请提供歌名");
        return false;
    }
    Stop();

    Track track;
    if (!Resolve(keyword, &track)) {
        return false;
    }

    return StartTrack(track);
}

void MusicPlayer::Stop() {
    generation_.fetch_add(1);  // 让正在跑的任务看到代数变化后退出
    for (int i = 0; i < 150 && task_ != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (task_ != nullptr) {
        ESP_LOGW(TAG, "music task still running after stop request");
    }
    playing_.store(false);
}

void MusicPlayer::TaskEntry(void* arg) { static_cast<MusicPlayer*>(arg)->Run(); }

void MusicPlayer::Run() {
    // 不能用 lock_guard：任务结尾 vTaskDelete 不会调用析构函数，锁就永远解不开了。
    stream_mutex_.lock();
    const uint32_t my_gen = task_gen_;

    auto& board = Board::GetInstance();
    auto network = board.GetNetwork();
    auto codec = board.GetAudioCodec();
    uint8_t* mp3_buffer = nullptr;
    int16_t* pcm_buffer = nullptr;
    HMP3Decoder decoder = nullptr;
    void* resampler = nullptr;
    int resampler_src_rate = 0;

    do {
        if (network == nullptr || codec == nullptr) {
            SetError("音频设备或网络不可用");
            break;
        }
        const int target_rate = codec->output_sample_rate();
        if (target_rate <= 0) {
            SetError("音频输出采样率未知");
            break;
        }

        auto http = network->CreateHttp(4);
        if (!http) {
            SetError("创建 HTTP 失败");
            break;
        }
        http->SetTimeout(10000);
        http->SetHeader("User-Agent", kUserAgent);
        if (auto opened = http->Open("GET", url_); !opened) {
            SetError("连接音乐源失败: " + opened.error().ToString());
            break;
        }
        auto status = http->GetStatusCode();
        if (!status || *status != 200) {
            SetError("音乐源返回 HTTP " + std::to_string(status ? *status : -1));
            break;
        }

        mp3_buffer = static_cast<uint8_t*>(heap_caps_malloc(kMp3BufferSize, MALLOC_CAP_SPIRAM));
        pcm_buffer = static_cast<int16_t*>(
            heap_caps_malloc(MAX_NCHAN * MAX_NSAMP * sizeof(int16_t), MALLOC_CAP_INTERNAL));
        decoder = MP3InitDecoder();
        if (mp3_buffer == nullptr || pcm_buffer == nullptr || decoder == nullptr) {
            SetError("内存不足");
            break;
        }

        if (auto display = board.GetDisplay(); display != nullptr) {
            display->ShowNotification(GetCurrentTitle());
        }

        int bytes_left = 0;
        uint8_t* read_ptr = mp3_buffer;
        bool eof = false;
        int bytes_since_frame = 0;
        std::vector<int16_t> mono;
        std::vector<int16_t> resampled;

        while (generation_.load() == my_gen) {
            if (Application::GetInstance().GetDeviceState() == kDeviceStateListening) {
                ESP_LOGI(TAG, "device is listening, stop music");
                break;
            }

            // 补数据
            if (!eof && bytes_left < kTopUpTarget) {
                if (read_ptr != mp3_buffer && bytes_left > 0) {
                    std::memmove(mp3_buffer, read_ptr, bytes_left);
                }
                read_ptr = mp3_buffer;
                while (bytes_left < kTopUpTarget) {
                    if (generation_.load() != my_gen) {
                        break;
                    }
                    auto read = http->Read(reinterpret_cast<char*>(mp3_buffer + bytes_left),
                                           kTopUpTarget - bytes_left);
                    if (!read || *read == 0) {
                        eof = true;
                        break;
                    }
                    bytes_left += static_cast<int>(*read);
                }
            }
            if (bytes_left <= 0) {
                break;  // 播完了
            }

            const int offset = MP3FindSyncWord(read_ptr, bytes_left);
            if (offset < 0) {
                // 这段数据里没有帧头，整段丢掉，等下一次补数据重新找。
                bytes_since_frame += bytes_left;
                read_ptr = mp3_buffer;
                bytes_left = 0;
                if (bytes_since_frame > kMaxBytesWithoutFrame) {
                    SetError("音源返回的不是 MP3 数据");
                    break;
                }
                continue;
            }
            if (offset > 0) {
                read_ptr += offset;
                bytes_left -= offset;
                bytes_since_frame += offset;
            }

            uint8_t* decode_ptr = read_ptr;
            int decode_left = bytes_left;
            const int result = MP3Decode(decoder, &decode_ptr, &decode_left, pcm_buffer, 0);
            const int consumed = bytes_left - decode_left;
            read_ptr = decode_ptr;
            bytes_left = decode_left;
            bytes_since_frame += consumed;

            if (result != 0) {
                if (result == ERR_MP3_INDATA_UNDERFLOW) {
                    if (eof) {
                        break;
                    }
                    continue;
                }
                ESP_LOGW(TAG, "decode error %d, resync", result);
                if (bytes_left > 0) {
                    read_ptr++;
                    bytes_left--;
                    bytes_since_frame++;
                } else if (eof) {
                    break;
                }
                if (bytes_since_frame > kMaxBytesWithoutFrame) {
                    SetError("音频解码持续失败");
                    break;
                }
                continue;
            }

            MP3FrameInfo info;
            MP3GetLastFrameInfo(decoder, &info);
            const int channels = info.nChans > 0 ? info.nChans : 1;
            const int frames = info.outputSamps / channels;
            if (frames <= 0 || info.samprate <= 0) {
                continue;
            }

            // 立体声下混为单声道
            int16_t* mono_data = pcm_buffer;
            if (channels == 2) {
                mono.resize(frames);
                for (int i = 0; i < frames; ++i) {
                    mono[i] = static_cast<int16_t>(
                        (static_cast<int32_t>(pcm_buffer[2 * i]) + pcm_buffer[2 * i + 1]) / 2);
                }
                mono_data = mono.data();
            }

            // 重采样到 codec 输出采样率
            std::vector<int16_t> output;
            if (info.samprate == target_rate) {
                output.assign(mono_data, mono_data + frames);
            } else {
                if (resampler != nullptr && resampler_src_rate != info.samprate) {
                    esp_ae_rate_cvt_close(resampler);
                    resampler = nullptr;
                }
                if (resampler == nullptr) {
                    esp_ae_rate_cvt_cfg_t cfg = {};
                    cfg.src_rate = static_cast<uint32_t>(info.samprate);
                    cfg.dest_rate = static_cast<uint32_t>(target_rate);
                    cfg.channel = 1;
                    cfg.bits_per_sample = ESP_AUDIO_BIT16;
                    cfg.complexity = 2;
                    cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
                    esp_ae_rate_cvt_open(&cfg, &resampler);
                    if (resampler == nullptr) {
                        // 重采样器建不起来时先按原采样率出声（会变调，但不会静音）。
                        output.assign(mono_data, mono_data + frames);
                    } else {
                        resampler_src_rate = info.samprate;
                    }
                }
                if (resampler != nullptr) {
                    uint32_t capacity = 0;
                    esp_ae_rate_cvt_get_max_out_sample_num(resampler,
                                                           static_cast<uint32_t>(frames),
                                                           &capacity);
                    if (capacity == 0) {
                        capacity = static_cast<uint32_t>(frames);
                    }
                    resampled.resize(capacity);
                    uint32_t actual = capacity;
                    esp_ae_rate_cvt_process(resampler, (esp_ae_sample_t)mono_data,
                                            static_cast<uint32_t>(frames),
                                            (esp_ae_sample_t)resampled.data(), &actual);
                    resampled.resize(actual);
                    output = std::move(resampled);
                }
            }

            if (!output.empty()) {
                codec->OutputData(output);
            }
        }
        http->Close();
    } while (false);

    if (resampler != nullptr) {
        esp_ae_rate_cvt_close(resampler);
    }
    if (decoder != nullptr) {
        MP3FreeDecoder(decoder);
    }
    if (mp3_buffer != nullptr) {
        heap_caps_free(mp3_buffer);
    }
    if (pcm_buffer != nullptr) {
        heap_caps_free(pcm_buffer);
    }
    playing_.store(false);
    task_ = nullptr;
    stream_mutex_.unlock();
    vTaskDelete(nullptr);
}

bool MusicPlayer::PlayLiked() {
    auto& account = NeteaseAccount::Get();
    if (!account.HasCookie()) {
        SetError("还没有登录网易云，先说\"登录网易云\"扫码，之后就能放我喜欢的歌了");
        return false;
    }
    Stop();

    Track track;
    if (!ResolveLiked(&track)) {
        return false;
    }
    return StartTrack(track);
}

bool MusicPlayer::ResolveLiked(Track* track) {
    auto& account = NeteaseAccount::Get();
    NeteaseAccount::LikedSong pick;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (!account.PickLikedSong(&pick)) {
            const std::string err = account.last_error();
            SetError(err.empty() ? "读取「我喜欢的音乐」失败" : err);
            return false;
        }
        std::string url;
        if (account.ResolvePlayUrl(pick.id, &url) && !url.empty()) {
            track->title = pick.title;
            track->artist = pick.artist;
            track->url = url;
            ESP_LOGI(TAG, "liked: %s - %s -> %s", pick.artist.c_str(), pick.title.c_str(),
                     url.c_str());
            return true;
        }
        ESP_LOGW(TAG, "liked: no url for %s (%s), retry", pick.id.c_str(), pick.title.c_str());
    }

    // 直链都拿不到（多半是 VIP 专属），退回按歌名搜别的音源
    if (!pick.title.empty() && Resolve(pick.title + " " + pick.artist, track)) {
        return true;
    }
    SetError("「我喜欢的音乐」里的歌暂时取不到能放的音源");
    return false;
}

bool MusicPlayer::StartTrack(const Track& track) {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        title_ = track.artist.empty() ? track.title : (track.title + " - " + track.artist);
        error_.clear();
    }
    url_ = track.url;
    task_gen_ = generation_.fetch_add(1) + 1;
    playing_.store(true);

    if (xTaskCreate(&MusicPlayer::TaskEntry, "music_player", kTaskStackSize, this, kTaskPriority,
                    &task_) != pdPASS) {
        task_ = nullptr;
        playing_.store(false);
        SetError("创建播放任务失败");
        return false;
    }
    return true;
}

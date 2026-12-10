#include "music_player.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <cJSON.h>
#include <mp3dec.h>

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "display.h"
#include "esp_ae_rate_cvt.h"
#include "jpeg_to_image.h"
#include "lvgl_image.h"
#include "netease_account.h"

#define TAG "MusicPlayer"

namespace {

constexpr int kMp3BufferSize = 192 * 1024;  // MP3 码流缓冲（PSRAM）
constexpr int kTopUpTarget = 128 * 1024;    // 缓冲低于该值就补数据
constexpr int kTaskStackSize = 12288;
constexpr int kTaskPriority = 4;
constexpr int kMaxBytesWithoutFrame = 128 * 1024;  // 这么久还解不出帧就认为不是 MP3

// 堆完整性哨兵：谁写坏了 tlsf 元数据，这里当场记下作案地点
void CheckHeap(const char* where) {
    if (!heap_caps_check_integrity_all(true)) {
        ESP_LOGE(TAG, "!! heap integrity broken at %s", where);
    }
}
constexpr int kCoverPixels = 480;                  // 封面解码上限（正方形）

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

// 网易云封面统一走 https，并要一张 480x480 的缩略图（原图太大，解码费内存）。
std::string NormalizeCoverUrl(const std::string& url) {
    if (url.empty()) {
        return {};
    }
    std::string out = url;
    if (out.rfind("http://", 0) == 0) {
        out = "https://" + out.substr(7);
    }
    if (out.find("?param=") == std::string::npos) {
        out += "?param=480y480";
    }
    return out;
}

bool ParseLrcTag(const char* p, size_t len, int* ms, size_t* used) {
    if (len < 5 || p[0] != '[') {
        return false;
    }
    size_t i = 1;
    int mm = 0;
    int digits = 0;
    while (i < len && p[i] >= '0' && p[i] <= '9' && digits < 4) {
        mm = mm * 10 + (p[i] - '0');
        ++i;
        ++digits;
    }
    if (digits == 0 || i >= len || p[i] != ':') {
        return false;
    }
    ++i;
    digits = 0;
    int ss = 0;
    while (i < len && p[i] >= '0' && p[i] <= '9' && digits < 2) {
        ss = ss * 10 + (p[i] - '0');
        ++i;
        ++digits;
    }
    if (digits == 0) {
        return false;
    }
    int frac = 0;
    if (i < len && (p[i] == '.' || p[i] == ':')) {
        ++i;
        digits = 0;
        while (i < len && p[i] >= '0' && p[i] <= '9' && digits < 3) {
            frac = frac * 10 + (p[i] - '0');
            ++i;
            ++digits;
        }
        if (digits == 0) {
            return false;
        }
        while (digits < 3) {
            frac *= 10;
            ++digits;
        }
    }
    if (i >= len || p[i] != ']') {
        return false;
    }
    ++i;
    *ms = mm * 60000 + ss * 1000 + frac;
    *used = i;
    return true;
}

std::vector<MusicPlayer::LyricLine> ParseLrc(const std::string& lrc) {
    std::vector<MusicPlayer::LyricLine> lines;
    size_t pos = 0;
    while (pos < lrc.size()) {
        size_t end = lrc.find('\n', pos);
        std::string line = lrc.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = (end == std::string::npos) ? lrc.size() : end + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        std::vector<int> times;
        size_t p = 0;
        while (p < line.size()) {
            int ms = 0;
            size_t used = 0;
            if (!ParseLrcTag(line.c_str() + p, line.size() - p, &ms, &used)) {
                break;
            }
            times.push_back(ms);
            p += used;
        }
        if (times.empty()) {
            continue;
        }
        const std::string text = Trim(line.substr(p));
        if (text.empty() || text[0] == '[') {
            continue;  // [ti:] [ar:] 之类的元信息
        }
        for (int t : times) {
            lines.push_back(MusicPlayer::LyricLine{t, text});
        }
    }
    std::stable_sort(lines.begin(), lines.end(),
                     [](const MusicPlayer::LyricLine& a, const MusicPlayer::LyricLine& b) {
                         return a.time_ms < b.time_ms;
                     });
    return lines;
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

void MusicPlayer::ClearArtwork() {
    std::lock_guard<std::mutex> lock(art_mutex_);
    cover_.reset();
}

std::string MusicPlayer::GetCurrentTitle() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return title_;
}

std::string MusicPlayer::GetLastError() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return error_;
}

bool MusicPlayer::IsActive() { return active_.load(); }

MusicPlayer::Snapshot MusicPlayer::GetSnapshot() {
    Snapshot snap;
    snap.active = active_.load();
    snap.paused = paused_.load();
    snap.position_ms = position_ms_.load();
    snap.duration_ms = duration_ms_.load();
    snap.lyric_version = lyric_version_.load();
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        snap.title = title_;
        snap.artist = artist_;
    }
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        snap.can_previous = queue_.size() > 1;
        snap.can_next = queue_.size() > 1;
    }
    return snap;
}

std::vector<MusicPlayer::LyricLine> MusicPlayer::GetLyricLines() {
    std::lock_guard<std::mutex> lock(lyric_mutex_);
    return lyric_;
}

std::unique_ptr<LvglImage> MusicPlayer::TakeCover() {
    std::lock_guard<std::mutex> lock(art_mutex_);
    return std::move(cover_);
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
    std::string chosen_duration;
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
        ExtractPseudoField(object, "DURATION", &chosen_duration);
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

    track->source = Source::kKuwo;
    track->title = chosen_name;
    track->artist = chosen_artist;
    track->kuwo_rid = chosen_rid;
    track->url = mp3_url;
    track->duration_ms = atoi(chosen_duration.c_str()) * 1000;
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
        track->source = Source::kNetease;
        track->title = name->valuestring;
        track->artist = artist;
        track->song_id = std::to_string(static_cast<long long>(id->valuedouble));
        std::string play_url;
        if (NeteaseAccount::Get().ResolvePlayUrl(track->song_id, &play_url) && !play_url.empty()) {
            track->url = play_url;
        } else {
            track->url = "https://music.163.com/song/media/outer/url?id=" + track->song_id + ".mp3";
        }
        ESP_LOGI(TAG, "netease: %s - %s -> %s", artist.c_str(), track->title.c_str(),
                 track->url.c_str());
        return true;
    }
    return false;
}

bool MusicPlayer::BuildNeteaseQueue(const std::string& keyword) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return false;
    }
    const std::string search_url =
        "https://music.163.com/api/search/get/web?s=" + UrlEncode(keyword) +
        "&type=1&offset=0&limit=10";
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
        Track track;
        track.source = Source::kNetease;
        track.title = name->valuestring;
        track.song_id = std::to_string(static_cast<long long>(id->valuedouble));
        cJSON* artists = cJSON_GetObjectItem(song, "artists");
        if (cJSON_IsArray(artists) && artists->child != nullptr) {
            cJSON* first = cJSON_GetObjectItem(artists->child, "name");
            if (cJSON_IsString(first) && first->valuestring != nullptr) {
                track.artist = first->valuestring;
            }
        }
        cJSON* duration = cJSON_GetObjectItem(song, "duration");
        if (cJSON_IsNumber(duration)) {
            track.duration_ms = static_cast<int>(duration->valuedouble);
        }
        cJSON* album = cJSON_GetObjectItem(song, "album");
        if (!cJSON_IsObject(album)) {
            album = cJSON_GetObjectItem(song, "al");
        }
        if (cJSON_IsObject(album)) {
            cJSON* pic = cJSON_GetObjectItem(album, "picUrl");
            if (cJSON_IsString(pic) && pic->valuestring != nullptr) {
                track.cover_url = NormalizeCoverUrl(pic->valuestring);
            }
        }
        queue_.push_back(std::move(track));
        if (queue_.size() >= 8) {
            break;
        }
    }
    ESP_LOGI(TAG, "netease queue for '%s': %u tracks", keyword.c_str(),
             static_cast<unsigned>(queue_.size()));
    return !queue_.empty();
}

bool MusicPlayer::BuildKuwoQueue(const std::string& keyword) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return false;
    }
    const std::string search_url =
        "http://search.kuwo.cn/r.s?all=" + UrlEncode(keyword) +
        "&ft=music&itemset=web_2013&client=kt&pn=0&rn=10&rformat=json&encoding=utf8";
    auto http = network->CreateHttp(3);
    if (!http) {
        return false;
    }
    int status = 0;
    const std::string body = HttpGetText(*http, search_url, 8000, &status);
    if (body.empty()) {
        return false;
    }
    std::size_t pos = body.find("'abslist'");
    if (pos == std::string::npos) {
        pos = body.find("\"abslist\"");
    }
    if (pos == std::string::npos) {
        return false;
    }
    std::size_t cursor = pos;
    while (queue_.size() < 5) {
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
        std::string duration;
        if (!ExtractPseudoField(object, "NAME", &name) ||
            !ExtractPseudoField(object, "MUSICRID", &rid)) {
            continue;
        }
        ExtractPseudoField(object, "ARTIST", &artist);
        ExtractPseudoField(object, "DURATION", &duration);
        name = Trim(ReplaceAll(ReplaceAll(name, "&nbsp;", " "), "\\/", "/"));
        artist = Trim(ReplaceAll(artist, "&nbsp;", " "));
        if (name.empty() || rid.empty() || ContainsRejectedWord(name)) {
            continue;
        }
        Track track;
        track.source = Source::kKuwo;
        track.title = name;
        track.artist = artist;
        track.kuwo_rid = rid;
        track.duration_ms = atoi(duration.c_str()) * 1000;
        queue_.push_back(std::move(track));
    }
    ESP_LOGI(TAG, "kuwo queue for '%s': %u tracks", keyword.c_str(),
             static_cast<unsigned>(queue_.size()));
    return !queue_.empty();
}

bool MusicPlayer::BuildLikedQueue() {
    auto& account = NeteaseAccount::Get();
    if (!account.HasCookie()) {
        SetError("还没有登录网易云，先说\"登录网易云\"扫码，之后就能放我喜欢的歌了");
        return false;
    }
    std::vector<NeteaseAccount::LikedSong> songs;
    if (!account.FetchLikedPage(&songs, 24) || songs.empty()) {
        const std::string err = account.last_error();
        SetError(err.empty() ? "读取「我喜欢的音乐」失败" : err);
        return false;
    }
    for (auto& song : songs) {
        Track track;
        track.source = Source::kNetease;
        track.title = song.title;
        track.artist = song.artist;
        track.song_id = song.id;
        track.cover_url = NormalizeCoverUrl(song.cover_url);
        track.duration_ms = song.duration_ms;
        queue_.push_back(std::move(track));
    }
    ESP_LOGI(TAG, "liked queue: %u tracks", static_cast<unsigned>(queue_.size()));
    return true;
}

bool MusicPlayer::ResolveUrl(Track* track) {
    if (!track->url.empty()) {
        return true;
    }
    auto network = Board::GetInstance().GetNetwork();
    if (network != nullptr && track->source == Source::kNetease && !track->song_id.empty()) {
        std::string url;
        if (NeteaseAccount::Get().ResolvePlayUrl(track->song_id, &url) && !url.empty()) {
            track->url = url;
            return true;
        }
    }
    if (network != nullptr && track->source == Source::kKuwo && !track->kuwo_rid.empty()) {
        const std::string url = "http://antiserver.kuwo.cn/anti.s?type=convert_url&format=mp3"
                                "&response=url&rid=" +
                                UrlEncode(track->kuwo_rid);
        auto http = network->CreateHttp(3);
        if (http) {
            int status = 0;
            const std::string mp3_url = Trim(HttpGetText(*http, url, 8000, &status));
            if (mp3_url.rfind("http", 0) == 0) {
                track->url = mp3_url;
                return true;
            }
        }
    }

    // 这首取不到（会员/版权），按歌名去别的音源兜底
    if (!track->title.empty()) {
        Track alt;
        const std::string keyword =
            track->artist.empty() ? track->title : (track->title + " " + track->artist);
        if (ResolveKuwo(keyword, &alt) && !alt.url.empty()) {
            const std::string poster = track->cover_url;
            *track = alt;
            if (track->cover_url.empty()) {
                track->cover_url = poster;
            }
            return true;
        }
        if (ResolveNetease(keyword, &alt) && !alt.url.empty()) {
            const std::string poster = track->cover_url;
            *track = alt;
            if (track->cover_url.empty()) {
                track->cover_url = poster;
            }
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------- 播放控制

bool MusicPlayer::Play(const std::string& keyword) {
    if (Trim(keyword).empty()) {
        SetError("请提供歌名");
        return false;
    }
    Stop();
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_.clear();
    }
    bool ok = false;
    if (NeteaseAccount::Get().HasCookie()) {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        ok = BuildNeteaseQueue(keyword);
        if (!ok) {
            ok = BuildKuwoQueue(keyword);
        }
    } else {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        ok = BuildKuwoQueue(keyword);
        if (!ok) {
            ok = BuildNeteaseQueue(keyword);
        }
    }
    if (!ok) {
        SetError("没有找到可播放的歌曲：" + keyword);
        return false;
    }
    return StartIndex(0);
}

bool MusicPlayer::PlayLiked() {
    Stop();
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_.clear();
        if (!BuildLikedQueue()) {
            queue_.clear();
            return false;
        }
    }
    size_t start = 0;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (queue_.size() > 1) {
            start = esp_random() % queue_.size();
        }
    }
    return StartIndex(start);
}

void MusicPlayer::Stop() {
    generation_.fetch_add(1);  // 让正在跑的任务看到代数变化后退出
    for (int i = 0; i < 150 && task_ != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (task_ != nullptr) {
        ESP_LOGW(TAG, "music task still running after stop request");
    }
    active_.store(false);
    paused_.store(false);
}

bool MusicPlayer::TogglePause() {
    if (!active_.load()) {
        return false;
    }
    const bool next = !paused_.load();
    paused_.store(next);
    ESP_LOGI(TAG, "%s", next ? "paused" : "resumed");
    return next;
}

void MusicPlayer::HoldForVoice() {
    if (!active_.load()) {
        return;
    }
    voice_hold_.store(true);
    if (!paused_.load()) {
        voice_hold_did_pause_.store(true);
        paused_.store(true);
        ESP_LOGI(TAG, "held for voice input");
    }
}

void MusicPlayer::ReleaseVoiceHold() {
    if (!voice_hold_.exchange(false)) {
        return;
    }
    if (voice_hold_did_pause_.exchange(false)) {
        paused_.store(false);
        ESP_LOGI(TAG, "resumed after voice input");
    }
}

bool MusicPlayer::Next() { return StartIndex(queue_index_.load() + 1); }

bool MusicPlayer::Previous() {
    const size_t size = [this]() {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        return queue_.size();
    }();
    if (size == 0) {
        return false;
    }
    const size_t current = queue_index_.load();
    const size_t target = (current + size - 1) % size;
    return StartIndex(target);
}

bool MusicPlayer::StartIndex(size_t index) {
    Track track;
    size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        count = queue_.size();
        if (count == 0) {
            SetError("当前没有播放队列");
            return false;
        }
        queue_index_.store(index % count);
        track = queue_[queue_index_.load()];
    }
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        title_ = track.title;
        artist_ = track.artist;
        error_.clear();
    }
    position_ms_.store(0);
    duration_ms_.store(static_cast<uint32_t>(track.duration_ms > 0 ? track.duration_ms : 0));
    {
        std::lock_guard<std::mutex> lock(lyric_mutex_);
        lyric_.clear();
    }
    lyric_version_.fetch_add(1);
    ClearArtwork();
    StartTask(track);
    return true;
}

void MusicPlayer::StartTask(const Track& track) {
    auto* context = new (std::nothrow) TaskContext{this, track, generation_.fetch_add(1) + 1};
    if (context == nullptr) {
        SetError("内存不足");
        return;
    }
    // 对话中切歌：新歌保持暂停，等说完话再继续播
    paused_.store(voice_hold_.load());
    active_.store(true);
    if (xTaskCreate(&MusicPlayer::TaskEntry, "music_player", kTaskStackSize, context,
                    kTaskPriority, &task_) != pdPASS) {
        task_ = nullptr;
        active_.store(false);
        delete context;
        SetError("创建播放任务失败");
    }
}

void MusicPlayer::TaskEntry(void* arg) {
    auto* context = static_cast<TaskContext*>(arg);
    context->player->Run(context);
}

void MusicPlayer::FetchArtworkAndLyric(const Track& track) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return;
    }

    // 封面：下载 JPEG 后按 480x480 解码成 RGB565
    if (!track.cover_url.empty()) {
        auto http = network->CreateHttp(3);
        if (http) {
            int status = 0;
            const std::string image = HttpGetText(*http, track.cover_url, 8000, &status);
            if (!image.empty()) {
                uint8_t* pixels = nullptr;
                size_t len = 0;
                size_t width = 0;
                size_t height = 0;
                size_t stride = 0;
                if (jpeg_to_image_fit(reinterpret_cast<const uint8_t*>(image.data()), image.size(),
                                      kCoverPixels, kCoverPixels, &pixels, &len, &width, &height,
                                      &stride) == ESP_OK &&
                    pixels != nullptr) {
                    auto img = std::make_unique<LvglAllocatedImage>(
                        pixels, len, static_cast<int>(width), static_cast<int>(height),
                        static_cast<int>(stride), LV_COLOR_FORMAT_RGB565);
                    if (img->IsValid()) {
                        std::lock_guard<std::mutex> lock(art_mutex_);
                        cover_ = std::move(img);
                        ESP_LOGI(TAG, "cover ready %ux%u", static_cast<unsigned>(width),
                                 static_cast<unsigned>(height));
                    }
                    // IsValid()==false 时不要手动释放 pixels：LvglAllocatedImage
                    // 已经接管这块内存，析构时会 heap_caps_free，手动释放会二次释放。
                } else if (pixels != nullptr) {
                    heap_caps_free(pixels);
                }
            }
        }
    }

    // 歌词：网易云 /api/song/lyric
    if (!track.song_id.empty()) {
        auto http = network->CreateHttp(3);
        if (http) {
            int status = 0;
            const std::string url =
                "https://music.163.com/api/song/lyric?id=" + track.song_id + "&lv=1&kv=1&tv=-1";
            const std::string body = HttpGetText(*http, url, 8000, &status);
            if (!body.empty()) {
                std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body.c_str()),
                                                                     cJSON_Delete);
                cJSON* lrc = root ? cJSON_GetObjectItem(root.get(), "lrc") : nullptr;
                cJSON* text = cJSON_IsObject(lrc) ? cJSON_GetObjectItem(lrc, "lyric") : nullptr;
                if (cJSON_IsString(text) && text->valuestring != nullptr) {
                    auto lines = ParseLrc(text->valuestring);
                    if (!lines.empty()) {
                        std::lock_guard<std::mutex> lock(lyric_mutex_);
                        lyric_ = std::move(lines);
                        lyric_version_.fetch_add(1);
                        ESP_LOGI(TAG, "lyric ready, %u lines",
                                 static_cast<unsigned>(lyric_.size()));
                    }
                }
            }
        }
    }
}

void MusicPlayer::Run(TaskContext* context) {
    // 不能用 lock_guard：任务结尾 vTaskDelete 不会调用析构函数，锁就永远解不开了。
    stream_mutex_.lock();

    auto& board = Board::GetInstance();
    auto network = board.GetNetwork();
    auto codec = board.GetAudioCodec();
    uint8_t* mp3_buffer = nullptr;
    int16_t* pcm_buffer = nullptr;
    HMP3Decoder decoder = nullptr;
    void* resampler = nullptr;
    int resampler_src_rate = 0;
    bool reached_eof = false;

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
        if (!ResolveUrl(&context->track)) {
            SetError("这首歌取不到可播放的音源");
            break;
        }
        // 兜底音源可能换了歌，界面跟着更新
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (!context->track.title.empty()) {
                title_ = context->track.title;
            }
            if (!context->track.artist.empty()) {
                artist_ = context->track.artist;
            }
        }

        auto http = network->CreateHttp(4);
        if (!http) {
            SetError("创建 HTTP 失败");
            break;
        }
        http->SetTimeout(10000);
        http->SetHeader("User-Agent", kUserAgent);
        if (auto opened = http->Open("GET", context->track.url); !opened) {
            SetError("连接音乐源失败: " + opened.error().ToString());
            break;
        }
        auto status = http->GetStatusCode();
        if (!status || *status != 200) {
            SetError("音乐源返回 HTTP " + std::to_string(status ? *status : -1));
            http->Close();
            break;
        }

        mp3_buffer = static_cast<uint8_t*>(heap_caps_malloc(kMp3BufferSize, MALLOC_CAP_SPIRAM));
        // PCM 输出放静态缓冲：省一次内部分配，也留出余量兜住解码器偶发越界
        static int16_t s_pcm_buffer[MAX_NCHAN * MAX_NSAMP + 2048];
        pcm_buffer = s_pcm_buffer;
        decoder = MP3InitDecoder();
        if (mp3_buffer == nullptr || decoder == nullptr) {
            SetError("内存不足");
            http->Close();
            break;
        }

        if (auto display = board.GetDisplay(); display != nullptr) {
            display->ShowNotification(GetCurrentTitle());
        }
        // 音频流已经连上了，边缓冲边把封面和歌词抓下来
        CheckHeap("before artwork");
        FetchArtworkAndLyric(context->track);
        CheckHeap("after artwork");

        int bytes_left = 0;
        uint8_t* read_ptr = mp3_buffer;
        bool eof = false;
        int bytes_since_frame = 0;
        uint32_t played_frames = 0;
        std::vector<int16_t> mono;
        std::vector<int16_t> resampled;

        while (generation_.load() == context->generation) {
            if (paused_.load()) {
                vTaskDelay(pdMS_TO_TICKS(40));
                continue;
            }
            // 和小智说话时（TTS 正在播）先让出 codec，等它说完再接着放。
            // 注意不能在 listening 时停歌：listen 是回复结束后的常态，那会把刚放两秒的歌掐掉。
            if (Application::GetInstance().GetDeviceState() == kDeviceStateSpeaking) {
                vTaskDelay(pdMS_TO_TICKS(80));
                continue;
            }
            // TTS 播完后应用会把输出关掉（Write 变成空操作），这里恢复；已开启时是空操作。
            codec->EnableOutput(true);

            // 补数据
            if (!eof && bytes_left < kTopUpTarget) {
                if (read_ptr != mp3_buffer && bytes_left > 0) {
                    std::memmove(mp3_buffer, read_ptr, bytes_left);
                }
                read_ptr = mp3_buffer;
                while (bytes_left < kTopUpTarget) {
                    if (generation_.load() != context->generation) {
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
                reached_eof = eof;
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
            static int s_heap_probe = 0;
            if (s_heap_probe < 5) {
                ++s_heap_probe;
                CheckHeap("mp3 decode");
            }
            const int consumed = bytes_left - decode_left;
            read_ptr = decode_ptr;
            bytes_left = decode_left;
            bytes_since_frame += consumed;

            if (result != 0) {
                if (result == ERR_MP3_INDATA_UNDERFLOW) {
                    if (eof) {
                        reached_eof = true;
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
                    reached_eof = true;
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
                played_frames += static_cast<uint32_t>(output.size());
                position_ms_.store(static_cast<uint32_t>(
                    static_cast<uint64_t>(played_frames) * 1000ULL /
                    static_cast<uint64_t>(target_rate)));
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
    pcm_buffer = nullptr;  // 静态缓冲，不需要释放

    // 只清自己的状态：已经切到新歌（代数变了）时 active_/task_ 属于新任务，
    // 在这里清掉会让界面以为播放停了（点上下一首瞬间跳回主页）。
    if (generation_.load() == context->generation) {
        active_.store(false);
        paused_.store(false);
        task_ = nullptr;
    }
    stream_mutex_.unlock();

    // 一首正常放完就自动下一首；被用户切歌/停止（代数变了）则不续
    const bool advance = reached_eof && generation_.load() == context->generation;
    MusicPlayer* player = context->player;
    delete context;
    if (advance) {
        player->StartIndex(player->queue_index_.load() + 1);
    }
    vTaskDelete(nullptr);
}
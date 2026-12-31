#include "music_player.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include <esp_log.h>

#include "esp_ae_rate_cvt.h"
#include "esp_aac_dec.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_types.h"
#include "esp_mp3_dec.h"

#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "http.h"

#define RATE_CVT_CFG(_src_rate, _dest_rate, _channel)                                        \
    (esp_ae_rate_cvt_cfg_t) {                                                                \
        .src_rate = (uint32_t)(_src_rate), .dest_rate = (uint32_t)(_dest_rate),              \
        .channel = (uint8_t)(_channel), .bits_per_sample = ESP_AUDIO_BIT16, .complexity = 2, \
        .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,                                        \
    }

namespace {

constexpr const char* kApiUrl = "https://flac.music.hi.cn/ajax.php";
constexpr const char* kBoundary = "----XiaoZhiMusicBoundary7MA4YWxkTrZu0gW";
constexpr int kApiTimeoutMs = 8000;
constexpr int kStreamTimeoutMs = 8000;
constexpr size_t kStreamReadBufferSize = 2048;
constexpr size_t kMaxProbeBytes = 512 * 1024;
constexpr uint32_t kMaxPcmFrameBytes = 64 * 1024;
constexpr uint32_t kMusicTaskStackSize = 8192;
constexpr UBaseType_t kMusicTaskPriority = 2;
constexpr size_t kMaxLyricCandidates = 3;
constexpr int kFallbackOutputRate = 24000;
constexpr uint32_t kPcmBlockMs = 200;
const char* TAG = "MusicPlayer";

struct TrackInfo {
    std::string media_id;
    std::string name;
    std::string artist;
    std::string time;
    std::string sign;
};

enum class MusicFormat {
    kUnknown,
    kMp3,
    kAac,
};

bool IsSupportedUrl(const std::string& url) {
    return url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0;
}

std::string JsonString(const cJSON* object, const char* name) {
    if (!cJSON_IsObject(object)) {
        return {};
    }
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsString(item) || item->valuestring == nullptr) {
        return {};
    }
    return item->valuestring;
}

using FormFields = std::vector<std::pair<const char*, std::string>>;

bool PostMultipart(Http& http, const char* act, const FormFields& fields, std::string& response) {
    std::string body;
    body.reserve(256 + fields.size() * 96);
    for (const auto& [name, value] : fields) {
        body += "--";
        body += kBoundary;
        body += "\r\nContent-Disposition: form-data; name=\"";
        body += name;
        body += "\"\r\n\r\n";
        body += value;
        body += "\r\n";
    }
    body += "--";
    body += kBoundary;
    body += "--\r\n";

    http.SetTimeout(kApiTimeoutMs);
    http.SetHeader("Content-Type", std::string("multipart/form-data; boundary=") + kBoundary);
    http.SetHeader("Accept", "application/json, text/plain, */*");
    http.SetHeader("Accept-Encoding", "identity");
    http.SetContent(std::move(body));

    const std::string url = std::string(kApiUrl) + "?act=" + act;
    auto opened = http.Open("POST", url);
    if (!opened) {
        ESP_LOGE(TAG, "HTTP open failed for %s: %s", act, opened.error().ToString().c_str());
        return false;
    }
    auto status = http.GetStatusCode();
    if (!status) {
        ESP_LOGE(TAG, "HTTP status failed for %s: %s", act, status.error().ToString().c_str());
        return false;
    }
    if (*status < 200 || *status >= 300) {
        ESP_LOGE(TAG, "HTTP %s returned status %d", act, *status);
        return false;
    }
    response = http.ReadAll();
    return !response.empty();
}

bool SearchTracks(Http& http, const std::string& keyword, std::vector<TrackInfo>& tracks) {
    tracks.clear();
    std::string response;
    if (!PostMultipart(http, "search",
                       {{"platform", "myhkw"},
                        {"keyword", keyword},
                        {"page", "1"},
                        {"size", "10"},
                        {"type", "kw"}},
                       response)) {
        return false;
    }
    CJsonUniquePtr root(cJSON_Parse(response.c_str()));
    if (!root) {
        ESP_LOGE(TAG, "Invalid search response");
        return false;
    }
    const cJSON* code = cJSON_GetObjectItemCaseSensitive(root.get(), "code");
    if (!cJSON_IsNumber(code) || code->valueint != 0) {
        ESP_LOGW(TAG, "Search failed: code=%d msg=%s", cJSON_IsNumber(code) ? code->valueint : -1,
                 JsonString(root.get(), "msg").c_str());
        return false;
    }
    const cJSON* data = cJSON_GetObjectItemCaseSensitive(root.get(), "data");
    const cJSON* list = cJSON_GetObjectItemCaseSensitive(data, "list");
    if (!cJSON_IsArray(list)) {
        return false;
    }
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, list) {
        if (!cJSON_IsObject(item)) {
            continue;
        }
        TrackInfo track;
        track.media_id = JsonString(item, "media_id");
        track.sign = JsonString(item, "sign");
        track.name = JsonString(item, "name");
        track.artist = JsonString(item, "artist");
        const cJSON* time_item = cJSON_GetObjectItemCaseSensitive(item, "time");
        if (track.media_id.empty() || track.sign.empty() || !cJSON_IsNumber(time_item)) {
            continue;
        }
        char time_buf[24];
        snprintf(time_buf, sizeof(time_buf), "%lld",
                 static_cast<long long>(time_item->valuedouble));
        track.time = time_buf;
        tracks.push_back(std::move(track));
    }
    return !tracks.empty();
}

// The API is sensitive to multi-word queries (e.g. "晴天 周杰伦" returns an empty list
// while "晴天" matches), so retry with the individual words when the full phrase fails.
bool SearchTracksWithFallback(Http& http, const std::string& keyword,
                              std::vector<TrackInfo>& tracks) {
    if (SearchTracks(http, keyword, tracks)) {
        return true;
    }
    size_t start = 0;
    while (start < keyword.size()) {
        const size_t end = keyword.find(' ', start);
        const std::string token =
            keyword.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!token.empty() && token != keyword && SearchTracks(http, token, tracks)) {
            ESP_LOGI(TAG, "Search fallback matched using token '%s'", token.c_str());
            return true;
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return false;
}

// Parses LRC time tags like `[mm:ss.xx]` / `[mm:ss.xxx]` / `[mm:ss:xx]` / `[mm:ss]`.
bool ParseTimeTag(const std::string& tag, uint32_t& start_ms) {
    const size_t colon = tag.find(':');
    if (colon == std::string::npos || colon == 0 || colon > 4) {
        return false;
    }
    uint32_t minutes = 0;
    for (size_t i = 0; i < colon; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(tag[i]))) {
            return false;
        }
        minutes = minutes * 10 + static_cast<uint32_t>(tag[i] - '0');
    }
    const size_t frac_sep = tag.find_first_of(".:", colon + 1);
    const size_t sec_end = frac_sep == std::string::npos ? tag.size() : frac_sep;
    if (sec_end <= colon + 1 || sec_end - colon - 1 > 2) {
        return false;
    }
    uint32_t seconds = 0;
    for (size_t i = colon + 1; i < sec_end; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(tag[i]))) {
            return false;
        }
        seconds = seconds * 10 + static_cast<uint32_t>(tag[i] - '0');
    }
    uint32_t frac_ms = 0;
    if (frac_sep != std::string::npos) {
        const std::string frac = tag.substr(frac_sep + 1);
        if (frac.empty()) {
            return false;
        }
        uint32_t value = 0;
        for (size_t i = 0; i < frac.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(frac[i]))) {
                return false;
            }
            if (i < 3) {
                value = value * 10 + static_cast<uint32_t>(frac[i] - '0');
            }
        }
        if (frac.size() == 1) {
            frac_ms = value * 100;
        } else if (frac.size() == 2) {
            frac_ms = value * 10;
        } else {
            frac_ms = value;
        }
    }
    start_ms = minutes * 60000U + seconds * 1000U + frac_ms;
    return true;
}

std::string TrimText(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r')) {
        ++begin;
    }
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r')) {
        --end;
    }
    return text.substr(begin, end - begin);
}

std::vector<MusicLyricLine> ParseLrc(const std::string& lrc) {
    std::vector<MusicLyricLine> lines;
    size_t pos = 0;
    while (pos < lrc.size()) {
        const size_t eol = lrc.find('\n', pos);
        const std::string line =
            lrc.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? lrc.size() : eol + 1;
        if (line.empty()) {
            continue;
        }

        size_t cursor = 0;
        uint32_t times[16];
        size_t time_count = 0;
        bool metadata_tag = false;
        while (cursor < line.size() && line[cursor] == '[') {
            const size_t close = line.find(']', cursor);
            if (close == std::string::npos) {
                break;
            }
            uint32_t time_ms = 0;
            if (ParseTimeTag(line.substr(cursor + 1, close - cursor - 1), time_ms)) {
                if (time_count < 16) {
                    times[time_count++] = time_ms;
                }
            } else {
                metadata_tag = true;
                break;
            }
            cursor = close + 1;
        }
        if (time_count == 0 || metadata_tag) {
            continue;
        }
        const std::string text = TrimText(line.substr(cursor));
        if (text.empty()) {
            continue;
        }
        for (size_t i = 0; i < time_count; ++i) {
            MusicLyricLine lyric;
            lyric.start_ms = times[i];
            lyric.text = text;
            lines.push_back(std::move(lyric));
        }
    }
    std::stable_sort(lines.begin(), lines.end(), [](const MusicLyricLine& a, const MusicLyricLine& b) {
        return a.start_ms < b.start_ms;
    });
    return lines;
}

bool FetchLyrics(Http& http, const TrackInfo& track, std::vector<MusicLyricLine>& lines) {
    std::string response;
    if (!PostMultipart(http, "getLyric",
                       {{"platform", "myhkw"},
                        {"songid", track.media_id},
                        {"time", track.time},
                        {"sign", track.sign}},
                       response)) {
        return false;
    }
    CJsonUniquePtr root(cJSON_Parse(response.c_str()));
    if (!root) {
        return false;
    }
    const cJSON* code = cJSON_GetObjectItemCaseSensitive(root.get(), "code");
    if (!cJSON_IsNumber(code) || code->valueint != 0) {
        return false;
    }
    const cJSON* data = cJSON_GetObjectItemCaseSensitive(root.get(), "data");
    if (!cJSON_IsString(data) || data->valuestring == nullptr) {
        return false;
    }
    lines = ParseLrc(data->valuestring);
    return !lines.empty();
}

bool ResolveAudioUrl(Http& http, const TrackInfo& track, std::string& url) {
    std::string response;
    if (!PostMultipart(http, "getUrl",
                       {{"platform", "myhkw"},
                        {"songid", track.media_id},
                        {"format", "mp3"},
                        {"bitrate", ""},
                        {"time", track.time},
                        {"sign", track.sign}},
                       response)) {
        return false;
    }
    CJsonUniquePtr root(cJSON_Parse(response.c_str()));
    if (!root) {
        ESP_LOGE(TAG, "Invalid getUrl response");
        return false;
    }
    const cJSON* code = cJSON_GetObjectItemCaseSensitive(root.get(), "code");
    if (!cJSON_IsNumber(code) || code->valueint != 0) {
        ESP_LOGW(TAG, "getUrl failed: code=%d msg=%s", cJSON_IsNumber(code) ? code->valueint : -1,
                 JsonString(root.get(), "msg").c_str());
        return false;
    }
    const cJSON* data = cJSON_GetObjectItemCaseSensitive(root.get(), "data");
    url = JsonString(data, "url");
    if (!IsSupportedUrl(url)) {
        ESP_LOGW(TAG, "getUrl returned an unsupported url");
        url.clear();
        return false;
    }
    const std::string format = JsonString(data, "format");
    ESP_LOGI(TAG, "Resolved url (format=%s): %s", format.empty() ? "?" : format.c_str(), url.c_str());
    return true;
}

bool LooksLikeId3(const uint8_t* data, size_t len) {
    return len >= 10 && data[0] == 'I' && data[1] == 'D' && data[2] == '3';
}

// Detects MP3 vs ADTS AAC from the leading bytes, skipping a leading ID3v2 tag.
// Returns false when more data is needed to decide.
bool ClassifyStream(const std::vector<uint8_t>& data, MusicFormat& format, size_t& skip) {
    if (data.size() < 10) {
        return false;
    }
    size_t start = 0;
    if (LooksLikeId3(data.data(), data.size())) {
        const size_t tag_size = (static_cast<size_t>(data[6] & 0x7F) << 21) |
                                (static_cast<size_t>(data[7] & 0x7F) << 14) |
                                (static_cast<size_t>(data[8] & 0x7F) << 7) |
                                static_cast<size_t>(data[9] & 0x7F);
        start = 10 + tag_size;
        if (data[5] & 0x10) {
            start += 10;  // ID3v2.4 footer
        }
        if (data.size() < start + 4) {
            return false;
        }
    }
    const size_t limit = std::min(data.size(), start + 64);
    for (size_t i = start; i + 1 < limit; ++i) {
        const uint8_t b0 = data[i];
        const uint8_t b1 = data[i + 1];
        if (b0 != 0xFF || (b1 & 0xE0) != 0xE0) {
            continue;
        }
        // ADTS AAC uses layer bits 00; MPEG audio frames use layer 1-3.
        if ((b1 & 0xF0) == 0xF0 && (b1 & 0x06) == 0) {
            format = MusicFormat::kAac;
        } else {
            format = MusicFormat::kMp3;
        }
        skip = i;
        return true;
    }
    return false;
}

// Decodes a streaming MP3/AAC source to mono PCM at the codec output rate and feeds
// fixed-duration PCM blocks into the AudioService playback queue.
class MusicStreamDecoder {
public:
    MusicStreamDecoder(AudioService& audio_service, uint32_t playback_id, int output_rate,
                       std::function<bool()> is_cancelled, std::function<void()> on_started)
        : audio_service_(audio_service),
          playback_id_(playback_id),
          output_rate_(output_rate),
          is_cancelled_(std::move(is_cancelled)),
          on_started_(std::move(on_started)) {
        block_target_ = static_cast<size_t>(output_rate_) * kPcmBlockMs / 1000;
        if (block_target_ < 256) {
            block_target_ = 256;
        }
        out_buf_.resize(4096);
        block_.reserve(block_target_ + 2048);
    }

    ~MusicStreamDecoder() { Close(); }

    bool Open(bool aac) {
        static std::once_flag register_once;
        std::call_once(register_once, []() {
            esp_mp3_dec_register();
            esp_aac_dec_register();
        });

        esp_aac_dec_cfg_t aac_cfg = {};
        aac_cfg.sample_rate = ESP_AUDIO_SAMPLE_RATE_48K;
        aac_cfg.channel = ESP_AUDIO_MONO;
        aac_cfg.bits_per_sample = ESP_AUDIO_BIT16;
        aac_cfg.no_adts_header = false;
        aac_cfg.aac_plus_enable = false;

        esp_audio_simple_dec_cfg_t cfg = {};
        cfg.dec_type = aac ? ESP_AUDIO_SIMPLE_DEC_TYPE_AAC : ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
        if (aac) {
            cfg.dec_cfg = &aac_cfg;
            cfg.cfg_size = sizeof(aac_cfg);
        }
        cfg.use_frame_dec = false;

        esp_audio_err_t err = esp_audio_simple_dec_open(&cfg, &decoder_);
        if (err != ESP_AUDIO_ERR_OK || decoder_ == nullptr) {
            ESP_LOGE(TAG, "Failed to open %s decoder: %d", aac ? "AAC" : "MP3", err);
            decoder_ = nullptr;
            return false;
        }
        ESP_LOGI(TAG, "Streaming decoder opened (%s -> %d Hz mono)", aac ? "AAC" : "MP3",
                 output_rate_);
        return true;
    }

    bool Feed(const uint8_t* data, size_t len, bool eos) {
        if (decoder_ == nullptr) {
            return false;
        }
        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = const_cast<uint8_t*>(data);
        raw.len = static_cast<uint32_t>(len);
        raw.eos = eos;
        raw.frame_recover = ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE;

        int guard = 0;
        while (raw.len > 0 || (eos && guard == 0)) {
            if (++guard > 4096) {
                ESP_LOGE(TAG, "Decoder made no progress");
                return false;
            }
            esp_audio_simple_dec_out_t out = {};
            out.buffer = out_buf_.data();
            out.len = static_cast<uint32_t>(out_buf_.size());
            esp_audio_err_t err = esp_audio_simple_dec_process(decoder_, &raw, &out);
            if (err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                if (out.needed_size == 0 || out.needed_size > kMaxPcmFrameBytes) {
                    ESP_LOGE(TAG, "Unexpected PCM frame size: %u", (unsigned)out.needed_size);
                    return false;
                }
                out_buf_.resize(out.needed_size);
                continue;
            }
            if (err != ESP_AUDIO_ERR_OK) {
                ESP_LOGE(TAG, "Audio decode failed: %d", err);
                return false;
            }
            if (out.decoded_size > 0 && !HandlePcm(out_buf_.data(), out.decoded_size)) {
                return false;
            }
            if (raw.consumed == 0) {
                if (raw.len > 0) {
                    ESP_LOGW(TAG, "Decoder stopped with %u bytes unconsumed", (unsigned)raw.len);
                }
                break;
            }
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
        }
        return true;
    }

    bool Flush() {
        if (!block_.empty() && !PushBlock()) {
            return false;
        }
        return true;
    }

    bool HasOutput() const { return pushed_any_; }

private:
    AudioService& audio_service_;
    uint32_t playback_id_;
    int output_rate_;
    std::function<bool()> is_cancelled_;
    std::function<void()> on_started_;

    esp_audio_simple_dec_handle_t decoder_ = nullptr;
    esp_ae_rate_cvt_handle_t resampler_ = nullptr;
    int resampler_input_rate_ = 0;
    int report_rate_ = 0;
    bool pushed_any_ = false;
    uint64_t pushed_samples_ = 0;
    size_t block_target_ = 0;

    std::vector<uint8_t> out_buf_;
    std::vector<int16_t> mono_buf_;
    std::vector<int16_t> resampled_buf_;
    std::vector<int16_t> block_;

    void Close() {
        if (decoder_ != nullptr) {
            esp_audio_simple_dec_close(decoder_);
            decoder_ = nullptr;
        }
        if (resampler_ != nullptr) {
            esp_ae_rate_cvt_close(resampler_);
            resampler_ = nullptr;
        }
    }

    bool EnsureResampler(int input_rate) {
        if (resampler_ != nullptr && resampler_input_rate_ == input_rate) {
            return true;
        }
        if (resampler_ != nullptr) {
            esp_ae_rate_cvt_close(resampler_);
            resampler_ = nullptr;
        }
        esp_ae_rate_cvt_cfg_t cfg = RATE_CVT_CFG(input_rate, output_rate_, ESP_AUDIO_MONO);
        esp_ae_err_t err = esp_ae_rate_cvt_open(&cfg, &resampler_);
        if (err != ESP_AE_ERR_OK || resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to open resampler %d -> %d: %d", input_rate, output_rate_, err);
            resampler_ = nullptr;
            return false;
        }
        resampler_input_rate_ = input_rate;
        return true;
    }

    bool HandlePcm(const uint8_t* data, size_t bytes) {
        esp_audio_simple_dec_info_t info = {};
        if (esp_audio_simple_dec_get_info(decoder_, &info) != ESP_AUDIO_ERR_OK) {
            return true;
        }
        if (info.bits_per_sample != 16 || (info.channel != 1 && info.channel != 2) ||
            info.sample_rate == 0) {
            ESP_LOGE(TAG, "Unsupported PCM format: %u Hz %u ch %u bit", (unsigned)info.sample_rate,
                     (unsigned)info.channel, (unsigned)info.bits_per_sample);
            return false;
        }
        if (info.sample_rate != report_rate_) {
            ESP_LOGI(TAG, "Decoded audio: %u Hz %u ch", (unsigned)info.sample_rate,
                     (unsigned)info.channel);
            report_rate_ = static_cast<int>(info.sample_rate);
        }

        const size_t sample_count = bytes / sizeof(int16_t);
        const auto* samples = reinterpret_cast<const int16_t*>(data);
        const int16_t* mono = samples;
        size_t mono_count = sample_count;
        if (info.channel == 2) {
            mono_count = sample_count / 2;
            mono_buf_.resize(mono_count);
            for (size_t i = 0; i < mono_count; ++i) {
                const int32_t sum = static_cast<int32_t>(samples[2 * i]) + samples[2 * i + 1];
                mono_buf_[i] = static_cast<int16_t>(sum / 2);
            }
            mono = mono_buf_.data();
        }
        if (mono_count == 0) {
            return true;
        }

        if (static_cast<int>(info.sample_rate) == output_rate_) {
            return AppendToBlock(mono, mono_count);
        }
        if (!EnsureResampler(static_cast<int>(info.sample_rate))) {
            return false;
        }
        uint32_t max_out = 0;
        esp_ae_rate_cvt_get_max_out_sample_num(resampler_, static_cast<uint32_t>(mono_count),
                                               &max_out);
        if (max_out == 0) {
            return true;
        }
        resampled_buf_.resize(max_out);
        uint32_t out_samples = max_out;
        const auto in_ptr = reinterpret_cast<esp_ae_sample_t>(const_cast<int16_t*>(mono));
        auto out_ptr = reinterpret_cast<esp_ae_sample_t>(resampled_buf_.data());
        if (esp_ae_rate_cvt_process(resampler_, in_ptr, static_cast<uint32_t>(mono_count), out_ptr,
                                    &out_samples) != ESP_AE_ERR_OK) {
            ESP_LOGE(TAG, "Resample failed");
            return false;
        }
        return AppendToBlock(resampled_buf_.data(), out_samples);
    }

    bool AppendToBlock(const int16_t* samples, size_t count) {
        if (count == 0) {
            return true;
        }
        block_.insert(block_.end(), samples, samples + count);
        if (block_.size() < block_target_) {
            return true;
        }
        return PushBlock();
    }

    bool PushBlock() {
        if (block_.empty()) {
            return true;
        }
        if (is_cancelled_()) {
            return false;
        }
        const uint32_t position_ms =
            static_cast<uint32_t>((pushed_samples_ * 1000ULL) / static_cast<uint64_t>(output_rate_));
        pushed_samples_ += block_.size();

        std::vector<int16_t> pcm;
        pcm.swap(block_);
        block_.reserve(block_target_ + 2048);
        if (!audio_service_.PushPcmToPlaybackQueue(std::move(pcm), playback_id_, position_ms, true)) {
            return false;
        }
        if (!pushed_any_) {
            pushed_any_ = true;
            if (on_started_) {
                on_started_();
            }
        }
        return true;
    }
};

}  // namespace

MusicPlayer::MusicPlayer(AudioService& audio_service) : audio_service_(audio_service) {}

MusicPlayer::~MusicPlayer() { Stop(); }

bool MusicPlayer::Start(std::string keyword, uint32_t playback_id, TextCallback text_callback,
                        FinishedCallback finished_callback) {
    if (playback_id == 0 || keyword.empty() || keyword.size() > 128) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_ || worker_running_) {
            return false;
        }
        keyword_ = std::move(keyword);
        lyrics_.clear();
        displayed_text_.clear();
        text_callback_ = std::move(text_callback);
        finished_callback_ = std::move(finished_callback);
        playback_id_ = playback_id;
        last_playback_position_ms_ = 0;
        next_lyric_index_ = 0;
        active_ = true;
        worker_running_ = true;
        cancelled_ = false;
        http_finished_ = false;
        playback_drained_ = false;
        stream_started_ = false;
        completion_reported_ = false;
    }

    BaseType_t created =
        xTaskCreate(WorkerEntry, "music_player", kMusicTaskStackSize, this, kMusicTaskPriority,
                    &task_handle_);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create music task");
        std::lock_guard<std::mutex> lock(mutex_);
        active_ = false;
        worker_running_ = false;
        cancelled_ = true;
        task_handle_ = nullptr;
        return false;
    }
    return true;
}

void MusicPlayer::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    active_ = false;
    lyrics_.clear();
    text_callback_ = nullptr;
    finished_callback_ = nullptr;
}

bool MusicPlayer::IsActive(uint32_t playback_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_ && (playback_id == 0 || playback_id == playback_id_);
}

bool MusicPlayer::IsBusy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_ || worker_running_;
}

bool MusicPlayer::IsCancelled(uint32_t playback_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelled_ || !active_ || playback_id != playback_id_;
}

void MusicPlayer::SetLyrics(std::vector<MusicLyricLine> lyrics) {
    std::stable_sort(lyrics.begin(), lyrics.end(),
                     [](const MusicLyricLine& a, const MusicLyricLine& b) {
                         return a.start_ms < b.start_ms;
                     });
    std::lock_guard<std::mutex> lock(mutex_);
    lyrics_ = std::move(lyrics);
    next_lyric_index_ = 0;
}

bool MusicPlayer::EmitText(uint32_t playback_id, const std::string& text) {
    TextCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancelled_ || !active_ || playback_id != playback_id_) {
            return false;
        }
        displayed_text_ = text;
        callback = text_callback_;
    }
    ESP_LOGI(TAG, "Display: %s", text.c_str());
    if (callback) {
        callback(playback_id, text);
    }
    return true;
}

void MusicPlayer::OnPlaybackProgress(uint32_t playback_id, uint32_t media_position_ms) {
    TextCallback callback;
    std::string text;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || playback_id != playback_id_) {
            return;
        }
        last_playback_position_ms_ = media_position_ms;
        while (next_lyric_index_ < lyrics_.size() &&
               lyrics_[next_lyric_index_].start_ms <= media_position_ms) {
            text = lyrics_[next_lyric_index_].text;
            ++next_lyric_index_;
        }
        if (text.empty() || text == displayed_text_) {
            return;
        }
        displayed_text_ = text;
        callback = text_callback_;
    }
    ESP_LOGI(TAG, "Display: %s", text.c_str());
    if (callback) {
        callback(playback_id, text);
    }
}

MusicPlayer::FinishedCallback MusicPlayer::CompleteLocked(uint32_t& playback_id) {
    if (completion_reported_ || !active_) {
        return nullptr;
    }
    completion_reported_ = true;
    active_ = false;
    playback_id = playback_id_;
    return finished_callback_;
}

void MusicPlayer::OnPlaybackDrained() {
    FinishedCallback callback;
    uint32_t playback_id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || !audio_service_.IsPlaybackIdle()) {
            return;
        }
        playback_drained_ = true;
        if (http_finished_) {
            callback = CompleteLocked(playback_id);
        } else if (stream_started_) {
            ESP_LOGW(TAG, "Music playback underrun at %lu ms",
                     static_cast<unsigned long>(last_playback_position_ms_));
        }
    }
    if (callback) {
        callback(playback_id, true);
    }
}

void MusicPlayer::WorkerEntry(void* arg) {
    auto* player = static_cast<MusicPlayer*>(arg);
    player->WorkerTask();
    vTaskDelete(nullptr);
}

void MusicPlayer::WorkerTask() {
    std::string keyword;
    uint32_t playback_id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        keyword = keyword_;
        playback_id = playback_id_;
    }

    bool stream_ok = false;
    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(0) : nullptr;
    if (http) {
        EmitText(playback_id, "正在搜索: " + keyword);

        std::vector<TrackInfo> tracks;
        if (SearchTracksWithFallback(*http, keyword, tracks)) {
            TrackInfo selected;
            std::vector<MusicLyricLine> lyrics;
            bool have_lyrics = false;
            const size_t candidate_count = std::min(tracks.size(), kMaxLyricCandidates);
            for (size_t i = 0; i < candidate_count && !IsCancelled(playback_id); ++i) {
                std::vector<MusicLyricLine> candidate_lyrics;
                if (FetchLyrics(*http, tracks[i], candidate_lyrics)) {
                    selected = tracks[i];
                    lyrics = std::move(candidate_lyrics);
                    have_lyrics = true;
                    break;
                }
            }
            if (!have_lyrics) {
                selected = tracks[0];
            }
            SetLyrics(std::move(lyrics));

            auto show_title = [this, playback_id, &keyword](const TrackInfo& track) -> bool {
                std::string title = track.name.empty() ? keyword : track.name;
                if (!track.artist.empty()) {
                    title += " - " + track.artist;
                }
                return EmitText(playback_id, title);
            };
            show_title(selected);

            std::string audio_url;
            bool resolved = false;
            if (!IsCancelled(playback_id)) {
                resolved = ResolveAudioUrl(*http, selected, audio_url);
                if (!resolved && !IsCancelled(playback_id)) {
                    // The service occasionally answers with a transient "cannot respond"
                    // error; retry the same song once before falling back to another result.
                    vTaskDelay(pdMS_TO_TICKS(500));
                    resolved = ResolveAudioUrl(*http, selected, audio_url);
                }
            }
            if (!resolved) {
                for (size_t i = 0; i < candidate_count && !resolved && !IsCancelled(playback_id);
                     ++i) {
                    if (tracks[i].media_id == selected.media_id) {
                        continue;
                    }
                    if (ResolveAudioUrl(*http, tracks[i], audio_url)) {
                        selected = tracks[i];
                        resolved = true;
                        std::vector<MusicLyricLine> fallback_lyrics;
                        if (FetchLyrics(*http, selected, fallback_lyrics)) {
                            SetLyrics(std::move(fallback_lyrics));
                        } else {
                            SetLyrics({});
                        }
                        show_title(selected);
                    }
                }
            }

            if (resolved) {
                ESP_LOGI(TAG, "Playing %s - %s", selected.name.c_str(), selected.artist.c_str());
                stream_ok = StreamAudio(audio_url, playback_id);
            } else {
                ESP_LOGE(TAG, "Failed to resolve audio url for '%s'", keyword.c_str());
            }
        } else {
            ESP_LOGW(TAG, "No playable track found for '%s'", keyword.c_str());
        }
        http->Close();
        http.reset();
    }

    FinishedCallback callback;
    uint32_t completed_id = 0;
    bool report_success = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        worker_running_ = false;
        task_handle_ = nullptr;
        if (!cancelled_ && active_ && playback_id == playback_id_) {
            if (!stream_ok) {
                callback = CompleteLocked(completed_id);
            } else {
                http_finished_ = true;
                if (playback_drained_ && audio_service_.IsPlaybackIdle()) {
                    callback = CompleteLocked(completed_id);
                    report_success = true;
                }
            }
        }
    }
    if (callback) {
        callback(completed_id, report_success);
    }
}

bool MusicPlayer::StreamAudio(const std::string& url, uint32_t playback_id) {
    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(0) : nullptr;
    if (!http) {
        return false;
    }
    http->SetTimeout(kStreamTimeoutMs);
    http->SetHeader("Accept", "*/*");
    http->SetHeader("Accept-Encoding", "identity");
    auto opened = http->Open("GET", url);
    if (!opened) {
        ESP_LOGE(TAG, "Failed to open audio stream: %s", opened.error().ToString().c_str());
        http->Close();
        return false;
    }
    auto status = http->GetStatusCode();
    if (!status || *status < 200 || *status >= 300) {
        ESP_LOGE(TAG, "Audio stream returned status %d",
                 status ? *status : -1);
        http->Close();
        return false;
    }

    std::vector<uint8_t> chunk(kStreamReadBufferSize);
    std::vector<uint8_t> probe;
    probe.reserve(4096);
    size_t skip = 0;
    MusicFormat format = MusicFormat::kUnknown;
    bool eof = false;
    bool read_error = false;

    while (format == MusicFormat::kUnknown && !IsCancelled(playback_id)) {
        auto n = http->Read(reinterpret_cast<char*>(chunk.data()), chunk.size());
        if (!n) {
            ESP_LOGE(TAG, "Audio stream read failed: %s", n.error().ToString().c_str());
            read_error = true;
            break;
        }
        if (*n == 0) {
            eof = true;
            break;
        }
        probe.insert(probe.end(), chunk.data(), chunk.data() + *n);
        if (!ClassifyStream(probe, format, skip) && probe.size() >= kMaxProbeBytes) {
            ESP_LOGW(TAG, "Could not identify stream format within %u bytes, assuming MP3",
                     (unsigned)kMaxProbeBytes);
            format = MusicFormat::kMp3;
            skip = 0;
        }
    }

    bool ok = false;
    if (format != MusicFormat::kUnknown && !eof && !read_error && !IsCancelled(playback_id)) {
        int output_rate = kFallbackOutputRate;
        if (auto* codec = Board::GetInstance().GetAudioCodec()) {
            if (codec->output_sample_rate() > 0) {
                output_rate = codec->output_sample_rate();
            }
        }
        MusicStreamDecoder decoder(
            audio_service_, playback_id, output_rate,
            [this, playback_id]() { return IsCancelled(playback_id); },
            [this]() {
                std::lock_guard<std::mutex> lock(mutex_);
                stream_started_ = true;
            });
        if (decoder.Open(format == MusicFormat::kAac)) {
            bool failed = false;
            if (probe.size() > skip) {
                if (!decoder.Feed(probe.data() + skip, probe.size() - skip, false)) {
                    failed = true;
                }
            }
            {
                std::vector<uint8_t>().swap(probe);
            }
            while (!failed && !IsCancelled(playback_id)) {
                auto n = http->Read(reinterpret_cast<char*>(chunk.data()), chunk.size());
                if (!n) {
                    ESP_LOGE(TAG, "Audio stream read failed: %s", n.error().ToString().c_str());
                    failed = true;
                    break;
                }
                if (*n == 0) {
                    break;
                }
                if (!decoder.Feed(chunk.data(), *n, false)) {
                    failed = true;
                }
            }
            if (!failed && !IsCancelled(playback_id)) {
                // MP3/AAC frames are self-contained, so the decoder needs no end-of-stream
                // flush; only the partially filled PCM block has to be pushed.
                if (decoder.Flush() && decoder.HasOutput()) {
                    ok = true;
                }
            }
        }
    }
    http->Close();
    return ok;
}

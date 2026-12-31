#ifndef MUSIC_PLAYER_H_
#define MUSIC_PLAYER_H_

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "audio_service.h"

struct MusicLyricLine {
    uint32_t start_ms = 0;
    std::string text;
};

class MusicPlayer {
public:
    using TextCallback = std::function<void(uint32_t playback_id, const std::string& text)>;
    using FinishedCallback = std::function<void(uint32_t playback_id, bool success)>;

    explicit MusicPlayer(AudioService& audio_service);
    ~MusicPlayer();

    bool Start(std::string keyword, uint32_t playback_id, TextCallback text_callback,
               FinishedCallback finished_callback);
    void Stop();
    void OnPlaybackProgress(uint32_t playback_id, uint32_t media_position_ms);
    void OnPlaybackDrained();
    bool IsActive(uint32_t playback_id = 0) const;
    bool IsBusy() const;

private:
    AudioService& audio_service_;
    mutable std::mutex mutex_;
    std::string keyword_;
    std::vector<MusicLyricLine> lyrics_;
    std::string displayed_text_;
    TextCallback text_callback_;
    FinishedCallback finished_callback_;
    TaskHandle_t task_handle_ = nullptr;
    uint32_t playback_id_ = 0;
    uint32_t last_playback_position_ms_ = 0;
    size_t next_lyric_index_ = 0;
    bool active_ = false;
    bool worker_running_ = false;
    bool cancelled_ = false;
    bool http_finished_ = false;
    bool playback_drained_ = false;
    bool stream_started_ = false;
    bool completion_reported_ = false;

    static void WorkerEntry(void* arg);
    void WorkerTask();
    bool StreamAudio(const std::string& url, uint32_t playback_id);
    void SetLyrics(std::vector<MusicLyricLine> lyrics);
    bool IsCancelled(uint32_t playback_id) const;
    bool EmitText(uint32_t playback_id, const std::string& text);
    FinishedCallback CompleteLocked(uint32_t& playback_id);
};

#endif  // MUSIC_PLAYER_H_

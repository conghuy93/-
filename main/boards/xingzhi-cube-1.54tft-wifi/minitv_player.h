#ifndef _MINITV_PLAYER_H_
#define _MINITV_PLAYER_H_

#include <string>
#include <vector>
#include <functional>
#include <cstdio>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <esp_lcd_panel_ops.h>
#include <esp_ae_rate_cvt.h>

class AudioCodec;

enum class MiniTvState {
    STOPPED,
    PLAYING,
    PAUSED
};

enum class MiniTvRepeatMode {
    OFF = 0,
    REPEAT_ONE = 1,
    REPEAT_ALL = 2
};

class MiniTvPlayer {
public:
    MiniTvPlayer(esp_lcd_panel_handle_t panel, AudioCodec* codec,
                 int display_width, int display_height);
    ~MiniTvPlayer();

    // Playback control
    bool Play(const std::string& mjpeg_path, const std::string& audio_path = "");
    void Pause();
    void Resume();
    void Stop();
    void Next();
    void Previous();

    // Playlist management - add pairs of (mjpeg, audio)
    void AddToPlaylist(const std::string& mjpeg_path, const std::string& audio_path);
    void ClearPlaylist();
    int ScanDirectory(const std::string& path);  // Auto-find .mjpeg + .aac/.mp3 pairs

    // State
    MiniTvState GetState() const { return state_; }
    int GetCurrentIndex() const { return current_index_; }
    int GetPlaylistSize() const { return playlist_.size(); }
    const std::string& GetCurrentVideo() const { return current_video_; }
    std::string GetVideoName(int index) const {
        if (index < 0 || index >= (int)playlist_.size()) return "";
        const auto& path = playlist_[index].mjpeg_path;
        size_t pos = path.find_last_of('/');
        return (pos != std::string::npos) ? path.substr(pos + 1) : path;
    }
    bool PlayAt(int index) {
        if (index < 0 || index >= (int)playlist_.size()) return false;
        current_index_ = index;
        Stop();
        return Play(playlist_[index].mjpeg_path, playlist_[index].audio_path);
    }

    // Settings
    void SetRepeatMode(MiniTvRepeatMode mode) { repeat_mode_ = mode; }
    MiniTvRepeatMode GetRepeatMode() const { return repeat_mode_; }
    void SetTargetFps(int fps) { target_fps_ = fps; }

    // Callbacks
    void OnTrackChanged(std::function<void(const std::string&)> cb) { on_track_changed_ = cb; }
    void OnPlaybackFinished(std::function<void()> cb) { on_playback_finished_ = cb; }
    void OnError(std::function<void(const std::string&)> cb) { on_error_ = cb; }
    void OnDisplayAcquire(std::function<void()> cb) { on_display_acquire_ = cb; }
    void OnDisplayRelease(std::function<void()> cb) { on_display_release_ = cb; }

private:
    struct PlaylistEntry {
        std::string mjpeg_path;
        std::string audio_path;
    };

    esp_lcd_panel_handle_t panel_;
    AudioCodec* codec_;
    int display_width_;
    int display_height_;

    MiniTvState state_ = MiniTvState::STOPPED;
    MiniTvRepeatMode repeat_mode_ = MiniTvRepeatMode::REPEAT_ALL;
    int target_fps_ = 15;

    std::vector<PlaylistEntry> playlist_;
    std::string current_video_;
    int current_index_ = -1;

    // Video task
    TaskHandle_t video_task_ = nullptr;
    void* video_task_buffer_ = nullptr;   // StaticTask_t*
    void* video_stack_buffer_ = nullptr;  // StackType_t*

    // Audio task
    TaskHandle_t audio_task_ = nullptr;
    void* audio_task_buffer_ = nullptr;
    void* audio_stack_buffer_ = nullptr;

    // Control flags
    volatile bool stop_requested_ = false;
    volatile bool pause_requested_ = false;
    volatile bool video_done_ = true;
    volatile bool audio_done_ = true;
    SemaphoreHandle_t mutex_ = nullptr;

    // Audio resampler
    esp_ae_rate_cvt_handle_t resampler_ = nullptr;
    int resampler_src_rate_ = 0;

    // Audio-video sync (esp32-tv approach: video locked to audio time)
    volatile int64_t audio_time_ms_ = 0;
    volatile bool has_audio_ = false;

    // Stats
    int total_frames_ = 0;
    int skipped_frames_ = 0;
    unsigned long total_decode_ms_ = 0;
    unsigned long total_draw_ms_ = 0;

    // Callbacks
    std::function<void(const std::string&)> on_track_changed_;
    std::function<void()> on_playback_finished_;
    std::function<void(const std::string&)> on_error_;
    std::function<void()> on_display_acquire_;
    std::function<void()> on_display_release_;

    // Internal
    void PlayCurrent();
    void CleanupTasks();
    std::string FindAudioForVideo(const std::string& mjpeg_path);

    static void VideoTask(void* param);
    static void AudioTask(void* param);
    static void AutoNextTask(void* param);
};

#endif // _MINITV_PLAYER_H_

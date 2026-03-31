#include "minitv_player.h"

#include <cstring>
#include <cmath>
#include <algorithm>
#include <dirent.h>
#include <sys/stat.h>

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>

// JPEG decoder
#include <esp_jpeg_dec.h>

// MP3 decoder (MINIMP3_IMPLEMENTATION is in mp3_player.cc)
#include "minimp3.h"

// AAC decoder
#include <esp_audio_simple_dec.h>
#include <esp_aac_dec.h>

#include "../../audio/audio_codec.h"
#include "robot_control.h"

static const char* TAG = "MiniTV";

// Buffer sizes
#define MJPEG_READ_BUF_SIZE   (4 * 1024)  // 4KB — smaller to reduce SD DMA bounce buffer pressure
#define MJPEG_FRAME_BUF_SIZE  (64 * 1024)  // 64KB — JPEG frames can be 5-50KB+
#define VIDEO_TASK_STACK_SIZE 8192
#define AUDIO_TASK_STACK_SIZE (16 * 1024)  // AAC decoder needs more stack than MP3
#define MP3_INPUT_BUF_SIZE    (16 * 1024)
#define MP3_PCM_BUF_SIZE      (MINIMP3_MAX_SAMPLES_PER_FRAME)

// ─── Constructor / Destructor ──────────────────────────────────

MiniTvPlayer::MiniTvPlayer(esp_lcd_panel_handle_t panel, AudioCodec* codec,
                           int display_width, int display_height)
    : panel_(panel), codec_(codec),
      display_width_(display_width), display_height_(display_height)
{
    mutex_ = xSemaphoreCreateMutex();
    // Register AAC decoder (safe to call multiple times)
    esp_aac_dec_register();
}

MiniTvPlayer::~MiniTvPlayer()
{
    Stop();
    if (mutex_) vSemaphoreDelete(mutex_);
}

// ─── Playback Control ──────────────────────────────────────────

bool MiniTvPlayer::Play(const std::string& mjpeg_path, const std::string& audio_path)
{
    Stop();

    xSemaphoreTake(mutex_, portMAX_DELAY);

    // If paths provided, set as single entry
    if (!mjpeg_path.empty()) {
        current_index_ = -1;
        // Find in playlist or add
        bool found = false;
        for (int i = 0; i < (int)playlist_.size(); i++) {
            if (playlist_[i].mjpeg_path == mjpeg_path) {
                current_index_ = i;
                found = true;
                break;
            }
        }
        if (!found) {
            std::string ap = audio_path;
            if (ap.empty()) ap = FindAudioForVideo(mjpeg_path);
            playlist_.push_back({mjpeg_path, ap});
            current_index_ = playlist_.size() - 1;
        }
    } else if (!playlist_.empty()) {
        current_index_ = 0;
    } else {
        xSemaphoreGive(mutex_);
        return false;
    }

    xSemaphoreGive(mutex_);

    PlayCurrent();
    return true;
}

void MiniTvPlayer::Pause()
{
    if (state_ == MiniTvState::PLAYING) {
        pause_requested_ = true;
        state_ = MiniTvState::PAUSED;
        ESP_LOGI(TAG, "Paused");
    }
}

void MiniTvPlayer::Resume()
{
    if (state_ == MiniTvState::PAUSED) {
        pause_requested_ = false;
        state_ = MiniTvState::PLAYING;
        ESP_LOGI(TAG, "Resumed");
    }
}

void MiniTvPlayer::Stop()
{
    if (state_ == MiniTvState::STOPPED) return;

    ESP_LOGI(TAG, "Stopping...");
    stop_requested_ = true;
    pause_requested_ = false;

    // Wait for tasks to signal done via flags
    int timeout = 50; // 5 seconds max
    while ((!video_done_ || !audio_done_) && timeout-- > 0) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    // Extra delay to ensure vTaskDelete has fully processed
    vTaskDelay(pdMS_TO_TICKS(100));

    CleanupTasks();
    state_ = MiniTvState::STOPPED;
    stop_requested_ = false;
    ESP_LOGI(TAG, "Stopped");
}

void MiniTvPlayer::Next()
{
    xSemaphoreTake(mutex_, portMAX_DELAY);
    if (playlist_.empty()) {
        xSemaphoreGive(mutex_);
        return;
    }
    current_index_ = (current_index_ + 1) % playlist_.size();
    xSemaphoreGive(mutex_);
    
    Stop();
    PlayCurrent();
}

void MiniTvPlayer::Previous()
{
    xSemaphoreTake(mutex_, portMAX_DELAY);
    if (playlist_.empty()) {
        xSemaphoreGive(mutex_);
        return;
    }
    current_index_ = (current_index_ - 1 + playlist_.size()) % playlist_.size();
    xSemaphoreGive(mutex_);
    
    Stop();
    PlayCurrent();
}

// ─── Playlist Management ──────────────────────────────────────

void MiniTvPlayer::AddToPlaylist(const std::string& mjpeg_path, const std::string& audio_path)
{
    xSemaphoreTake(mutex_, portMAX_DELAY);
    std::string ap = audio_path;
    if (ap.empty()) ap = FindAudioForVideo(mjpeg_path);
    playlist_.push_back({mjpeg_path, ap});
    xSemaphoreGive(mutex_);
}

void MiniTvPlayer::ClearPlaylist()
{
    Stop();
    xSemaphoreTake(mutex_, portMAX_DELAY);
    playlist_.clear();
    current_index_ = -1;
    xSemaphoreGive(mutex_);
}

int MiniTvPlayer::ScanDirectory(const std::string& path)
{
    DIR* dir = opendir(path.c_str());
    if (!dir) {
        ESP_LOGW(TAG, "Cannot open directory: %s", path.c_str());
        return 0;
    }

    std::vector<std::string> mjpeg_files;
    std::vector<std::string> subdirs;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string name = entry->d_name;
        if (name == "." || name == "..") continue;

        std::string full_path = path + "/" + name;

        // Check if it's a directory for recursive scan
        struct stat st;
        if (stat(full_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            subdirs.push_back(full_path);
            continue;
        }

        // Check for .mjpeg or .mjpg extension
        std::string lower_name = name;
        std::transform(lower_name.begin(), lower_name.end(), lower_name.begin(), ::tolower);
        if (lower_name.length() > 6 && lower_name.substr(lower_name.length() - 6) == ".mjpeg") {
            mjpeg_files.push_back(full_path);
        } else if (lower_name.length() > 5 && lower_name.substr(lower_name.length() - 5) == ".mjpg") {
            mjpeg_files.push_back(full_path);
        }
    }
    closedir(dir);

    // Sort alphabetically
    std::sort(mjpeg_files.begin(), mjpeg_files.end());

    int count = 0;
    for (const auto& mjpeg : mjpeg_files) {
        std::string audio = FindAudioForVideo(mjpeg);
        AddToPlaylist(mjpeg, audio);
        count++;
        ESP_LOGI(TAG, "Found: %s + %s", mjpeg.c_str(), audio.empty() ? "(no audio)" : audio.c_str());
    }

    // Recursively scan subdirectories
    for (const auto& subdir : subdirs) {
        count += ScanDirectory(subdir);
    }

    ESP_LOGI(TAG, "Scanned %s: %d video(s) found", path.c_str(), count);
    return count;
}

// ─── Internal: Find matching audio file ───────────────────────

std::string MiniTvPlayer::FindAudioForVideo(const std::string& mjpeg_path)
{
    // Given "/sdcard/video.mjpeg", look for:
    // 1. /sdcard/video.aac
    // 2. /sdcard/video.mp3
    // 3. /sdcard/44100.aac
    // 4. /sdcard/44100.mp3
    
    std::string base = mjpeg_path;
    size_t dot = base.rfind('.');
    if (dot != std::string::npos) {
        base = base.substr(0, dot);
    }

    // Try matching name first
    const char* exts[] = {".aac", ".mp3"};
    for (const char* ext : exts) {
        std::string path = base + ext;
        struct stat st;
        if (stat(path.c_str(), &st) == 0) {
            return path;
        }
    }

    // Try standard names in same directory
    size_t slash = mjpeg_path.rfind('/');
    std::string dir = (slash != std::string::npos) ? mjpeg_path.substr(0, slash) : ".";
    
    const char* common_names[] = {"44100.aac", "44100.mp3", "audio.aac", "audio.mp3"};
    for (const char* name : common_names) {
        std::string path = dir + "/" + name;
        struct stat st;
        if (stat(path.c_str(), &st) == 0) {
            return path;
        }
    }

    return "";
}

// ─── Internal: Play current entry ──────────────────────────────

void MiniTvPlayer::PlayCurrent()
{
    if (current_index_ < 0 || current_index_ >= (int)playlist_.size()) return;

    const auto& entry = playlist_[current_index_];
    current_video_ = entry.mjpeg_path;
    stop_requested_ = false;
    pause_requested_ = false;
    video_done_ = false;
    audio_done_ = true;  // Will be set to false if audio task is created
    audio_time_ms_ = 0;
    has_audio_ = !entry.audio_path.empty();
    total_frames_ = 0;
    skipped_frames_ = 0;
    total_decode_ms_ = 0;
    total_draw_ms_ = 0;

    ESP_LOGI(TAG, "Playing [%d/%d]: %s", current_index_ + 1, (int)playlist_.size(),
             entry.mjpeg_path.c_str());

    if (on_track_changed_) on_track_changed_(entry.mjpeg_path);

    state_ = MiniTvState::PLAYING;

    // Create video task — stack in PSRAM, TCB must be in internal RAM
    video_stack_buffer_ = heap_caps_malloc(VIDEO_TASK_STACK_SIZE, MALLOC_CAP_SPIRAM);
    video_task_buffer_ = heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (video_stack_buffer_ && video_task_buffer_) {
        video_task_ = xTaskCreateStaticPinnedToCore(
            VideoTask, "minitv_video", VIDEO_TASK_STACK_SIZE,
            this, 3, (StackType_t*)video_stack_buffer_,
            (StaticTask_t*)video_task_buffer_, 1);
    } else {
        ESP_LOGE(TAG, "Failed to allocate video task memory");
        video_done_ = true;
        if (video_stack_buffer_) { heap_caps_free(video_stack_buffer_); video_stack_buffer_ = nullptr; }
        if (video_task_buffer_)  { heap_caps_free(video_task_buffer_);  video_task_buffer_ = nullptr; }
        state_ = MiniTvState::STOPPED;
        return;
    }

    // Create audio task — stack in PSRAM, TCB must be in internal RAM
    if (!entry.audio_path.empty()) {
        audio_done_ = false;
        audio_stack_buffer_ = heap_caps_malloc(AUDIO_TASK_STACK_SIZE, MALLOC_CAP_SPIRAM);
        audio_task_buffer_ = heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (audio_stack_buffer_ && audio_task_buffer_) {
            audio_task_ = xTaskCreateStaticPinnedToCore(
                AudioTask, "minitv_audio", AUDIO_TASK_STACK_SIZE,
                this, 5, (StackType_t*)audio_stack_buffer_,
                (StaticTask_t*)audio_task_buffer_, 0);
        } else {
            ESP_LOGW(TAG, "Failed to allocate audio task memory, playing without audio");
            audio_done_ = true;
            if (audio_stack_buffer_) { heap_caps_free(audio_stack_buffer_); audio_stack_buffer_ = nullptr; }
            if (audio_task_buffer_)  { heap_caps_free(audio_task_buffer_);  audio_task_buffer_ = nullptr; }
        }
    }
}

// ─── Cleanup ──────────────────────────────────────────────────

void MiniTvPlayer::CleanupTasks()
{
    // Tasks delete themselves via vTaskDelete(nullptr).
    // We only free the statically-allocated buffers here.
    video_task_ = nullptr;
    if (video_stack_buffer_) { heap_caps_free(video_stack_buffer_); video_stack_buffer_ = nullptr; }
    if (video_task_buffer_)  { heap_caps_free(video_task_buffer_);  video_task_buffer_ = nullptr; }

    audio_task_ = nullptr;
    if (audio_stack_buffer_) { heap_caps_free(audio_stack_buffer_); audio_stack_buffer_ = nullptr; }
    if (audio_task_buffer_)  { heap_caps_free(audio_task_buffer_);  audio_task_buffer_ = nullptr; }

    if (resampler_) {
        esp_ae_rate_cvt_close(resampler_);
        resampler_ = nullptr;
        resampler_src_rate_ = 0;
    }
}

// ─── MJPEG Parsing Helpers ─────────────────────────────────────

// Find JPEG SOI marker (0xFF 0xD8) in buffer
static int find_soi(const uint8_t* buf, int len)
{
    for (int i = 0; i < len - 1; i++) {
        if (buf[i] == 0xFF && buf[i + 1] == 0xD8) return i;
    }
    return -1;
}

// Find JPEG EOI marker (0xFF 0xD9) in buffer
static int find_eoi(const uint8_t* buf, int len)
{
    for (int i = 0; i < len - 1; i++) {
        if (buf[i] == 0xFF && buf[i + 1] == 0xD9) return i + 2; // include EOI
    }
    return -1;
}

// ─── Video Task ───────────────────────────────────────────────

void MiniTvPlayer::VideoTask(void* param)
{
    MiniTvPlayer* self = (MiniTvPlayer*)param;

    // Acquire display (pause LVGL rendering)
    if (self->on_display_acquire_) self->on_display_acquire_();
    // Wait for any pending LVGL SPI color transactions to drain
    vTaskDelay(pdMS_TO_TICKS(50));
    
    FILE* fp = fopen(self->current_video_.c_str(), "rb");
    if (!fp) {
        ESP_LOGE(TAG, "Cannot open video: %s", self->current_video_.c_str());
        if (self->on_error_) self->on_error_("Cannot open video file");
        if (self->on_display_release_) self->on_display_release_();
        self->video_done_ = true;
        vTaskDelete(nullptr);
        return;
    }

    // Allocate buffers from PSRAM
    uint8_t* read_buf = (uint8_t*)heap_caps_malloc(MJPEG_READ_BUF_SIZE, MALLOC_CAP_SPIRAM);
    uint8_t* frame_buf = (uint8_t*)heap_caps_malloc(MJPEG_FRAME_BUF_SIZE, MALLOC_CAP_SPIRAM);
    // Decoded RGB565 frame — in PSRAM (large)
    uint16_t* output_buf = (uint16_t*)heap_caps_aligned_alloc(16, 
        self->display_width_ * self->display_height_ * 2, MALLOC_CAP_SPIRAM);
    // DMA-capable line buffer in internal RAM for SPI transfer (avoids bounce buffer alloc)
    // Use 4 rows to save ~3KB of precious internal DMA RAM for SD card bounce buffers
    const int DMA_LINE_ROWS = 4;
    size_t dma_buf_size = self->display_width_ * DMA_LINE_ROWS * sizeof(uint16_t);
    uint16_t* dma_buf = (uint16_t*)heap_caps_malloc(dma_buf_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);

    if (!read_buf || !frame_buf || !output_buf || !dma_buf) {
        ESP_LOGE(TAG, "Failed to allocate video buffers");
        if (self->on_error_) self->on_error_("Video buffer allocation failed");
        if (read_buf) heap_caps_free(read_buf);
        if (frame_buf) heap_caps_free(frame_buf);
        if (output_buf) heap_caps_free(output_buf);
        if (dma_buf) heap_caps_free(dma_buf);
        fclose(fp);
        if (self->on_display_release_) self->on_display_release_();
        self->video_done_ = true;
        vTaskDelete(nullptr);
        return;
    }

    // JPEG decoder config
    jpeg_dec_config_t jpeg_cfg = DEFAULT_JPEG_DEC_CONFIG();
    jpeg_cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    jpeg_cfg.rotate = JPEG_ROTATE_0D;

    int frame_ms = 1000 / self->target_fps_;
    int64_t start_time = esp_timer_get_time() / 1000;
    int frame_count = 0;

    // MJPEG stream reading state
    int buf_len = 0;
    int buf_pos = 0;
    bool eof = false;

    ESP_LOGI(TAG, "Video task started, FPS=%d, frame_ms=%d, has_audio=%d",
             self->target_fps_, frame_ms, self->has_audio_);

    while (!self->stop_requested_) {
        // Handle pause
        while (self->pause_requested_ && !self->stop_requested_) {
            start_time += 50; // Shift timeline forward while paused
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (self->stop_requested_) break;

        // ── Read one JPEG frame from MJPEG stream ──

        // Fill read buffer
        if (buf_pos >= buf_len && !eof) {
            buf_len = fread(read_buf, 1, MJPEG_READ_BUF_SIZE, fp);
            buf_pos = 0;
            if (buf_len == 0) eof = true;
        }

        if (eof && buf_pos >= buf_len) break; // End of file

        // Find SOI (start of image)
        int frame_offset = 0;
        bool found_soi = false;
        
        // Search in current read buffer
        while (!found_soi && !eof) {
            int soi = find_soi(read_buf + buf_pos, buf_len - buf_pos);
            if (soi >= 0) {
                buf_pos += soi;
                found_soi = true;
            } else {
                // Read more data
                buf_len = fread(read_buf, 1, MJPEG_READ_BUF_SIZE, fp);
                buf_pos = 0;
                if (buf_len == 0) { eof = true; break; }
            }
        }
        if (!found_soi) break;

        // Copy from SOI into frame buffer
        frame_offset = 0;
        bool found_eoi = false;
        
        while (!found_eoi && frame_offset < MJPEG_FRAME_BUF_SIZE) {
            int avail = buf_len - buf_pos;
            if (avail <= 0) {
                buf_len = fread(read_buf, 1, MJPEG_READ_BUF_SIZE, fp);
                buf_pos = 0;
                avail = buf_len;
                if (avail == 0) { eof = true; break; }
            }

            // Copy available bytes to frame buffer
            int to_copy = std::min(avail, MJPEG_FRAME_BUF_SIZE - frame_offset);
            memcpy(frame_buf + frame_offset, read_buf + buf_pos, to_copy);

            // Check for EOI in just-copied data (include 1 byte overlap for boundary)
            int search_start = (frame_offset > 0) ? frame_offset - 1 : 0;
            int search_len = (frame_offset + to_copy) - search_start;
            int eoi = find_eoi(frame_buf + search_start, search_len);
            if (eoi >= 0) {
                int eoi_abs = search_start + eoi;
                // How many bytes of to_copy were actually consumed
                int consumed = eoi_abs - frame_offset;
                if (consumed < 0) consumed = 0;
                buf_pos += consumed;
                frame_offset = eoi_abs;
                found_eoi = true;
            } else {
                buf_pos += to_copy;
                frame_offset += to_copy;
            }
        }

        if (!found_eoi || frame_offset < 10) continue;

        // ── Timing: sync to audio or timer ──
        frame_count++;
        self->total_frames_ = frame_count;
        int64_t frame_target_ms = (int64_t)frame_count * frame_ms;

        if (self->has_audio_ && !self->audio_done_) {
            // Audio-driven sync (like esp32-tv): skip if audio hasn't caught up
            int64_t audio_ms = self->audio_time_ms_;
            if (audio_ms < frame_target_ms - frame_ms) {
                // Audio is behind — skip this frame to stay in sync
                self->skipped_frames_++;
                continue;
            }
        } else {
            // Timer-based sync: skip if wall clock is behind
            int64_t now_ms = esp_timer_get_time() / 1000;
            int64_t target_ms = start_time + frame_target_ms;
            if (now_ms > target_ms + frame_ms) {
                self->skipped_frames_++;
                continue;
            }
        }

        // ── Decode JPEG ──
        unsigned long decode_start = (unsigned long)(esp_timer_get_time() / 1000);

        jpeg_dec_handle_t jpeg_dec = nullptr;
        jpeg_error_t jpeg_ret = jpeg_dec_open(&jpeg_cfg, &jpeg_dec);
        if (jpeg_ret != JPEG_ERR_OK) continue;
        
        jpeg_dec_io_t jpeg_io = {};
        jpeg_io.inbuf = frame_buf;
        jpeg_io.inbuf_len = frame_offset;

        jpeg_dec_header_info_t header = {};
        jpeg_ret = jpeg_dec_parse_header(jpeg_dec, &jpeg_io, &header);
        if (jpeg_ret != JPEG_ERR_OK) {
            jpeg_dec_close(jpeg_dec);
            continue;
        }

        jpeg_io.outbuf = (uint8_t*)output_buf;
        jpeg_ret = jpeg_dec_process(jpeg_dec, &jpeg_io);
        jpeg_dec_close(jpeg_dec);

        if (jpeg_ret != JPEG_ERR_OK) continue;

        self->total_decode_ms_ += (unsigned long)(esp_timer_get_time() / 1000) - decode_start;

        // ── Draw to LCD via DMA buffer (PSRAM → internal DMA buf → SPI) ──
        unsigned long draw_start = (unsigned long)(esp_timer_get_time() / 1000);

        int img_w = header.width;
        int img_h = header.height;
        int draw_w = std::min(img_w, self->display_width_);
        int draw_h = std::min(img_h, self->display_height_);
        int x_offset = (self->display_width_ - draw_w) / 2;
        int y_offset = (self->display_height_ - draw_h) / 2;

        // Draw in strips, copying each strip from PSRAM output_buf to DMA-capable dma_buf
        for (int y = 0; y < draw_h; y += DMA_LINE_ROWS) {
            int h = std::min(DMA_LINE_ROWS, draw_h - y);
            // Copy strip pixels from PSRAM to internal DMA buffer
            memcpy(dma_buf, output_buf + y * img_w, draw_w * h * sizeof(uint16_t));
            esp_lcd_panel_draw_bitmap(self->panel_,
                x_offset, y_offset + y,
                x_offset + draw_w, y_offset + y + h,
                dma_buf);
        }

        self->total_draw_ms_ += (unsigned long)(esp_timer_get_time() / 1000) - draw_start;

        // ── Wait for next frame ──
        if (self->has_audio_ && !self->audio_done_) {
            // Audio-driven: wait until audio catches up to frame time
            while (!self->stop_requested_ && !self->pause_requested_ && !self->audio_done_) {
                int64_t audio_ms = self->audio_time_ms_;
                if (audio_ms >= frame_target_ms) break;
                vTaskDelay(pdMS_TO_TICKS(2));
            }
            // If audio died mid-playback, reset start_time for timer-driven fallback
            if (self->audio_done_) {
                ESP_LOGW(TAG, "Audio ended, falling back to timer-driven sync");
                start_time = (esp_timer_get_time() / 1000) - frame_target_ms;
            }
        } else {
            // Timer-driven: wait until wall clock reaches target
            int64_t now_ms = esp_timer_get_time() / 1000;
            int64_t target_ms = start_time + frame_target_ms;
            if (now_ms < target_ms) {
                vTaskDelay(pdMS_TO_TICKS(target_ms - now_ms));
            } else {
                // Always yield at least 1 tick to feed watchdog / let IDLE run
                vTaskDelay(1);
            }
        }
    }

    // Print stats
    int64_t elapsed_ms = (esp_timer_get_time() / 1000) - start_time;
    int played = self->total_frames_ - self->skipped_frames_;
    float actual_fps = (elapsed_ms > 0) ? (1000.0f * played / elapsed_ms) : 0;
    ESP_LOGI(TAG, "Video done: %d frames, %d skipped, %.1f FPS, decode %lums, draw %lums",
             self->total_frames_, self->skipped_frames_, actual_fps,
             self->total_decode_ms_, self->total_draw_ms_);

    // Cleanup
    heap_caps_free(read_buf);
    heap_caps_free(frame_buf);
    heap_caps_free(output_buf);
    heap_caps_free(dma_buf);
    fclose(fp);

    // Release display (resume LVGL rendering)
    if (self->on_display_release_) self->on_display_release_();

    // Determine auto-next before signaling done
    bool needs_auto_next = false;
    if (!self->stop_requested_) {
        if (self->playlist_.size() > 1) {
            if (self->repeat_mode_ == MiniTvRepeatMode::REPEAT_ONE) {
                needs_auto_next = true;
            } else if (self->repeat_mode_ == MiniTvRepeatMode::REPEAT_ALL) {
                self->current_index_ = (self->current_index_ + 1) % self->playlist_.size();
                needs_auto_next = true;
            } else if (self->current_index_ + 1 < (int)self->playlist_.size()) {
                self->current_index_++;
                needs_auto_next = true;
            }
        } else {
            if (self->repeat_mode_ == MiniTvRepeatMode::REPEAT_ONE ||
                self->repeat_mode_ == MiniTvRepeatMode::REPEAT_ALL) {
                needs_auto_next = true;
            }
        }
    }

    // Signal video task is done
    self->video_done_ = true;

    if (needs_auto_next) {
        // Schedule auto-next in a separate task to avoid stack/TCB use-after-free
        xTaskCreateWithCaps(AutoNextTask, "minitv_next", 4096, self, 3, nullptr, MALLOC_CAP_SPIRAM);
    } else if (!self->stop_requested_) {
        self->state_ = MiniTvState::STOPPED;
        if (self->on_playback_finished_) self->on_playback_finished_();
    }

    vTaskDelete(nullptr);
}

// ─── Audio Task (MP3 decoder) ─────────────────────────────────

void MiniTvPlayer::AudioTask(void* param)
{
    MiniTvPlayer* self = (MiniTvPlayer*)param;
    
    std::string audio_path;
    {
        xSemaphoreTake(self->mutex_, portMAX_DELAY);
        if (self->current_index_ >= 0 && self->current_index_ < (int)self->playlist_.size()) {
            audio_path = self->playlist_[self->current_index_].audio_path;
        }
        xSemaphoreGive(self->mutex_);
    }

    if (audio_path.empty()) {
        ESP_LOGI(TAG, "No audio file for this video");
        self->audio_done_ = true;
        vTaskDelete(nullptr);
        return;
    }

    // Determine file type
    bool is_aac = false;
    {
        std::string ext = audio_path.substr(audio_path.length() - 4);
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext == ".aac") {
            is_aac = true;
        }
    }

    FILE* fp = fopen(audio_path.c_str(), "rb");
    if (!fp) {
        ESP_LOGE(TAG, "Cannot open audio: %s", audio_path.c_str());
        self->audio_done_ = true;
        vTaskDelete(nullptr);
        return;
    }

    ESP_LOGI(TAG, "Audio task started (%s): %s", is_aac ? "AAC" : "MP3", audio_path.c_str());

    // Enable audio output (I2S/codec may be disabled)
    self->codec_->EnableOutput(true);

    int target_rate = self->codec_->output_sample_rate();
    int64_t total_output_samples = 0;

    if (is_aac) {
        // ── AAC decoding via esp_audio_simple_dec ──
        esp_audio_simple_dec_cfg_t dec_cfg = {};
        dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
        esp_audio_simple_dec_handle_t decoder = nullptr;
        esp_audio_err_t aerr = esp_audio_simple_dec_open(&dec_cfg, &decoder);
        if (aerr != ESP_AUDIO_ERR_OK || !decoder) {
            ESP_LOGE(TAG, "AAC decoder open failed");
            fclose(fp);
            self->audio_done_ = true;
            vTaskDelete(nullptr);
            return;
        }

        const size_t AAC_INPUT_BUF_SIZE = 4096;
        const size_t AAC_PCM_BUF_SIZE = 4096;
        uint8_t* input_buf = (uint8_t*)heap_caps_malloc(AAC_INPUT_BUF_SIZE, MALLOC_CAP_SPIRAM);
        uint8_t* pcm_buf = (uint8_t*)heap_caps_malloc(AAC_PCM_BUF_SIZE, MALLOC_CAP_SPIRAM);

        if (!input_buf || !pcm_buf) {
            ESP_LOGE(TAG, "AAC buffer alloc failed");
            if (input_buf) heap_caps_free(input_buf);
            if (pcm_buf) heap_caps_free(pcm_buf);
            esp_audio_simple_dec_close(decoder);
            fclose(fp);
            self->audio_done_ = true;
            vTaskDelete(nullptr);
            return;
        }

        size_t input_len = 0;
        bool first_decode = true;

        while (!self->stop_requested_) {
            while (self->pause_requested_ && !self->stop_requested_) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            if (self->stop_requested_) break;

            // Fill input buffer from file
            size_t bytes_to_read = AAC_INPUT_BUF_SIZE - input_len;
            if (bytes_to_read > 0) {
                size_t r = fread(input_buf + input_len, 1, bytes_to_read, fp);
                input_len += r;
            }
            if (input_len == 0) break; // EOF

            // Decode
            esp_audio_simple_dec_raw_t raw = {};
            raw.buffer = input_buf;
            raw.len = input_len;
            raw.eos = false;

            esp_audio_simple_dec_out_t frame = {};
            frame.buffer = pcm_buf;
            frame.len = AAC_PCM_BUF_SIZE;

            aerr = esp_audio_simple_dec_process(decoder, &raw, &frame);

            // Consume input
            if (raw.consumed > 0 && raw.consumed <= input_len) {
                input_len -= raw.consumed;
                if (input_len > 0) memmove(input_buf, input_buf + raw.consumed, input_len);
            }

            if (aerr != ESP_AUDIO_ERR_OK || frame.decoded_size == 0) continue;

            // Get audio info
            esp_audio_simple_dec_info_t ainfo = {};
            esp_audio_simple_dec_get_info(decoder, &ainfo);

            if (first_decode && ainfo.sample_rate > 0) {
                ESP_LOGI(TAG, "AAC: %u Hz, %d ch", (unsigned)ainfo.sample_rate, ainfo.channel);
                first_decode = false;
            }

            int16_t* pcm = (int16_t*)pcm_buf;
            int samples = frame.decoded_size / sizeof(int16_t);

            // Stereo → mono
            int out_samples = samples;
            if (ainfo.channel == 2) {
                out_samples = samples / 2;
                for (int i = 0; i < out_samples; i++) {
                    pcm[i] = (int16_t)((pcm[i * 2] + pcm[i * 2 + 1]) / 2);
                }
            }

            // Resample if needed
            if ((int)ainfo.sample_rate != target_rate && ainfo.sample_rate > 0) {
                if (self->resampler_src_rate_ != (int)ainfo.sample_rate) {
                    if (self->resampler_) {
                        esp_ae_rate_cvt_close(self->resampler_);
                        self->resampler_ = nullptr;
                    }
                    esp_ae_rate_cvt_cfg_t cfg = {};
                    cfg.src_rate = ainfo.sample_rate;
                    cfg.dest_rate = (uint32_t)target_rate;
                    cfg.channel = 1;
                    cfg.bits_per_sample = ESP_AE_BIT16;
                    cfg.complexity = 2;
                    cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
                    if (esp_ae_rate_cvt_open(&cfg, &self->resampler_) == ESP_OK) {
                        self->resampler_src_rate_ = (int)ainfo.sample_rate;
                        ESP_LOGI(TAG, "Resampler: %u -> %d Hz", (unsigned)ainfo.sample_rate, target_rate);
                    }
                }

                if (self->resampler_) {
                    uint32_t max_out = 0;
                    esp_ae_rate_cvt_get_max_out_sample_num(self->resampler_, out_samples, &max_out);
                    std::vector<int16_t> resampled(max_out);
                    uint32_t actual_out = max_out;
                    esp_ae_rate_cvt_process(self->resampler_,
                        (esp_ae_sample_t)pcm, out_samples,
                        (esp_ae_sample_t)resampled.data(), &actual_out);

                    std::vector<int16_t> output(resampled.begin(), resampled.begin() + actual_out);
                    self->codec_->OutputData(output);
                    total_output_samples += actual_out;
                    self->audio_time_ms_ = 1000LL * total_output_samples / target_rate;
                    continue;
                }
            }

            // Compute audio energy for LED visualization
            {
                int64_t sum_sq = 0;
                for (int i = 0; i < out_samples; i++) {
                    int32_t s = pcm[i];
                    sum_sq += s * s;
                }
                float rms = sqrtf((float)sum_sq / out_samples);
                float energy_val = rms / 12000.0f;
                if (energy_val > 1.0f) energy_val = 1.0f;
                ninja_led_set_audio_energy(energy_val);
            }

            // No resampling needed
            std::vector<int16_t> output(pcm, pcm + out_samples);
            self->codec_->OutputData(output);
            total_output_samples += out_samples;
            self->audio_time_ms_ = 1000LL * total_output_samples / target_rate;
        }

        heap_caps_free(input_buf);
        heap_caps_free(pcm_buf);
        esp_audio_simple_dec_close(decoder);
    } else {
        // ── MP3 decoding via minimp3 ──
        uint8_t* input_buf = (uint8_t*)heap_caps_malloc(MP3_INPUT_BUF_SIZE, MALLOC_CAP_SPIRAM);
        int16_t* pcm_buf = (int16_t*)heap_caps_malloc(MP3_PCM_BUF_SIZE * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);

        if (!input_buf || !pcm_buf) {
            ESP_LOGE(TAG, "MP3 buffer alloc failed");
            if (input_buf) heap_caps_free(input_buf);
            if (pcm_buf) heap_caps_free(pcm_buf);
            fclose(fp);
            self->audio_done_ = true;
            vTaskDelete(nullptr);
            return;
        }

        mp3dec_t mp3d;
        mp3dec_init(&mp3d);

        int input_len = 0;
        int input_pos = 0;

        while (!self->stop_requested_) {
            // Handle pause
            while (self->pause_requested_ && !self->stop_requested_) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            if (self->stop_requested_) break;

            // Fill input buffer
            if (input_pos > 0 && input_len > input_pos) {
                memmove(input_buf, input_buf + input_pos, input_len - input_pos);
                input_len -= input_pos;
                input_pos = 0;
            } else if (input_pos > 0) {
                input_len = 0;
                input_pos = 0;
            }

            int bytes_to_read = MP3_INPUT_BUF_SIZE - input_len;
            if (bytes_to_read > 0) {
                int r = fread(input_buf + input_len, 1, bytes_to_read, fp);
                input_len += r;
            }

            if (input_len == 0) break; // EOF

            // Decode one MP3 frame
            mp3dec_frame_info_t info;
            int samples = mp3dec_decode_frame(&mp3d, input_buf + input_pos,
                                              input_len - input_pos, pcm_buf, &info);

            if (info.frame_bytes > 0) {
                input_pos += info.frame_bytes;
            } else {
                input_pos++;
                continue;
            }

            if (samples <= 0) continue;

            // Convert stereo to mono if needed
            int mono_samples = samples;
            std::vector<int16_t> mono_buf;
            int16_t* mono_data = pcm_buf;

            if (info.channels == 2) {
                mono_buf.resize(samples);
                for (int i = 0; i < samples; i++) {
                    mono_buf[i] = (int16_t)(((int32_t)pcm_buf[i * 2] + pcm_buf[i * 2 + 1]) / 2);
                }
                mono_data = mono_buf.data();
                mono_samples = samples;
            }

            // Resample if needed
            if (info.hz != target_rate && info.hz > 0) {
                if (self->resampler_src_rate_ != info.hz) {
                    if (self->resampler_) {
                        esp_ae_rate_cvt_close(self->resampler_);
                        self->resampler_ = nullptr;
                    }
                    esp_ae_rate_cvt_cfg_t cfg = {};
                    cfg.src_rate = (uint32_t)info.hz;
                    cfg.dest_rate = (uint32_t)target_rate;
                    cfg.channel = 1;
                    cfg.bits_per_sample = ESP_AE_BIT16;
                    cfg.complexity = 2;
                    cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
                    if (esp_ae_rate_cvt_open(&cfg, &self->resampler_) == ESP_OK) {
                        self->resampler_src_rate_ = info.hz;
                        ESP_LOGI(TAG, "Resampler: %d -> %d Hz", info.hz, target_rate);
                    }
                }

                if (self->resampler_) {
                    uint32_t max_out = 0;
                    esp_ae_rate_cvt_get_max_out_sample_num(self->resampler_, mono_samples, &max_out);
                    std::vector<int16_t> resampled(max_out);
                    uint32_t actual_out = max_out;
                    esp_ae_rate_cvt_process(self->resampler_,
                        (esp_ae_sample_t)mono_data, mono_samples,
                        (esp_ae_sample_t)resampled.data(), &actual_out);

                    std::vector<int16_t> output(resampled.begin(), resampled.begin() + actual_out);
                    self->codec_->OutputData(output);
                    total_output_samples += actual_out;
                    self->audio_time_ms_ = 1000LL * total_output_samples / target_rate;
                    continue;
                }
            }

            // Compute audio energy for LED visualization
            {
                int64_t sum_sq = 0;
                for (int i = 0; i < mono_samples; i++) {
                    int32_t s = mono_data[i];
                    sum_sq += s * s;
                }
                float rms = sqrtf((float)sum_sq / mono_samples);
                float energy_val = rms / 12000.0f;
                if (energy_val > 1.0f) energy_val = 1.0f;
                ninja_led_set_audio_energy(energy_val);
            }

            // No resampling needed
            std::vector<int16_t> output(mono_data, mono_data + mono_samples);
            self->codec_->OutputData(output);
            total_output_samples += mono_samples;
            self->audio_time_ms_ = 1000LL * total_output_samples / target_rate;
        }

        heap_caps_free(input_buf);
        heap_caps_free(pcm_buf);
    }

    // Common cleanup
    fclose(fp);

    if (self->resampler_) {
        esp_ae_rate_cvt_close(self->resampler_);
        self->resampler_ = nullptr;
        self->resampler_src_rate_ = 0;
    }

    ninja_led_set_audio_energy(0.0f);
    ESP_LOGI(TAG, "Audio task finished");
    self->audio_done_ = true;
    vTaskDelete(nullptr);
}

// ─── Auto-Next Task ───────────────────────────────────────────

void MiniTvPlayer::AutoNextTask(void* param)
{
    MiniTvPlayer* self = (MiniTvPlayer*)param;

    // Wait for both video and audio tasks to fully exit
    int timeout = 30;
    while ((!self->video_done_ || !self->audio_done_) && timeout-- > 0) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    // Extra delay to ensure vTaskDelete has completed
    vTaskDelay(pdMS_TO_TICKS(100));

    if (self->stop_requested_) {
        vTaskDeleteWithCaps(nullptr);
        return;
    }

    // Clean up old task buffers
    self->CleanupTasks();

    // Start next track
    ESP_LOGI(TAG, "Auto-next: playing index %d", self->current_index_);
    self->PlayCurrent();

    vTaskDeleteWithCaps(nullptr);
}

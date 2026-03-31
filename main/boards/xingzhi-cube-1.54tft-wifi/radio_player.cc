/*
 * Internet Radio Player - AAC streaming for Vietnamese VOV stations
 * Architecture: std::thread + esp_pthread (like TienHuyIoT)
 * NO FreeRTOS static tasks, NO PSRAM stacks → no InstrFetchProhibited crash
 */
#include "radio_player.h"
#include "config.h"
#include "../../audio/audio_codec.h"

#include <esp_log.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_netif.h>
#include <esp_ae_rate_cvt.h>
#include <esp_audio_simple_dec.h>
#include <esp_aac_dec.h>
#include <esp_pthread.h>

#include <cstring>
#include <algorithm>

static const char* TAG = "RadioPlayer";

// ===== Vietnamese VOV Radio Stations (AAC streams, HTTPS only) =====
static const RadioStation s_stations[] = {
    {"VOV1 - Th\xe1\xbb\x9di s\xe1\xbb\xb1",    "https://stream.vovmedia.vn/vov1",    "\xc4\x90\xc3\xa0i Ti\xe1\xba\xbfng n\xc3\xb3i Vi\xe1\xbb\x87t Nam", 48000},
    {"VOV2 - V\xc4\x83n h\xc3\xb3" "a",    "https://stream.vovmedia.vn/vov2",    "V\xc4\x83n h\xc3\xb3" "a - \xc4\x90\xe1\xbb\x9di s\xe1\xbb\x91ng",     48000},
    {"VOV3 - \xc3\x82m nh\xe1\xba\xa1" "c",    "https://stream.vovmedia.vn/vov3",    "\xc3\x82m nh\xe1\xba\xa1" "c - Gi\xe1\xba\xa3i tr\xc3\xad",     48000},
    {"VOV4 - D\xc3\xa2n t\xe1\xbb\x99" "c",    "https://stream.vovmedia.vn/vov4",    "Ph\xc3\xa1t thanh D\xc3\xa2n t\xe1\xbb\x99" "c",     48000},
    {"VOV5 - Th\xe1\xba\xbf gi\xe1\xbb\x9bi",   "https://stream.vovmedia.vn/vov5",    "\xc4\x90\xe1\xbb\x91i ngo\xe1\xba\xa1i - Qu\xe1\xbb\x91" "c t\xe1\xba\xbf",    48000},
    {"VOV6 - V\xc4\x83n ngh\xe1\xbb\x87",   "https://stream.vovmedia.vn/vov6",    "V\xc4\x83n ngh\xe1\xbb\x87 - Truy\xe1\xbb\x81n thanh",48000},
    {"VOV GT TP.HCM",     "https://stream.vovmedia.vn/vovgtct", "Giao th\xc3\xb4ng TP.HCM",          48000},
    {"VOV GT H\xc3\xa0 N\xe1\xbb\x99i",     "https://stream.vovmedia.vn/vovgthn", "Giao th\xc3\xb4ng H\xc3\xa0 N\xe1\xbb\x99i",          48000},
    {"VOV Mekong",         "https://stream.vovmedia.vn/vovmekong","\xc4\x90\xe1\xbb\x93ng b\xe1\xba\xb1ng S\xc3\xb4ng C\xe1\xbb\xadu Long",             48000},
    {"VOV 24/7 English",   "https://stream.vovmedia.vn/vov247",  "VOV English 24/7",      48000},
};
static const int NUM_STATIONS = sizeof(s_stations) / sizeof(s_stations[0]);

// ===== RadioPlayer =====

RadioPlayer::RadioPlayer(AudioCodec* codec) : codec_(codec) {
    esp_aac_dec_register();
    ESP_LOGI(TAG, "RadioPlayer created, %d stations", NUM_STATIONS);
}

RadioPlayer::~RadioPlayer() {
    Stop();
}

int RadioPlayer::GetStationCount() const { return NUM_STATIONS; }

const RadioStation* RadioPlayer::GetStation(int index) const {
    if (index < 0 || index >= NUM_STATIONS) return nullptr;
    return &s_stations[index];
}

const RadioStation* RadioPlayer::GetCurrentStation() const {
    if (current_station_ < 0 || current_station_ >= NUM_STATIONS) return nullptr;
    return &s_stations[current_station_];
}

void RadioPlayer::NextStation() {
    int next = (current_station_ + 1) % NUM_STATIONS;
    PlayStation(next);
}

void RadioPlayer::PreviousStation() {
    int prev = current_station_ - 1;
    if (prev < 0) prev = NUM_STATIONS - 1;
    PlayStation(prev);
}

void RadioPlayer::ClearBuffer() {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    while (!audio_buffer_.empty()) {
        auto& chunk = audio_buffer_.front();
        if (chunk.data) heap_caps_free(chunk.data);
        audio_buffer_.pop();
    }
    buffer_size_.store(0, std::memory_order_release);
}

// ===== PlayStation =====

bool RadioPlayer::PlayStation(int index) {
    if (index < 0 || index >= NUM_STATIONS) return false;

    Stop();
    vTaskDelay(pdMS_TO_TICKS(100));

    current_station_ = index;
    stop_requested_.store(false);
    is_downloading_.store(false);
    buffer_size_.store(0);
    ClearBuffer();

    state_.store(RadioState::CONNECTING, std::memory_order_release);
    ESP_LOGI(TAG, "Playing [%d]: %s -> %s", index, s_stations[index].name, s_stations[index].url);

    std::string url = s_stations[index].url;

    try {
        // Create download thread (needs 8KB for HTTPS/TLS)
        {
            esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
            cfg.stack_size = 8 * 1024;
            cfg.prio = 5;
            cfg.thread_name = "radio_dl";
            cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
            esp_pthread_set_cfg(&cfg);
            download_thread_ = std::thread(&RadioPlayer::DownloadThread, this, url);
        }

        // Create play thread (4KB is enough for decode + output)
        {
            esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
            cfg.stack_size = 4 * 1024;
            cfg.prio = 6;
            cfg.thread_name = "radio_play";
            cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
            esp_pthread_set_cfg(&cfg);
            play_thread_ = std::thread(&RadioPlayer::PlayThread, this);
        }
    } catch (const std::system_error& e) {
        ESP_LOGE(TAG, "Failed to create radio threads: %s", e.what());
        stop_requested_.store(true);
        if (download_thread_.joinable()) download_thread_.join();
        state_.store(RadioState::STOPPED, std::memory_order_release);
        return false;
    }

    return true;
}

// ===== Stop =====

void RadioPlayer::Stop() {
    if (state_.load(std::memory_order_acquire) == RadioState::STOPPED) return;

    stop_requested_.store(true);
    buffer_cv_.notify_all();

    if (download_thread_.joinable()) download_thread_.join();
    if (play_thread_.joinable()) play_thread_.join();

    ClearBuffer();
    state_.store(RadioState::STOPPED, std::memory_order_release);
    ESP_LOGI(TAG, "Radio stopped");
}

// ===== Download Thread (HTTPS → Queue) =====

void RadioPlayer::DownloadThread(std::string url) {
    ESP_LOGI(TAG, "Download started: %s", url.c_str());
    is_downloading_.store(true);

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = 15000;
    config.buffer_size = 4096;
    config.buffer_size_tx = 512;
    config.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "HTTP init failed");
        is_downloading_.store(false);
        state_.store(RadioState::ERROR);
        buffer_cv_.notify_all();
        return;
    }

    esp_http_client_set_header(client, "User-Agent", "VLC/3.0.20 LibVLC/3.0.20");
    esp_http_client_set_header(client, "Accept", "*/*");
    esp_http_client_set_header(client, "Icy-MetaData", "1");

    // Connect with retry
    int status = 0;
    for (int attempt = 0; attempt < 3 && !stop_requested_.load(); attempt++) {
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "HTTP open failed (attempt %d): %s", attempt + 1, esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(2000 * (attempt + 1)));
            continue;
        }
        esp_http_client_fetch_headers(client);
        status = esp_http_client_get_status_code(client);
        if (status == 200 || status == 206) break;
        ESP_LOGW(TAG, "HTTP %d (attempt %d)", status, attempt + 1);
        esp_http_client_close(client);
        vTaskDelay(pdMS_TO_TICKS(2000 * (attempt + 1)));
    }

    if (status != 200 && status != 206) {
        ESP_LOGE(TAG, "HTTP connect failed, status=%d", status);
        esp_http_client_cleanup(client);
        is_downloading_.store(false);
        state_.store(RadioState::ERROR);
        buffer_cv_.notify_all();
        return;
    }

    ESP_LOGI(TAG, "HTTP connected, streaming...");
    state_.store(RadioState::BUFFERING);

    // Read loop with HTTP-level reconnect (survives WiFi drops)
    uint8_t tmp[4096];
    int read_retry = 0;
    int reconnect_count = 0;
    static constexpr int MAX_READ_RETRIES = 5;
    static constexpr int MAX_RECONNECTS = 30;       // ~60s of retrying
    static constexpr int RECONNECT_DELAY_MS = 2000;
    static constexpr int WIFI_WAIT_MS = 3000;       // wait for WiFi before reconnect

    while (!stop_requested_.load()) {
        // Backpressure: wait if buffer full
        if (buffer_size_.load() >= MAX_BUFFER_SIZE) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        int len = esp_http_client_read(client, (char*)tmp, sizeof(tmp));
        if (len > 0) {
            read_retry = 0;
            reconnect_count = 0;
            // Allocate chunk from PSRAM
            uint8_t* chunk_data = (uint8_t*)heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!chunk_data) {
                ESP_LOGW(TAG, "PSRAM alloc failed, skip %d bytes", len);
                continue;
            }
            memcpy(chunk_data, tmp, len);

            {
                std::lock_guard<std::mutex> lock(buffer_mutex_);
                audio_buffer_.push({chunk_data, (size_t)len});
                buffer_size_.fetch_add(len, std::memory_order_release);
            }
            buffer_cv_.notify_one();
        } else {
            // Read failed or returned 0 — try reconnecting HTTP
            read_retry++;
            if (read_retry <= MAX_READ_RETRIES) {
                ESP_LOGW(TAG, "Read returned %d, retry %d/%d", len, read_retry, MAX_READ_RETRIES);
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }

            // Read retries exhausted — attempt full HTTP reconnect
            reconnect_count++;
            if (reconnect_count > MAX_RECONNECTS) {
                ESP_LOGE(TAG, "All %d reconnects exhausted, stopping", MAX_RECONNECTS);
                break;
            }

            ESP_LOGW(TAG, "HTTP reconnect attempt %d/%d", reconnect_count, MAX_RECONNECTS);
            read_retry = 0;
            state_.store(RadioState::BUFFERING);

            // Close current connection
            esp_http_client_close(client);

            // Wait for WiFi to be available before attempting HTTP reconnect
            {
                esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                int wifi_wait = 0;
                while (!stop_requested_.load() && wifi_wait < 30) {  // max 30 * 3s = 90s
                    esp_netif_ip_info_t ip_info = {};
                    if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
                        break;  // WiFi is connected
                    }
                    ESP_LOGI(TAG, "Waiting for WiFi... (%d)", wifi_wait + 1);
                    vTaskDelay(pdMS_TO_TICKS(WIFI_WAIT_MS));
                    wifi_wait++;
                }
                if (stop_requested_.load()) break;
                if (wifi_wait >= 30) {
                    ESP_LOGE(TAG, "WiFi not available after 90s, stopping radio");
                    break;
                }
            }

            // Small delay after WiFi reconnected before HTTP open
            vTaskDelay(pdMS_TO_TICKS(RECONNECT_DELAY_MS));
            if (stop_requested_.load()) break;

            esp_err_t err = esp_http_client_open(client, 0);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Reconnect open failed: %s", esp_err_to_name(err));
                continue;
            }
            esp_http_client_fetch_headers(client);
            int rc_status = esp_http_client_get_status_code(client);
            if (rc_status == 200 || rc_status == 206) {
                ESP_LOGI(TAG, "Reconnected successfully (status=%d)", rc_status);
                reconnect_count = 0;  // Reset on success
                state_.store(RadioState::BUFFERING);
            } else {
                ESP_LOGW(TAG, "Reconnect got HTTP %d", rc_status);
                esp_http_client_close(client);
            }
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    is_downloading_.store(false);
    buffer_cv_.notify_all();
    ESP_LOGI(TAG, "Download thread done");
}

// ===== Play Thread (Queue → AAC decode → Resample → I2S) =====

void RadioPlayer::PlayThread() {
    ESP_LOGI(TAG, "Play thread started");
    const int target_sr = AUDIO_OUTPUT_SAMPLE_RATE;

    // Open AAC decoder
    esp_audio_simple_dec_cfg_t dec_cfg = {};
    dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
    esp_audio_simple_dec_handle_t decoder = nullptr;
    esp_audio_err_t err = esp_audio_simple_dec_open(&dec_cfg, &decoder);
    if (err != ESP_AUDIO_ERR_OK || !decoder) {
        ESP_LOGE(TAG, "AAC decoder open failed");
        state_.store(RadioState::ERROR);
        return;
    }

    // Resampler
    void* resampler = nullptr;
    int resampler_src_rate = 0;

    // Buffers from PSRAM (not on stack!)
    const size_t INPUT_BUF_SIZE = 8192;
    const size_t PCM_BUF_SIZE = 8192;
    uint8_t* input_buf = (uint8_t*)heap_caps_malloc(INPUT_BUF_SIZE, MALLOC_CAP_SPIRAM);
    uint8_t* pcm_buf = (uint8_t*)heap_caps_malloc(PCM_BUF_SIZE, MALLOC_CAP_SPIRAM);
    int16_t* resample_buf = (int16_t*)heap_caps_malloc(4096 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!input_buf || !pcm_buf || !resample_buf) {
        ESP_LOGE(TAG, "Buffer alloc failed");
        esp_audio_simple_dec_close(decoder);
        if (input_buf) heap_caps_free(input_buf);
        if (pcm_buf) heap_caps_free(pcm_buf);
        if (resample_buf) heap_caps_free(resample_buf);
        state_.store(RadioState::ERROR);
        return;
    }

    size_t input_len = 0;
    bool first_decode = true;

    // Wait for minimum buffer before starting playback
    {
        std::unique_lock<std::mutex> lock(buffer_mutex_);
        buffer_cv_.wait(lock, [this] {
            return buffer_size_.load() >= MIN_BUFFER_SIZE ||
                   (!is_downloading_.load() && !audio_buffer_.empty()) ||
                   stop_requested_.load();
        });
    }

    if (stop_requested_.load()) goto cleanup;
    ESP_LOGI(TAG, "Buffered %u bytes, starting playback", (unsigned)buffer_size_.load());

    while (!stop_requested_.load()) {
        // Fill input_buf from queue
        {
            std::unique_lock<std::mutex> lock(buffer_mutex_);
            while (!audio_buffer_.empty() && input_len < INPUT_BUF_SIZE) {
                auto& chunk = audio_buffer_.front();
                size_t space = INPUT_BUF_SIZE - input_len;
                size_t copy = std::min(chunk.size, space);
                memcpy(input_buf + input_len, chunk.data, copy);
                input_len += copy;

                if (copy >= chunk.size) {
                    // Fully consumed
                    heap_caps_free(chunk.data);
                    audio_buffer_.pop();
                    buffer_size_.fetch_sub(chunk.size, std::memory_order_release);
                } else {
                    // Partial consume: shift remaining
                    size_t remain = chunk.size - copy;
                    memmove(chunk.data, chunk.data + copy, remain);
                    chunk.size = remain;
                    buffer_size_.fetch_sub(copy, std::memory_order_release);
                    break;
                }
            }
        }

        if (input_len < 64) {
            if (!is_downloading_.load() && audio_buffer_.empty()) {
                ESP_LOGI(TAG, "Stream ended");
                break;
            }
            // Wait for more data (longer wait during reconnect to survive buffering gaps)
            if (state_.load() == RadioState::BUFFERING) {
                // During reconnect/buffering, wait up to 200ms per cycle
                std::unique_lock<std::mutex> lock(buffer_mutex_);
                buffer_cv_.wait_for(lock, std::chrono::milliseconds(200));
            } else {
                std::unique_lock<std::mutex> lock(buffer_mutex_);
                buffer_cv_.wait_for(lock, std::chrono::milliseconds(50));
            }
            continue;
        }

        // Decode
        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = input_buf;
        raw.len = input_len;
        raw.eos = false;

        esp_audio_simple_dec_out_t frame = {};
        frame.buffer = pcm_buf;
        frame.len = PCM_BUF_SIZE;

        err = esp_audio_simple_dec_process(decoder, &raw, &frame);

        // Consume input
        if (raw.consumed > 0 && raw.consumed <= input_len) {
            input_len -= raw.consumed;
            if (input_len > 0) memmove(input_buf, input_buf + raw.consumed, input_len);
        }

        if (err != ESP_AUDIO_ERR_OK || frame.decoded_size == 0) {
            continue;  // Skip errors silently
        }

        // Get audio info
        esp_audio_simple_dec_info_t info = {};
        esp_audio_simple_dec_get_info(decoder, &info);

        if (first_decode && info.sample_rate > 0) {
            ESP_LOGI(TAG, "AAC: %u Hz, %d ch", (unsigned)info.sample_rate, info.channel);
            first_decode = false;
            state_.store(RadioState::PLAYING);
        }

        int16_t* pcm = (int16_t*)pcm_buf;
        int samples = frame.decoded_size / sizeof(int16_t);

        // Volume
        if (volume_gain_ != 1.0f) {
            for (int i = 0; i < samples; i++) {
                int32_t v = (int32_t)(pcm[i] * volume_gain_);
                pcm[i] = (v > 32767) ? 32767 : (v < -32768) ? -32768 : (int16_t)v;
            }
        }

        // Stereo → mono (in-place)
        int out_samples = samples;
        if (info.channel == 2) {
            out_samples = samples / 2;
            for (int i = 0; i < out_samples; i++) {
                pcm[i] = (int16_t)((pcm[i * 2] + pcm[i * 2 + 1]) / 2);
            }
        }

        // Resample if needed
        int16_t* out_data = pcm;
        int out_count = out_samples;

        if ((int)info.sample_rate != target_sr && info.sample_rate > 0) {
            if (resampler_src_rate != (int)info.sample_rate || !resampler) {
                if (resampler) esp_ae_rate_cvt_close(resampler);
                esp_ae_rate_cvt_cfg_t cvt = {};
                cvt.src_rate = info.sample_rate;
                cvt.dest_rate = (uint32_t)target_sr;
                cvt.channel = 1;
                cvt.bits_per_sample = ESP_AE_BIT16;
                cvt.complexity = 2;
                cvt.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
                if (esp_ae_rate_cvt_open(&cvt, &resampler) == ESP_OK) {
                    resampler_src_rate = (int)info.sample_rate;
                    ESP_LOGI(TAG, "Resampler: %u → %d Hz", (unsigned)info.sample_rate, target_sr);
                } else {
                    resampler = nullptr;
                }
            }

            if (resampler) {
                uint32_t max_out = 0;
                esp_ae_rate_cvt_get_max_out_sample_num(resampler, out_samples, &max_out);
                uint32_t actual_out = max_out;
                esp_ae_rate_cvt_process(resampler, (esp_ae_sample_t)pcm, out_samples,
                                        (esp_ae_sample_t)resample_buf, &actual_out);
                out_data = resample_buf;
                out_count = (int)actual_out;
            }
        }

        // Output to I2S
        if (!codec_->output_enabled()) codec_->EnableOutput(true);
        std::vector<int16_t> output(out_data, out_data + out_count);
        codec_->OutputData(output);
    }

cleanup:
    if (resampler) esp_ae_rate_cvt_close(resampler);
    esp_audio_simple_dec_close(decoder);
    heap_caps_free(input_buf);
    heap_caps_free(pcm_buf);
    heap_caps_free(resample_buf);
    ESP_LOGI(TAG, "Play thread done");
}

// ===== C Interface =====

static RadioPlayer* g_radio_player = nullptr;

extern "C" {

void RadioPlayer_Init(void* audio_codec) {
    if (g_radio_player) return;
    g_radio_player = new RadioPlayer(static_cast<AudioCodec*>(audio_codec));
}

void RadioPlayer_Deinit(void) {
    if (g_radio_player) { delete g_radio_player; g_radio_player = nullptr; }
}

int RadioPlayer_PlayStation(int index) {
    return g_radio_player ? (g_radio_player->PlayStation(index) ? 1 : 0) : 0;
}

void RadioPlayer_Stop(void) {
    if (g_radio_player) g_radio_player->Stop();
}

void RadioPlayer_Next(void) {
    if (g_radio_player) g_radio_player->NextStation();
}

void RadioPlayer_Previous(void) {
    if (g_radio_player) g_radio_player->PreviousStation();
}

int RadioPlayer_GetState(void) {
    return g_radio_player ? static_cast<int>(g_radio_player->GetState()) : 0;
}

int RadioPlayer_GetCurrentStation(void) {
    return g_radio_player ? g_radio_player->GetCurrentStationIndex() : -1;
}

const char* RadioPlayer_GetStationName(int index) {
    if (!g_radio_player) return "";
    const RadioStation* s = g_radio_player->GetStation(index);
    return s ? s->name : "";
}

const char* RadioPlayer_GetStationDesc(int index) {
    if (!g_radio_player) return "";
    const RadioStation* s = g_radio_player->GetStation(index);
    return s ? s->description : "";
}

int RadioPlayer_GetStationCount(void) {
    return g_radio_player ? g_radio_player->GetStationCount() : 0;
}

void RadioPlayer_SetVolumeGain(float gain) {
    if (g_radio_player) g_radio_player->SetVolumeGain(gain);
}

float RadioPlayer_GetVolumeGain(void) {
    return g_radio_player ? g_radio_player->GetVolumeGain() : 1.0f;
}

} // extern "C"

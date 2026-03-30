/*
 * Internet Radio Player - AAC streaming for Vietnamese VOV stations
 * Architecture: std::thread + esp_pthread (like TienHuyIoT)
 * NO FreeRTOS static tasks, NO PSRAM stacks
 */
#ifndef RADIO_PLAYER_H
#define RADIO_PLAYER_H

#include <string>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <cstdint>

class AudioCodec;

struct RadioStation {
    const char* name;
    const char* url;
    const char* description;
    int sample_rate;
};

enum class RadioState {
    STOPPED = 0,
    CONNECTING = 1,
    BUFFERING = 2,
    PLAYING = 3,
    ERROR = 4
};

// Audio chunk for queue-based buffering
struct RadioAudioChunk {
    uint8_t* data;
    size_t size;
};

class RadioPlayer {
public:
    RadioPlayer(AudioCodec* codec);
    ~RadioPlayer();

    bool PlayStation(int index);
    void Stop();
    void NextStation();
    void PreviousStation();

    RadioState GetState() const { return state_.load(std::memory_order_acquire); }
    int GetCurrentStationIndex() const { return current_station_; }
    const RadioStation* GetCurrentStation() const;
    int GetStationCount() const;
    const RadioStation* GetStation(int index) const;

    void SetVolumeGain(float gain) { volume_gain_ = gain; }
    float GetVolumeGain() const { return volume_gain_; }

private:
    void DownloadThread(std::string url);
    void PlayThread();
    void ClearBuffer();

    AudioCodec* codec_;
    std::atomic<RadioState> state_{RadioState::STOPPED};
    int current_station_ = -1;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> is_downloading_{false};
    float volume_gain_ = 4.5f;

    // Queue-based buffering (like TienHuyIoT)
    static constexpr size_t MAX_BUFFER_SIZE = 256 * 1024;
    static constexpr size_t MIN_BUFFER_SIZE = 32 * 1024;
    std::queue<RadioAudioChunk> audio_buffer_;
    std::mutex buffer_mutex_;
    std::condition_variable buffer_cv_;
    std::atomic<size_t> buffer_size_{0};

    // Threads (std::thread managed by esp_pthread)
    std::thread download_thread_;
    std::thread play_thread_;
};

// C interface
#ifdef __cplusplus
extern "C" {
#endif

void RadioPlayer_Init(void* audio_codec);
void RadioPlayer_Deinit(void);
int  RadioPlayer_PlayStation(int index);
void RadioPlayer_Stop(void);
void RadioPlayer_Next(void);
void RadioPlayer_Previous(void);
int  RadioPlayer_GetState(void);
int  RadioPlayer_GetCurrentStation(void);
const char* RadioPlayer_GetStationName(int index);
const char* RadioPlayer_GetStationDesc(int index);
int  RadioPlayer_GetStationCount(void);
void RadioPlayer_SetVolumeGain(float gain);
float RadioPlayer_GetVolumeGain(void);

#ifdef __cplusplus
}
#endif

#endif // RADIO_PLAYER_H

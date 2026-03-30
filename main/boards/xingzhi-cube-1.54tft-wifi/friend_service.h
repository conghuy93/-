#ifndef FRIEND_SERVICE_H
#define FRIEND_SERVICE_H

#include "sdkconfig.h"

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT

#include <string>
#include <functional>
#include <atomic>
#include <mutex>
#include <esp_now.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <esp_heap_caps.h>
#include <cstring>

#include "friend_message.h"

// ============================================================================
// PSRAM-backed circular µ-law byte ring buffer (atomic14-inspired).
// Stores 8-bit µ-law samples (8 kHz, 1 byte/sample) in PSRAM.
// Pre-buffers `prebuffer` bytes before allowing reads to prevent underrun.
// Thread-safe: write() from WiFi task, read() from WalkieRxTask.
// ============================================================================
struct WalkieRingBuf {
    uint8_t*          data       = nullptr;
    int               size       = 0;
    int               read_head  = 0;
    int               write_head = 0;
    int               available  = 0;
    int               prebuffer  = 0;
    bool              buffering  = true;
    SemaphoreHandle_t sem        = nullptr;

    bool init(int buf_sz, int prebuf) {
        size      = buf_sz;
        prebuffer = prebuf;
        buffering = true;
        data = static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM));
        if (!data) return false;
        memset(data, 0x7F, size);  // 0x7F = µ-law silence
        sem = xSemaphoreCreateBinary();
        xSemaphoreGive(sem);
        return true;
    }

    void deinit() {
        if (data) { heap_caps_free(data); data = nullptr; }
        if (sem)  { vSemaphoreDelete(sem); sem = nullptr; }
        read_head = write_head = available = 0;
        buffering = true;
    }

    void write(const uint8_t* src, int count) {
        if (!data || !sem) return;
        xSemaphoreTake(sem, portMAX_DELAY);
        for (int i = 0; i < count; i++) {
            if (available < size) {
                data[write_head] = src[i];
                write_head = (write_head + 1) % size;
                available++;
            }
        }
        xSemaphoreGive(sem);
    }

    // Returns bytes actually read (0 while pre-buffering).
    // Restarts pre-buffering automatically when buffer runs dry.
    int read(uint8_t* dst, int count) {
        if (!data || !sem) return 0;
        xSemaphoreTake(sem, portMAX_DELAY);
        if (buffering && available < prebuffer) {
            xSemaphoreGive(sem);
            return 0;
        }
        buffering = false;
        int got = 0;
        for (int i = 0; i < count && available > 0; i++) {
            dst[i] = data[read_head];
            read_head = (read_head + 1) % size;
            available--;
            got++;
        }
        if (available == 0) buffering = true;  // re-arm pre-buffer when dry
        xSemaphoreGive(sem);
        return got;
    }

    void flush() {
        if (!sem) return;
        xSemaphoreTake(sem, portMAX_DELAY);
        read_head = write_head = available = 0;
        buffering = true;
        xSemaphoreGive(sem);
    }
};

// Forward declarations
class FriendService;
class AudioCodec;

/**
 * @brief Friend Connection Service
 * 
 * Cho phép 2 thiết bị ESP32 kết nối và giao tiếp với nhau qua ESP-NOW:
 * - Kết bạn (pairing) tự động
 * - Gửi/nhận emoji và tin nhắn
 * - Đồng bộ động tác
 * - Voice message
 * 
 * Sử dụng:
 *   auto& friend_svc = FriendService::GetInstance();
 *   friend_svc.Initialize();
 *   friend_svc.StartPairing();  // Bật chế độ tìm bạn
 */
class FriendService {
public:
    // Singleton
    static FriendService& GetInstance();
    
    // Delete copy constructor
    FriendService(const FriendService&) = delete;
    FriendService& operator=(const FriendService&) = delete;

    //=== Lifecycle ===
    
    /**
     * @brief Khởi tạo ESP-NOW và service
     * @return true nếu thành công
     */
    bool Initialize();
    
    /**
     * @brief Dừng service và giải phóng resources
     */
    void Deinitialize();
    
    /**
     * @brief Kiểm tra service đã được enable trong settings chưa
     */
    bool IsEnabled() const;
    
    /**
     * @brief Bật/tắt service (lưu vào NVS)
     */
    void SetEnabled(bool enabled);

    //=== Pairing ===
    
    /**
     * @brief Bắt đầu chế độ tìm bạn (broadcast)
     * Thiết bị sẽ gửi broadcast và lắng nghe phản hồi
     * @param timeout_sec Thời gian timeout (mặc định 60 giây)
     */
    void StartPairing(int timeout_sec = 60);
    
    /**
     * @brief Dừng chế độ tìm bạn
     */
    void StopPairing();
    
    /**
     * @brief Kiểm tra đang trong chế độ tìm bạn
     */
    bool IsPairing() const { return pairing_mode_.load(); }
    
    /**
     * @brief Kiểm tra đã kết bạn chưa
     */
    bool IsPaired() const { return is_paired_.load(); }
    
    /**
     * @brief Kiểm tra bạn đang online
     */
    bool IsFriendOnline() const { return friend_online_.load(); }
    
    /**
     * @brief Lấy MAC address của bạn
     */
    std::string GetFriendMac() const;
    
    /**
     * @brief Lấy tên bạn
     */
    std::string GetFriendName() const;

    /**
     * @brief Đổi tên bạn (lưu vào NVS và cập nhật màn hình)
     */
    void SetFriendName(const std::string& name);
    
    /**
     * @brief Hủy kết bạn
     */
    void Unpair();

    //=== Send Messages ===
    
    /**
     * @brief Gửi emoji/emotion cho bạn
     * @param emotion Tên emotion (vd: "happy", "wave", "love")
     * @return true nếu gửi thành công
     */
    bool SendEmoji(const char* emotion);
    
    /**
     * @brief Gửi tin nhắn text
     * @param text Nội dung tin nhắn (max 200 chars, UTF-8)
     * @return true nếu gửi thành công
     */
    bool SendText(const char* text);
    
    /**
     * @brief Gửi lệnh động tác
     * @param action_id ID động tác (FriendActionId)
     * @param steps Số bước
     * @param speed Tốc độ
     * @param direction Hướng
     * @param amount Biên độ
     * @return true nếu gửi thành công
     */
    bool SendAction(uint8_t action_id, int steps = 4, int speed = 1000, 
                    int direction = 1, int amount = 0);
    
    /**
     * @brief Gửi heartbeat để giữ kết nối
     */
    void SendHeartbeat();

    //=== Walkie-Talkie (Bộ Đàm) ===

    /**
     * @brief Cấp codec cho walkie-talkie (gọi sau Initialize)
     * Đăng ký mic tap + tạo TX/RX tasks
     */
    void SetAudioCodecForWalkie(AudioCodec* codec);

    /**
     * @brief Bắt đầu phát (PTT - Push-to-Talk)
     */
    void StartWalkieTalkie();

    /**
     * @brief Dừng phát
     */
    void StopWalkieTalkie();

    /**
     * @brief Đang phát không?
     */
    bool IsWalkieTalkieActive() const { return walkie_talkie_tx_.load(); }
    bool IsWalkieRxActive() const { return walkie_rx_active_.load(); }

    //=== Action Sync ===
    
    /**
     * @brief Bật/tắt đồng bộ động tác tự động
     * Khi bật, mọi động tác của thiết bị này sẽ được gửi cho bạn
     */
    void SetActionSyncEnabled(bool enabled);
    bool IsActionSyncEnabled() const { return action_sync_enabled_.load(); }
    
    /**
     * @brief Hook để gọi khi thực hiện động tác (từ OttoController)
     * Nếu action sync enabled, sẽ tự động gửi cho bạn
     */
    void OnLocalAction(uint8_t action_id, int steps, int speed, int direction, int amount);

    //=== Auto Message - Tự động gửi tin nhắn/emoji định kỳ ===
    
    /**
     * @brief Bật/tắt tự động gửi tin nhắn/emoji định kỳ
     */
    void SetAutoMessageEnabled(bool enabled);
    bool IsAutoMessageEnabled() const { return auto_message_enabled_.load(); }
    
    /**
     * @brief Đặt khoảng thời gian gửi tin tự động (giây)
     */
    void SetAutoMessageInterval(int seconds);
    int GetAutoMessageInterval() const { return auto_message_interval_sec_.load(); }

    //=== Auto Action - Tự động gửi động tác định kỳ (TÁCH BIỆT) ===
    
    /**
     * @brief Bật/tắt tự động gửi động tác định kỳ
     */
    void SetAutoActionEnabled(bool enabled);
    bool IsAutoActionEnabled() const { return auto_action_enabled_.load(); }
    
    /**
     * @brief Đặt khoảng thời gian gửi động tác tự động (giây)
     */
    void SetAutoActionInterval(int seconds);
    int GetAutoActionInterval() const { return auto_action_interval_sec_.load(); }

    //=== Sound - Âm thanh khi gửi ===
    
    /**
     * @brief Bật/tắt âm thanh khi gửi thành công
     */
    void SetSoundEnabled(bool enabled);
    bool IsSoundEnabled() const { return sound_enabled_.load(); }
    
    /**
     * @brief Phát âm thanh "tút" nhẹ khi gửi thành công
     */
    void PlaySendSound();

    //=== Callbacks ===
    
    using OnPairCallback = std::function<void(bool success, const std::string& friend_name)>;
    using OnUnpairCallback = std::function<void()>;
    using OnEmojiCallback = std::function<void(const std::string& emotion)>;
    using OnTextCallback = std::function<void(const std::string& text)>;
    using OnActionCallback = std::function<void(uint8_t action_id, int steps, int speed, int direction, int amount)>;
    using OnStatusCallback = std::function<void(bool online)>;
    using OnWalkieCallback = std::function<void(bool friend_speaking)>;
    
    void SetOnPairCallback(OnPairCallback cb) { on_pair_cb_ = cb; }
    void SetOnUnpairCallback(OnUnpairCallback cb) { on_unpair_cb_ = cb; }
    void SetOnEmojiCallback(OnEmojiCallback cb) { on_emoji_cb_ = cb; }
    void SetOnTextCallback(OnTextCallback cb) { on_text_cb_ = cb; }
    void SetOnActionCallback(OnActionCallback cb) { on_action_cb_ = cb; }
    void SetOnStatusCallback(OnStatusCallback cb) { on_status_cb_ = cb; }
    void SetOnWalkieCallback(OnWalkieCallback cb) { on_walkie_cb_ = cb; }

    //=== Status ===
    
    /**
     * @brief Lấy thông tin trạng thái dạng JSON cho WebSettings
     */
    std::string GetStatusJson() const;

private:
    FriendService();
    ~FriendService();
    
    // ESP-NOW callbacks (static để có thể đăng ký với ESP-NOW)
    // ESP-IDF v5.5+ uses wifi_tx_info_t instead of uint8_t* for send callback
    static void OnEspNowSend(const wifi_tx_info_t* tx_info, esp_now_send_status_t status);
    static void OnEspNowRecv(const esp_now_recv_info_t* recv_info, const uint8_t* data, int len);
    
    // Internal handlers
    void HandlePairBroadcast(const uint8_t* mac, const PairBroadcastPayload& payload);
    void HandlePairResponse(const uint8_t* mac, const PairBroadcastPayload& payload);
    void HandlePairConfirm(const uint8_t* mac);
    void HandleUnpair(const uint8_t* mac);
    void HandleEmoji(const EmojiPayload& payload);
    void HandleText(const TextPayload& payload);
    void HandleAction(const ActionPayload& payload);
    void HandleHeartbeat(const uint8_t* mac, const HeartbeatPayload& payload);
    
    // Internal send
    bool SendMessage(const FriendMessage& msg);
    bool SendMessageTo(const uint8_t* mac, const FriendMessage& msg);
    
    // Heartbeat task
    static void HeartbeatTask(void* arg);
    
    // Load/save friend info from NVS
    void LoadFriendInfo();
    void SaveFriendInfo();
    void ClearFriendInfo();
    
    // Generate device name from MAC
    std::string GenerateDeviceName() const;

private:
    // State
    std::atomic<bool> initialized_{false};
    std::atomic<bool> enabled_{false};
    std::atomic<bool> pairing_mode_{false};
    std::atomic<bool> is_paired_{false};
    std::atomic<bool> friend_online_{false};
    std::atomic<bool> action_sync_enabled_{false};
    std::atomic<bool> executing_remote_action_{false};  // Flag để tránh vòng lặp khi nhận action
    
    // Friend info
    uint8_t friend_mac_[6] = {0};
    std::string friend_name_;
    mutable std::mutex friend_mutex_;
    
    // Pending friend (từ broadcast, chờ confirm)
    uint8_t pending_friend_mac_[6] = {0};
    std::string pending_friend_name_;
    
    // Sequence number
    std::atomic<uint8_t> seq_{0};
    
    // Pairing timeout
    int pairing_timeout_sec_ = 60;
    int64_t pairing_start_time_ = 0;
    
    // Heartbeat
    TaskHandle_t heartbeat_task_ = nullptr;
    std::atomic<int64_t> last_heartbeat_recv_{0};
    static constexpr int HEARTBEAT_INTERVAL_MS = 5000;
    static constexpr int HEARTBEAT_TIMEOUT_MS = 15000;
    
    // Auto Message - Tự động gửi tin nhắn/emoji định kỳ
    std::atomic<bool> auto_message_enabled_{false};
    std::atomic<int> auto_message_interval_sec_{30};  // Mặc định 30 giây
    TaskHandle_t auto_message_task_ = nullptr;
    static void AutoMessageTask(void* arg);
    
    // Auto Action - Tự động gửi động tác định kỳ (TÁCH BIỆT)
    std::atomic<bool> auto_action_enabled_{false};
    std::atomic<int> auto_action_interval_sec_{15};   // Mặc định 15 giây
    TaskHandle_t auto_action_task_ = nullptr;
    static void AutoActionTask(void* arg);
    
    // Âm thanh khi gửi thành công
    std::atomic<bool> sound_enabled_{true};  // Mặc định bật
    
    // Callbacks
    OnPairCallback on_pair_cb_;
    OnUnpairCallback on_unpair_cb_;
    OnEmojiCallback on_emoji_cb_;
    OnTextCallback on_text_cb_;
    OnActionCallback on_action_cb_;
    OnStatusCallback on_status_cb_;
    OnWalkieCallback on_walkie_cb_;
    
    // Walkie-Talkie (Ộ Đàm)
    std::atomic<bool> walkie_talkie_tx_{false};   // True khi đang phát
    std::atomic<bool> walkie_rx_active_{false};   // True khi đang nhận
    std::atomic<bool> walkie_tx_stop_{false};        // Signal TX task to exit (StopWalkieTalkie)
    std::atomic<bool> walkie_stop_requested_{false}; // Signal RX task to exit (CleanupWalkie)
    AudioCodec* walkie_codec_ = nullptr;
    QueueHandle_t walkie_tx_queue_ = nullptr;
    WalkieRingBuf walkie_rx_buf_;           // PSRAM ring buffer (always-on RX)
    TaskHandle_t walkie_tx_task_ = nullptr;
    TaskHandle_t walkie_rx_task_ = nullptr;
    uint16_t walkie_chunk_id_ = 0;
    static void WalkieTxTask(void* arg);
    static void WalkieRxTask(void* arg);
    void HandleVoiceData(const VoiceDataPayload& payload);
    void CleanupWalkie();
    
    // Broadcast MAC (all 0xFF)
    static constexpr uint8_t BROADCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
};

#endif // CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT

#endif // FRIEND_SERVICE_H

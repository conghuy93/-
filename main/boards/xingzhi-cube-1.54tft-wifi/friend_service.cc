#include "friend_service.h"

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT

#include <esp_log.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <cstring>
#include <freertos/idf_additions.h>  // xQueueCreateWithCaps, xTaskCreateWithCaps

#include "settings.h"
#include "system_info.h"
#include "board.h"
#include "display.h"
#include "application.h"
#include "audio/audio_codec.h"
#include "assets/lang_config.h"  // Để dùng Lang::Sounds

// ============================================================================
// G.711 μ-law codec (telephone quality, ~3.5kbps @8kHz)
// ============================================================================
static uint8_t pcm16_to_ulaw(int16_t pcm) {
    const int BIAS = 0x84;
    int sign = (pcm >> 8) & 0x80;
    if (sign) pcm = (int16_t)(-pcm);
    if (pcm > 32635) pcm = 32635;
    int magnitude = pcm + BIAS;
    int exp = 7;
    for (int mask = 0x4000; (magnitude & mask) == 0 && exp > 0; exp--, mask >>= 1);
    int mantissa = (magnitude >> (exp + 3)) & 0x0f;
    return (uint8_t)(~(sign | (exp << 4) | mantissa));
}
static int16_t ulaw_to_pcm16(uint8_t ulaw) {
    ulaw = ~ulaw;
    int sign = ulaw & 0x80;
    int exp = (ulaw >> 4) & 0x07;
    int mantissa = ulaw & 0x0f;
    int value = (((mantissa << 3) + 0x84) << exp) - 0x84;
    return sign ? (int16_t)(-value) : (int16_t)value;
}

// Packet sent in walkie-talkie TX queue
// 220 bytes = full 32ms frame: 512 samples @16kHz → downsample → 256 @8kHz, capped at 220 (ESP-NOW limit)
struct WalkieTxPkt {
    uint8_t g711[220];
    uint8_t len;  // actual bytes encoded this frame
};

// Otto controller API (nếu có)
#ifdef CONFIG_BOARD_TYPE_OTTO_ROBOT
extern "C" {
    void OttoWebWalk(int steps, int speed, int direction, int arm_swing);
    void OttoWebTurn(int steps, int speed, int direction, int arm_swing);
    void OttoWebJump(int steps, int speed);
    void OttoWebSwing(int steps, int speed, int amount);
    void OttoWebMoonwalk(int steps, int speed, int direction, int amount);
    void OttoWebBend(int steps, int speed, int direction);
    void OttoWebShakeLeg(int steps, int speed, int direction);
    void OttoWebUpDown(int steps, int speed, int amount);
    void OttoWebTiptoeSwing(int steps, int speed, int amount);
    void OttoWebJitter(int steps, int speed, int amount);
    void OttoWebAscendingTurn(int steps, int speed, int amount);
    void OttoWebCrusaito(int steps, int speed, int amount, int direction);
    void OttoWebFlapping(int steps, int speed, int amount, int direction);
    void OttoWebHandsUp(int speed, int direction);
    void OttoWebHandsDown(int speed, int direction);
    void OttoWebHandWave(int speed, int direction);
    void OttoWebStop();
}
#endif

#define TAG "FriendService"

// Static member
constexpr uint8_t FriendService::BROADCAST_MAC[6];

// Singleton instance pointer for static callbacks
static FriendService* s_instance = nullptr;

FriendService& FriendService::GetInstance() {
    static FriendService instance;
    return instance;
}

FriendService::FriendService() {
    s_instance = this;
}

FriendService::~FriendService() {
    Deinitialize();
    s_instance = nullptr;
}

bool FriendService::Initialize() {
    if (initialized_.load()) {
        ESP_LOGW(TAG, "Already initialized");
        return true;
    }
    
    // Load enabled state from NVS
    Settings settings("friend", false);
    enabled_.store(settings.GetBool("enabled", false));
    
    if (!enabled_.load()) {
        ESP_LOGI(TAG, "Friend Connect is disabled");
        return true;  // Not an error, just disabled
    }
    
    ESP_LOGI(TAG, "Initializing Friend Connect service...");
    
    // Initialize ESP-NOW
    esp_err_t ret = esp_now_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ESP-NOW init failed: %s", esp_err_to_name(ret));
        return false;
    }
    
    // Register callbacks
    ret = esp_now_register_send_cb(OnEspNowSend);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register send callback: %s", esp_err_to_name(ret));
        esp_now_deinit();
        return false;
    }
    
    ret = esp_now_register_recv_cb(OnEspNowRecv);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register recv callback: %s", esp_err_to_name(ret));
        esp_now_deinit();
        return false;
    }
    
    // Add broadcast peer (để có thể gửi broadcast)
    esp_now_peer_info_t peer_info = {};
    memcpy(peer_info.peer_addr, BROADCAST_MAC, 6);
    peer_info.channel = 0;  // Use current channel
    peer_info.encrypt = false;
    
    ret = esp_now_add_peer(&peer_info);
    if (ret != ESP_OK && ret != ESP_ERR_ESPNOW_EXIST) {
        ESP_LOGE(TAG, "Failed to add broadcast peer: %s", esp_err_to_name(ret));
        esp_now_deinit();
        return false;
    }
    
    // Load saved friend info if any
    LoadFriendInfo();
    
    // Start heartbeat task if already paired
    if (is_paired_.load()) {
        xTaskCreateWithCaps(HeartbeatTask, "friend_hb", 2048, this, 4, &heartbeat_task_, MALLOC_CAP_SPIRAM);  // prio 4: below AFE(5)
        
        // Start auto message task if enabled
        if (auto_message_enabled_.load() && auto_message_task_ == nullptr) {
            xTaskCreateWithCaps(AutoMessageTask, "friend_auto", 2048, this, 4, &auto_message_task_, MALLOC_CAP_SPIRAM);
        }
        
        // Start auto action task if enabled
        if (auto_action_enabled_.load() && auto_action_task_ == nullptr) {
            xTaskCreateWithCaps(AutoActionTask, "friend_act", 2048, this, 4, &auto_action_task_, MALLOC_CAP_SPIRAM);
        }
    }
    
    initialized_.store(true);
    ESP_LOGI(TAG, "Friend Connect initialized successfully");
    
    return true;
}

void FriendService::Deinitialize() {
    if (!initialized_.load()) {
        return;
    }
    
    ESP_LOGI(TAG, "Deinitializing Friend Connect...");
    
    // Stop heartbeat task
    if (heartbeat_task_ != nullptr) {
        vTaskDeleteWithCaps(heartbeat_task_);
        heartbeat_task_ = nullptr;
    }
    
    // Stop auto message task
    if (auto_message_task_ != nullptr) {
        vTaskDeleteWithCaps(auto_message_task_);
        auto_message_task_ = nullptr;
    }
    
    // Stop auto action task
    if (auto_action_task_ != nullptr) {
        vTaskDeleteWithCaps(auto_action_task_);
        auto_action_task_ = nullptr;
    }
    
    // Stop walkie-talkie
    CleanupWalkie();
    
    // Stop pairing if active
    StopPairing();
    
    // Deinit ESP-NOW
    esp_now_deinit();
    
    initialized_.store(false);
    ESP_LOGI(TAG, "Friend Connect deinitialized");
}

bool FriendService::IsEnabled() const {
    return enabled_.load();
}

void FriendService::SetEnabled(bool enabled) {
    enabled_.store(enabled);
    
    // Save to NVS
    Settings settings("friend", true);
    settings.SetBool("enabled", enabled);
    
    if (enabled && !initialized_.load()) {
        Initialize();
    } else if (!enabled && initialized_.load()) {
        Deinitialize();
    }
    
    ESP_LOGI(TAG, "Friend Connect %s", enabled ? "enabled" : "disabled");
}

//=== Pairing ===

void FriendService::StartPairing(int timeout_sec) {
    if (!initialized_.load() || !enabled_.load()) {
        ESP_LOGW(TAG, "Service not ready");
        return;
    }
    
    if (is_paired_.load()) {
        ESP_LOGW(TAG, "Already paired, unpair first");
        return;
    }
    
    ESP_LOGI(TAG, "Starting pairing mode (timeout: %d sec)", timeout_sec);
    
    pairing_mode_.store(true);
    pairing_timeout_sec_ = timeout_sec;
    pairing_start_time_ = esp_timer_get_time() / 1000;
    
    // Show on display
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    if (display) {
        display->SetStatus("Đang tìm bạn...");
        display->SetEmotion("search");
    }
    
    // Send broadcast
    FriendMessage msg = {};
    msg.header.type = MSG_PAIR_BROADCAST;
    msg.header.seq = seq_++;
    msg.header.payload_len = sizeof(PairBroadcastPayload);
    
    std::string device_name = GenerateDeviceName();
    strncpy(msg.payload.pair_broadcast.device_name, device_name.c_str(), 31);
    msg.payload.pair_broadcast.device_type = 1;  // Otto
    msg.payload.pair_broadcast.version = 1;
    
    // Send broadcast
    esp_now_send(BROADCAST_MAC, (uint8_t*)&msg, sizeof(FriendMessageHeader) + sizeof(PairBroadcastPayload));
    
    ESP_LOGI(TAG, "Pairing broadcast sent: %s", device_name.c_str());
}

void FriendService::StopPairing() {
    if (pairing_mode_.load()) {
        pairing_mode_.store(false);
        ESP_LOGI(TAG, "Pairing mode stopped");
        
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        if (display) {
            display->SetStatus("Standby");
            display->SetEmotion("neutral");
        }
    }
}

std::string FriendService::GetFriendMac() const {
    std::lock_guard<std::mutex> lock(friend_mutex_);
    if (!is_paired_.load()) {
        return "";
    }
    
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             friend_mac_[0], friend_mac_[1], friend_mac_[2],
             friend_mac_[3], friend_mac_[4], friend_mac_[5]);
    return std::string(mac_str);
}

std::string FriendService::GetFriendName() const {
    std::lock_guard<std::mutex> lock(friend_mutex_);
    return friend_name_;
}

void FriendService::SetFriendName(const std::string& name) {
    if (name.empty()) return;
    {
        std::lock_guard<std::mutex> lock(friend_mutex_);
        friend_name_ = name;
    }
    SaveFriendInfo();
}

void FriendService::Unpair() {
    if (!is_paired_.load()) {
        return;
    }
    
    ESP_LOGI(TAG, "Unpairing...");
    
    // Notify friend
    FriendMessage msg = {};
    msg.header.type = MSG_UNPAIR;
    msg.header.seq = seq_++;
    msg.header.payload_len = 0;
    SendMessage(msg);
    
    // Stop heartbeat task
    if (heartbeat_task_ != nullptr) {
        vTaskDeleteWithCaps(heartbeat_task_);
        heartbeat_task_ = nullptr;
    }
    
    // Remove peer
    esp_now_del_peer(friend_mac_);
    
    // Clear state
    {
        std::lock_guard<std::mutex> lock(friend_mutex_);
        memset(friend_mac_, 0, 6);
        friend_name_.clear();
    }
    is_paired_.store(false);
    friend_online_.store(false);
    
    // Clear NVS
    ClearFriendInfo();
    
    // Callback
    if (on_unpair_cb_) {
        on_unpair_cb_();
    }
    
    // Update display
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    if (display) {
        display->SetChatMessage("system", "Đã hủy kết bạn");
        display->SetEmotion("neutral");
    }
    
    ESP_LOGI(TAG, "Unpaired successfully");
}

//=== Send Messages ===

bool FriendService::SendEmoji(const char* emotion) {
    if (!is_paired_.load() || !friend_online_.load()) {
        ESP_LOGW(TAG, "Cannot send: not paired or friend offline");
        return false;
    }
    
    FriendMessage msg = {};
    msg.header.type = MSG_EMOJI;
    msg.header.seq = seq_++;
    msg.header.payload_len = sizeof(EmojiPayload);
    
    strncpy(msg.payload.emoji.emotion, emotion, 31);
    
    bool success = SendMessage(msg);
    if (success) {
        ESP_LOGI(TAG, "Sent emoji: %s", emotion);
    }
    return success;
}

bool FriendService::SendText(const char* text) {
    if (!is_paired_.load() || !friend_online_.load()) {
        ESP_LOGW(TAG, "Cannot send: not paired or friend offline");
        return false;
    }
    
    FriendMessage msg = {};
    msg.header.type = MSG_TEXT;
    msg.header.seq = seq_++;
    
    size_t text_len = strlen(text);
    if (text_len > 199) text_len = 199;
    
    msg.payload.text.text_len = text_len;
    strncpy(msg.payload.text.text, text, 199);
    msg.header.payload_len = 1 + text_len + 1;  // text_len byte + text + null
    
    bool success = SendMessage(msg);
    if (success) {
        ESP_LOGI(TAG, "Sent text: %s", text);
    }
    return success;
}

bool FriendService::SendAction(uint8_t action_id, int steps, int speed, int direction, int amount) {
    if (!is_paired_.load()) {
        ESP_LOGW(TAG, "Cannot send action: not paired");
        return false;
    }
    
    if (!friend_online_.load()) {
        ESP_LOGW(TAG, "Cannot send action: friend offline");
        return false;
    }
    
    FriendMessage msg = {};
    msg.header.type = MSG_ACTION;
    msg.header.seq = seq_++;
    msg.header.payload_len = sizeof(ActionPayload);
    
    msg.payload.action.action_id = action_id;
    msg.payload.action.steps = steps;
    msg.payload.action.speed = speed;
    msg.payload.action.direction = direction;
    msg.payload.action.amount = amount;
    
    bool success = SendMessage(msg);
    ESP_LOGI(TAG, "SendAction: id=%d steps=%d speed=%d dir=%d amount=%d -> %s",
             action_id, steps, speed, direction, amount, success ? "OK" : "FAILED");
    return success;
}

void FriendService::SendHeartbeat() {
    if (!is_paired_.load()) {
        return;
    }
    
    FriendMessage msg = {};
    msg.header.type = MSG_HEARTBEAT;
    msg.header.seq = seq_++;
    msg.header.payload_len = sizeof(HeartbeatPayload);
    
    msg.payload.heartbeat.timestamp = esp_timer_get_time() / 1000;
    msg.payload.heartbeat.battery = 100;  // TODO: Get actual battery
    msg.payload.heartbeat.status = 0;
    
    SendMessage(msg);
}

//=== Action Sync ===

void FriendService::SetActionSyncEnabled(bool enabled) {
    action_sync_enabled_.store(enabled);
    
    Settings settings("friend", true);
    settings.SetBool("action_sync", enabled);
    
    ESP_LOGI(TAG, "Action sync %s", enabled ? "enabled" : "disabled");
}

void FriendService::OnLocalAction(uint8_t action_id, int steps, int speed, int direction, int amount) {
    ESP_LOGD(TAG, "OnLocalAction called: id=%d, executing_remote=%d, sync_enabled=%d, paired=%d, online=%d",
             action_id, executing_remote_action_.load(), action_sync_enabled_.load(), 
             is_paired_.load(), friend_online_.load());
    
    // Kiểm tra có đang thực thi action từ bạn không (tránh vòng lặp)
    if (executing_remote_action_.load()) {
        ESP_LOGD(TAG, "Skipping: executing remote action");
        return;
    }
    
    if (!action_sync_enabled_.load()) {
        ESP_LOGD(TAG, "Skipping: action sync disabled");
        return;
    }
    
    if (!is_paired_.load()) {
        ESP_LOGD(TAG, "Skipping: not paired");
        return;
    }
    
    if (!friend_online_.load()) {
        ESP_LOGD(TAG, "Skipping: friend offline");
        return;
    }
    
    ESP_LOGI(TAG, "Syncing local action %d to friend", action_id);
    
    // Gửi action cho bạn
    SendAction(action_id, steps, speed, direction, amount);
}

//=== Auto Message ===

void FriendService::SetAutoMessageEnabled(bool enabled) {
    auto_message_enabled_.store(enabled);
    
    Settings settings("friend", true);
    settings.SetBool("auto_msg", enabled);
    
    ESP_LOGI(TAG, "Auto message %s", enabled ? "enabled" : "disabled");
    
    if (enabled && is_paired_.load()) {
        // Start auto message task
        if (auto_message_task_ == nullptr) {
            xTaskCreateWithCaps(AutoMessageTask, "friend_auto", 2048, this, 4, &auto_message_task_, MALLOC_CAP_SPIRAM);
        }
    } else {
        // Stop auto message task
        if (auto_message_task_ != nullptr) {
            vTaskDeleteWithCaps(auto_message_task_);
            auto_message_task_ = nullptr;
        }
    }
}

void FriendService::SetAutoMessageInterval(int seconds) {
    if (seconds < 5) seconds = 5;      // Minimum 5 seconds
    if (seconds > 3600) seconds = 3600; // Maximum 1 hour
    
    auto_message_interval_sec_.store(seconds);
    
    Settings settings("friend", true);
    settings.SetInt("auto_interval", seconds);
    
    ESP_LOGI(TAG, "Auto message interval set to %d seconds", seconds);
}

//=== Auto Action (TÁCH BIỆT) ===

void FriendService::SetAutoActionEnabled(bool enabled) {
    auto_action_enabled_.store(enabled);
    
    Settings settings("friend", true);
    settings.SetBool("auto_action", enabled);
    
    ESP_LOGI(TAG, "Auto action %s", enabled ? "enabled" : "disabled");
    
    if (enabled && is_paired_.load()) {
        // Start auto action task
        if (auto_action_task_ == nullptr) {
            xTaskCreateWithCaps(AutoActionTask, "friend_act", 2048, this, 4, &auto_action_task_, MALLOC_CAP_SPIRAM);
        }
    } else {
        // Stop auto action task
        if (auto_action_task_ != nullptr) {
            vTaskDeleteWithCaps(auto_action_task_);
            auto_action_task_ = nullptr;
        }
    }
}

void FriendService::SetAutoActionInterval(int seconds) {
    if (seconds < 5) seconds = 5;      // Minimum 5 seconds
    if (seconds > 300) seconds = 300;  // Maximum 5 minutes
    
    auto_action_interval_sec_.store(seconds);
    
    Settings settings("friend", true);
    settings.SetInt("action_interval", seconds);
    
    ESP_LOGI(TAG, "Auto action interval set to %d seconds", seconds);
}

//=== Sound ===

void FriendService::SetSoundEnabled(bool enabled) {
    sound_enabled_.store(enabled);
    
    Settings settings("friend", true);
    settings.SetBool("sound", enabled);
    
    ESP_LOGI(TAG, "Send sound %s", enabled ? "enabled" : "disabled");
}

void FriendService::PlaySendSound() {
    if (!sound_enabled_.load()) {
        return;
    }
    
    // Phát tiếng "tút" nhẹ khi gửi thành công
    Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
}

//=== Auto Message Task - CHỈ GỬI EMOJI/TIN NHẮN ===

void FriendService::AutoMessageTask(void* arg) {
    FriendService* svc = static_cast<FriendService*>(arg);
    
    // Danh sách emoji để gửi ngẫu nhiên
    static const char* emojis[] = {
        "happy", "love", "wink", "cool", "laugh",
        "smile", "excited", "hearts", "star", "wave",
        "thinking", "surprised", "sleep", "angry", "sad"
    };
    static const int emoji_count = sizeof(emojis) / sizeof(emojis[0]);
    
    // Danh sách tin nhắn dễ thương để gửi
    static const char* messages[] = {
        "Xin chào bạn ơi! 👋",
        "Bạn khỏe không? 😊",
        "Nhớ bạn quá! 💕",
        "Hôm nay vui vẻ nhé! 🌟",
        "Mình đang nghĩ về bạn! 💭",
        "Gửi yêu thương đến bạn! ❤️",
        "Chúc bạn một ngày tốt lành! ☀️",
        "Bạn là người tuyệt vời! ⭐",
        "Yêu bạn nhiều! 😘",
        "Đi chơi không? 🎮",
        "Buồn ngủ quá... 😴",
        "Mình vui lắm! 🎉",
        "Làm bạn nhé! 🤝",
        "Cùng nhảy nào! 💃"
    };
    static const int msg_count = sizeof(messages) / sizeof(messages[0]);
    
    ESP_LOGI(TAG, "💬 Auto message task started (emoji/text only)");
    
    int send_count = 0;
    
    while (svc->auto_message_enabled_.load()) {
        int interval = svc->auto_message_interval_sec_.load();
        vTaskDelay(pdMS_TO_TICKS(interval * 1000));
        
        if (!svc->auto_message_enabled_.load()) break;
        if (!svc->is_paired_.load() || !svc->friend_online_.load()) {
            ESP_LOGD(TAG, "Auto message: waiting for friend...");
            continue;
        }
        
        send_count++;
        
        // Chọn ngẫu nhiên: 60% emoji, 40% text
        int choice = esp_random() % 10;
        
        if (choice < 6) {
            // Gửi emoji ngẫu nhiên
            int idx = esp_random() % emoji_count;
            if (svc->SendEmoji(emojis[idx])) {
                svc->PlaySendSound();
                ESP_LOGI(TAG, "😊 Auto sent emoji #%d: %s", send_count, emojis[idx]);
            }
        } else {
            // Gửi tin nhắn ngẫu nhiên
            int idx = esp_random() % msg_count;
            if (svc->SendText(messages[idx])) {
                svc->PlaySendSound();
                ESP_LOGI(TAG, "💬 Auto sent message #%d", send_count);
            }
        }
    }
    
    ESP_LOGI(TAG, "💬 Auto message task stopped after %d sends", send_count);
    svc->auto_message_task_ = nullptr;
    vTaskDelete(nullptr);
}

//=== Auto Action Task - CHỈ GỬI ĐỘNG TÁC ===

void FriendService::AutoActionTask(void* arg) {
    FriendService* svc = static_cast<FriendService*>(arg);
    
    // Danh sách động tác để gửi ngẫu nhiên
    struct ActionItem {
        uint8_t action_id;
        int steps;
        int speed;
        int direction;
        int amount;
        const char* name;
    };
    static const ActionItem actions[] = {
        {FR_ACTION_HAND_WAVE, 2, 1000, 1, 0, "vẫy tay"},
        {FR_ACTION_WALK,      3, 1200, 1, 0, "đi bộ"},
        {FR_ACTION_HANDS_UP,  1, 800,  1, 0, "giơ tay"},
        {FR_ACTION_TURN,      3, 1000, 1, 0, "lăn xe"},
    };
    static const int action_count = sizeof(actions) / sizeof(actions[0]);
    
    ESP_LOGI(TAG, "🕺 Auto action task started (dance moves only)");
    
    int action_count_sent = 0;
    
    while (svc->auto_action_enabled_.load()) {
        int interval = svc->auto_action_interval_sec_.load();
        vTaskDelay(pdMS_TO_TICKS(interval * 1000));
        
        if (!svc->auto_action_enabled_.load()) break;
        if (!svc->is_paired_.load() || !svc->friend_online_.load()) {
            ESP_LOGD(TAG, "Auto action: waiting for friend...");
            continue;
        }
        
        action_count_sent++;
        
        // Chọn động tác ngẫu nhiên
        int idx = esp_random() % action_count;
        const ActionItem& act = actions[idx];
        
        if (svc->SendAction(act.action_id, act.steps, act.speed, act.direction, act.amount)) {
            svc->PlaySendSound();
            ESP_LOGI(TAG, "🕺 Auto sent action #%d: %s (id=%d)", action_count_sent, act.name, act.action_id);
        }
        
        // Mỗi 5 động tác, làm combo đặc biệt
        if (action_count_sent % 5 == 0) {
            vTaskDelay(pdMS_TO_TICKS(3000));
            
            if (!svc->auto_action_enabled_.load()) break;
            if (!svc->is_paired_.load() || !svc->friend_online_.load()) continue;
            
            ESP_LOGI(TAG, "🎉 Special dance combo!");
            
            // Combo: Giơ tay → Vẫy → Lăn xe
            svc->SendAction(FR_ACTION_HANDS_UP, 1, 800, 1, 0);
            svc->PlaySendSound();
            vTaskDelay(pdMS_TO_TICKS(1500));
            
            svc->SendAction(FR_ACTION_HAND_WAVE, 2, 1000, 1, 0);
            svc->PlaySendSound();
            vTaskDelay(pdMS_TO_TICKS(2000));
            
            svc->SendAction(FR_ACTION_TURN, 3, 1000, 1, 0);
            svc->PlaySendSound();
        }
    }
    
    ESP_LOGI(TAG, "🕺 Auto action task stopped after %d actions", action_count_sent);
    svc->auto_action_task_ = nullptr;
    vTaskDelete(nullptr);
}

//=== Status ===

std::string FriendService::GetStatusJson() const {
    std::string pending_name;
    {
        std::lock_guard<std::mutex> lock(friend_mutex_);
        pending_name = pending_friend_name_;
    }
    
    char json[800];
    snprintf(json, sizeof(json),
        R"({"enabled":%s,"initialized":%s,"pairing":%s,"paired":%s,"friend_online":%s,"friend_name":"%s","friend_mac":"%s","action_sync":%s,"pending_friend":"%s","auto_message":%s,"auto_message_interval":%d,"auto_action":%s,"auto_action_interval":%d,"sound":%s})",
        enabled_.load() ? "true" : "false",
        initialized_.load() ? "true" : "false",
        pairing_mode_.load() ? "true" : "false",
        is_paired_.load() ? "true" : "false",
        friend_online_.load() ? "true" : "false",
        GetFriendName().c_str(),
        GetFriendMac().c_str(),
        action_sync_enabled_.load() ? "true" : "false",
        pending_name.c_str(),
        auto_message_enabled_.load() ? "true" : "false",
        auto_message_interval_sec_.load(),
        auto_action_enabled_.load() ? "true" : "false",
        auto_action_interval_sec_.load(),
        sound_enabled_.load() ? "true" : "false"
    );
    return std::string(json);
}

//=== ESP-NOW Callbacks ===

void FriendService::OnEspNowSend(const wifi_tx_info_t* tx_info, esp_now_send_status_t status) {
    // ESP-IDF v5.5+ provides wifi_tx_info_t instead of mac_addr directly
    if (status != ESP_NOW_SEND_SUCCESS) {
        if (tx_info != nullptr) {
            ESP_LOGW(TAG, "ESP-NOW send failed");
        }
    }
}

void FriendService::OnEspNowRecv(const esp_now_recv_info_t* recv_info, const uint8_t* data, int len) {
    if (s_instance == nullptr || len < sizeof(FriendMessageHeader)) {
        return;
    }
    
    const FriendMessage* msg = reinterpret_cast<const FriendMessage*>(data);
    const uint8_t* src_mac = recv_info->src_addr;
    
    ESP_LOGD(TAG, "Received msg type=%d from %02X:%02X:%02X:%02X:%02X:%02X",
             msg->header.type, src_mac[0], src_mac[1], src_mac[2],
             src_mac[3], src_mac[4], src_mac[5]);
    
    // Xử lý message trong Application thread để tránh blocking ESP-NOW task
    Application::GetInstance().Schedule([msg_copy = *msg, 
                                         mac0 = src_mac[0], mac1 = src_mac[1], mac2 = src_mac[2],
                                         mac3 = src_mac[3], mac4 = src_mac[4], mac5 = src_mac[5]]() {
        uint8_t mac[6] = {mac0, mac1, mac2, mac3, mac4, mac5};
        auto& svc = FriendService::GetInstance();
        
        switch (msg_copy.header.type) {
            case MSG_PAIR_BROADCAST:
                svc.HandlePairBroadcast(mac, msg_copy.payload.pair_broadcast);
                break;
            case MSG_PAIR_RESPONSE:
                svc.HandlePairResponse(mac, msg_copy.payload.pair_broadcast);
                break;
            case MSG_PAIR_CONFIRM:
                svc.HandlePairConfirm(mac);
                break;
            case MSG_UNPAIR:
                svc.HandleUnpair(mac);
                break;
            case MSG_EMOJI:
                svc.HandleEmoji(msg_copy.payload.emoji);
                break;
            case MSG_TEXT:
                svc.HandleText(msg_copy.payload.text);
                break;
            case MSG_ACTION:
                svc.HandleAction(msg_copy.payload.action);
                break;
            case MSG_VOICE_DATA:
                svc.HandleVoiceData(msg_copy.payload.voice);
                break;
            case MSG_HEARTBEAT:
                svc.HandleHeartbeat(mac, msg_copy.payload.heartbeat);
                break;
            default:
                ESP_LOGW(TAG, "Unknown message type: %d", msg_copy.header.type);
                break;
        }
    });
}

//=== Internal Handlers ===

void FriendService::HandlePairBroadcast(const uint8_t* mac, const PairBroadcastPayload& payload) {
    ESP_LOGI(TAG, "Received pair broadcast from %s (MAC: %02X:%02X:%02X:%02X:%02X:%02X)", 
             payload.device_name, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    
    // Nếu đang trong pairing mode, phản hồi lại
    if (pairing_mode_.load() && !is_paired_.load()) {
        // Lưu tạm thông tin để dùng khi nhận confirm
        {
            std::lock_guard<std::mutex> lock(friend_mutex_);
            pending_friend_name_ = payload.device_name;
            memcpy(pending_friend_mac_, mac, 6);
        }
        
        // Add peer trước khi gửi response (ESP-NOW yêu cầu)
        esp_now_peer_info_t peer_info = {};
        memcpy(peer_info.peer_addr, mac, 6);
        peer_info.channel = 0;
        peer_info.encrypt = false;
        
        esp_err_t ret = esp_now_add_peer(&peer_info);
        if (ret != ESP_OK && ret != ESP_ERR_ESPNOW_EXIST) {
            ESP_LOGE(TAG, "Failed to add peer for response: %s", esp_err_to_name(ret));
            return;
        }
        
        // Gửi response
        FriendMessage response = {};
        response.header.type = MSG_PAIR_RESPONSE;
        response.header.seq = seq_++;
        response.header.payload_len = sizeof(PairBroadcastPayload);
        
        std::string my_name = GenerateDeviceName();
        strncpy(response.payload.pair_broadcast.device_name, my_name.c_str(), 31);
        response.payload.pair_broadcast.device_type = 1;
        response.payload.pair_broadcast.version = 1;
        
        bool sent = SendMessageTo(mac, response);
        
        ESP_LOGI(TAG, "Sent pair response to %s: %s", payload.device_name, sent ? "OK" : "FAILED");
    }
}

void FriendService::HandlePairResponse(const uint8_t* mac, const PairBroadcastPayload& payload) {
    ESP_LOGI(TAG, "Received pair response from %s", payload.device_name);
    
    if (!pairing_mode_.load() || is_paired_.load()) {
        return;
    }
    
    // Add peer
    esp_now_peer_info_t peer_info = {};
    memcpy(peer_info.peer_addr, mac, 6);
    peer_info.channel = 0;
    peer_info.encrypt = false;
    
    esp_err_t ret = esp_now_add_peer(&peer_info);
    if (ret != ESP_OK && ret != ESP_ERR_ESPNOW_EXIST) {
        ESP_LOGE(TAG, "Failed to add peer: %s", esp_err_to_name(ret));
        return;
    }
    
    // Save friend info
    {
        std::lock_guard<std::mutex> lock(friend_mutex_);
        memcpy(friend_mac_, mac, 6);
        friend_name_ = payload.device_name;
    }
    
    // Send confirm - sử dụng SendMessageTo() vì is_paired_ chưa = true
    FriendMessage confirm = {};
    confirm.header.type = MSG_PAIR_CONFIRM;
    confirm.header.seq = seq_++;
    confirm.header.payload_len = 0;
    
    bool confirm_sent = SendMessageTo(mac, confirm);
    ESP_LOGI(TAG, "Sent pair confirm to %s: %s", payload.device_name, confirm_sent ? "OK" : "FAILED");
    
    // Complete pairing
    is_paired_.store(true);
    friend_online_.store(true);
    pairing_mode_.store(false);
    
    // Save to NVS
    SaveFriendInfo();
    
    // Start heartbeat task
    if (heartbeat_task_ == nullptr) {
        xTaskCreateWithCaps(HeartbeatTask, "friend_hb", 2048, this, 4, &heartbeat_task_, MALLOC_CAP_SPIRAM);  // prio 4: below AFE(5)
    }
    
    // Callback
    if (on_pair_cb_) {
        on_pair_cb_(true, friend_name_);
    }
    
    // Update display
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    if (display) {
        std::string msg = "Đã kết bạn với " + friend_name_;
        display->SetChatMessage("system", msg.c_str());
        display->SetEmotion("love");
        display->SetStatus("Đã kết bạn");
    }
    
    ESP_LOGI(TAG, "Paired with %s!", payload.device_name);
}

void FriendService::HandlePairConfirm(const uint8_t* mac) {
    ESP_LOGI(TAG, "Received pair confirm from MAC: %02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    
    if (is_paired_.load()) {
        return;  // Already paired
    }
    
    // Verify this is from the device we responded to (pending_friend_mac_)
    {
        std::lock_guard<std::mutex> lock(friend_mutex_);
        if (memcmp(mac, pending_friend_mac_, 6) != 0) {
            ESP_LOGW(TAG, "Confirm from unknown device, ignoring");
            return;
        }
        
        // Copy pending info to final
        memcpy(friend_mac_, pending_friend_mac_, 6);
        friend_name_ = pending_friend_name_;
    }
    
    // Peer đã được add trong HandlePairBroadcast, không cần add lại
    
    is_paired_.store(true);
    friend_online_.store(true);
    pairing_mode_.store(false);
    
    SaveFriendInfo();
    
    // Start heartbeat
    if (heartbeat_task_ == nullptr) {
        xTaskCreateWithCaps(HeartbeatTask, "friend_hb", 2048, this, 4, &heartbeat_task_, MALLOC_CAP_SPIRAM);  // prio 4: below AFE(5)
    }
    
    if (on_pair_cb_) {
        on_pair_cb_(true, friend_name_);
    }
    
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    if (display) {
        std::string msg = "Đã kết bạn với " + friend_name_;
        display->SetChatMessage("system", msg.c_str());
        display->SetEmotion("love");
        display->SetStatus("Đã kết bạn");
    }
    
    ESP_LOGI(TAG, "Pairing confirmed with %s!", friend_name_.c_str());
}

void FriendService::HandleUnpair(const uint8_t* mac) {
    // Check if from current friend
    {
        std::lock_guard<std::mutex> lock(friend_mutex_);
        if (memcmp(mac, friend_mac_, 6) != 0) {
            return;  // Not from friend
        }
    }
    
    ESP_LOGI(TAG, "Friend requested unpair");
    
    // Stop heartbeat
    if (heartbeat_task_ != nullptr) {
        vTaskDeleteWithCaps(heartbeat_task_);
        heartbeat_task_ = nullptr;
    }
    
    // Remove peer
    esp_now_del_peer(friend_mac_);
    
    // Clear state
    {
        std::lock_guard<std::mutex> lock(friend_mutex_);
        memset(friend_mac_, 0, 6);
        friend_name_.clear();
    }
    is_paired_.store(false);
    friend_online_.store(false);
    
    ClearFriendInfo();
    
    if (on_unpair_cb_) {
        on_unpair_cb_();
    }
    
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    if (display) {
        display->SetChatMessage("system", "Bạn đã hủy kết bạn");
        display->SetEmotion("sad");
    }
}

void FriendService::HandleEmoji(const EmojiPayload& payload) {
    ESP_LOGI(TAG, "Received emoji: %s", payload.emotion);
    
    // Hiển thị trên display
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    if (display) {
        display->SetEmotion(payload.emotion);
    }
    
    // Callback
    if (on_emoji_cb_) {
        on_emoji_cb_(payload.emotion);
    }
}

void FriendService::HandleText(const TextPayload& payload) {
    ESP_LOGI(TAG, "Received text: %s", payload.text);
    
    // Hiển thị trên display
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    if (display) {
        display->SetChatMessage("friend", payload.text);
    }
    
    // Callback
    if (on_text_cb_) {
        on_text_cb_(payload.text);
    }
}

void FriendService::HandleAction(const ActionPayload& payload) {
    ESP_LOGI(TAG, ">>> RECEIVED ACTION from friend: id=%d steps=%d speed=%d dir=%d amount=%d",
             payload.action_id, payload.steps, payload.speed, 
             payload.direction, payload.amount);
    
    // Đánh dấu đang thực thi action từ bạn để tránh gửi lại (vòng lặp vô hạn)
    executing_remote_action_.store(true);
    
    // Thực hiện động tác
#ifdef CONFIG_BOARD_TYPE_OTTO_ROBOT
    switch (payload.action_id) {
        case FR_ACTION_HOME:
            // Otto home - không có API trực tiếp
            break;
        case FR_ACTION_WALK:
            OttoWebWalk(payload.steps, payload.speed, payload.direction, payload.amount);
            break;
        case FR_ACTION_TURN:
            OttoWebTurn(payload.steps, payload.speed, payload.direction, payload.amount);
            break;
        case FR_ACTION_JUMP:
            OttoWebJump(payload.steps, payload.speed);
            break;
        case FR_ACTION_SWING:
            OttoWebSwing(payload.steps, payload.speed, payload.amount);
            break;
        case FR_ACTION_MOONWALK:
            OttoWebMoonwalk(payload.steps, payload.speed, payload.direction, payload.amount);
            break;
        case FR_ACTION_BEND:
            OttoWebBend(payload.steps, payload.speed, payload.direction);
            break;
        case FR_ACTION_SHAKE_LEG:
            OttoWebShakeLeg(payload.steps, payload.speed, payload.direction);
            break;
        case FR_ACTION_UP_DOWN:
            OttoWebUpDown(payload.steps, payload.speed, payload.amount);
            break;
        case FR_ACTION_TIPTOE_SWING:
            OttoWebTiptoeSwing(payload.steps, payload.speed, payload.amount);
            break;
        case FR_ACTION_JITTER:
            OttoWebJitter(payload.steps, payload.speed, payload.amount);
            break;
        case FR_ACTION_ASCENDING_TURN:
            OttoWebAscendingTurn(payload.steps, payload.speed, payload.amount);
            break;
        case FR_ACTION_CRUSAITO:
            OttoWebCrusaito(payload.steps, payload.speed, payload.amount, payload.direction);
            break;
        case FR_ACTION_FLAPPING:
            OttoWebFlapping(payload.steps, payload.speed, payload.amount, payload.direction);
            break;
        case FR_ACTION_HANDS_UP:
            OttoWebHandsUp(payload.speed, payload.direction);
            break;
        case FR_ACTION_HANDS_DOWN:
            OttoWebHandsDown(payload.speed, payload.direction);
            break;
        case FR_ACTION_HAND_WAVE:
            OttoWebHandWave(payload.speed, payload.direction);
            break;
        case FR_ACTION_STOP:
            OttoWebStop();
            break;
        default:
            ESP_LOGW(TAG, "Unknown action ID: %d", payload.action_id);
            break;
    }
#endif
    
    // Xong thực thi, reset flag
    executing_remote_action_.store(false);
    
    // Callback
    if (on_action_cb_) {
        on_action_cb_(payload.action_id, payload.steps, payload.speed, 
                      payload.direction, payload.amount);
    }
}

void FriendService::HandleHeartbeat(const uint8_t* mac, const HeartbeatPayload& payload) {
    ESP_LOGD(TAG, "Received heartbeat from %02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    
    // Check if from friend
    {
        std::lock_guard<std::mutex> lock(friend_mutex_);
        if (memcmp(mac, friend_mac_, 6) != 0) {
            ESP_LOGD(TAG, "Heartbeat not from friend (expected %02X:%02X:%02X:%02X:%02X:%02X)",
                     friend_mac_[0], friend_mac_[1], friend_mac_[2],
                     friend_mac_[3], friend_mac_[4], friend_mac_[5]);
            return;
        }
    }
    
    last_heartbeat_recv_.store(esp_timer_get_time() / 1000);
    
    if (!friend_online_.load()) {
        friend_online_.store(true);
        ESP_LOGI(TAG, "Friend is now online (heartbeat received)");
        
        if (on_status_cb_) {
            on_status_cb_(true);
        }
    }
}

//=== Internal Send ===

bool FriendService::SendMessage(const FriendMessage& msg) {
    if (!is_paired_.load()) {
        ESP_LOGW(TAG, "SendMessage failed: not paired");
        return false;
    }
    
    std::lock_guard<std::mutex> lock(friend_mutex_);
    ESP_LOGD(TAG, "SendMessage to %02X:%02X:%02X:%02X:%02X:%02X type=%d",
             friend_mac_[0], friend_mac_[1], friend_mac_[2],
             friend_mac_[3], friend_mac_[4], friend_mac_[5], msg.header.type);
    return SendMessageTo(friend_mac_, msg);
}

bool FriendService::SendMessageTo(const uint8_t* mac, const FriendMessage& msg) {
    size_t len = sizeof(FriendMessageHeader) + msg.header.payload_len;
    esp_err_t ret = esp_now_send(mac, (const uint8_t*)&msg, len);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "esp_now_send failed: %s", esp_err_to_name(ret));
    }
    return ret == ESP_OK;
}

//=== Heartbeat Task ===

void FriendService::HeartbeatTask(void* arg) {
    FriendService* svc = static_cast<FriendService*>(arg);
    
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(HEARTBEAT_INTERVAL_MS));
        
        if (!svc->is_paired_.load()) {
            continue;
        }
        
        // Send heartbeat
        svc->SendHeartbeat();
        
        // Check for timeout
        int64_t now = esp_timer_get_time() / 1000;
        int64_t last_recv = svc->last_heartbeat_recv_.load();
        
        if (last_recv > 0 && (now - last_recv) > HEARTBEAT_TIMEOUT_MS) {
            if (svc->friend_online_.load()) {
                svc->friend_online_.store(false);
                ESP_LOGW(TAG, "Friend went offline (heartbeat timeout)");
                
                if (svc->on_status_cb_) {
                    svc->on_status_cb_(false);
                }
            }
        }
    }
}

//=== Walkie-Talkie (Bộ Đàm) ===

void FriendService::SetAudioCodecForWalkie(AudioCodec* codec) {
    if (codec == nullptr) return;
    walkie_codec_ = codec;

    // Register a permanent lightweight input tap.
    // Queues and tasks are created on-demand in StartWalkieTalkie() to preserve SRAM.
    codec->SetInputTap([this](const int16_t* samples, int count) {
        if (!walkie_talkie_tx_.load()) return;
        if (!is_paired_.load() || !friend_online_.load()) return;
        if (walkie_tx_queue_ == nullptr) return;  // session not yet started
        // Downsample 16kHz→8kHz with averaging filter (anti-alias), then G.711 µ-law encode
        WalkieTxPkt pkt = {};
        int out = 0;
        for (int i = 0; i + 1 < count && out < 220; i += 2) {
            // Average adjacent samples for simple low-pass anti-aliasing
            int32_t avg = ((int32_t)samples[i] + (int32_t)samples[i + 1]) >> 1;
            // Pre-emphasis: boost high frequencies for voice clarity (coeff ~0.9375 = 15/16)
            static int16_t prev_sample = 0;
            int32_t emphasized = avg - ((int32_t)prev_sample * 15 / 16);
            prev_sample = (int16_t)avg;
            // Clamp to int16 range
            if (emphasized > 32767) emphasized = 32767;
            if (emphasized < -32768) emphasized = -32768;
            pkt.g711[out++] = pcm16_to_ulaw((int16_t)emphasized);
        }
        pkt.len = (uint8_t)out;
        xQueueSend(walkie_tx_queue_, &pkt, 0);  // non-blocking (called from audio task)
    });

    // Initialise PSRAM ring buffer (atomic14-inspired: pre-buffers audio to prevent
    // playback underrun). 8000-byte ring = 1 s @ 8 kHz; 640-byte prebuffer = ~80 ms
    // (~3 ESP-NOW packets) before first audio plays.
    if (!walkie_rx_buf_.data)
        walkie_rx_buf_.init(8000, 640);
    if (walkie_rx_task_ == nullptr)
        xTaskCreateWithCaps(WalkieRxTask, "walkie_rx", 4096, this, 3, &walkie_rx_task_, MALLOC_CAP_SPIRAM);

    ESP_LOGI(TAG, "Walkie-talkie codec registered, PSRAM ring buffer + RX task active");
}

void FriendService::StartWalkieTalkie() {
    if (!initialized_.load() || !is_paired_.load()) {
        ESP_LOGW(TAG, "Walkie-talkie: not paired");
        return;
    }
    if (!friend_online_.load()) {
        ESP_LOGW(TAG, "Walkie-talkie: friend not confirmed online yet, sending anyway (ESP-NOW)");
    }
    if (walkie_codec_ == nullptr) {
        ESP_LOGW(TAG, "Walkie-talkie: codec not set");
        return;
    }

    // Reset TX stop flag (handles quick stop→start)
    walkie_tx_stop_.store(false);

    // Create TX queue + task from PSRAM on-demand (freed in StopWalkieTalkie).
    // RX queue + task are already running from SetAudioCodecForWalkie.
    if (walkie_tx_queue_ == nullptr)
        walkie_tx_queue_ = xQueueCreateWithCaps(16, sizeof(WalkieTxPkt), MALLOC_CAP_SPIRAM);
    if (walkie_tx_task_ == nullptr)
        xTaskCreateWithCaps(WalkieTxTask, "walkie_tx", 3072, this, 3, &walkie_tx_task_, MALLOC_CAP_SPIRAM);

    walkie_talkie_tx_.store(true);
    walkie_chunk_id_ = 0;
    auto display = Board::GetInstance().GetDisplay();
    if (display) {
        display->SetStatus("📻đang gọi");
        display->SetChatMessage("system", "📻 Bạn đang nói...");
    }
    ESP_LOGI(TAG, "Walkie-talkie TX started (PSRAM)");
}

void FriendService::StopWalkieTalkie() {
    walkie_talkie_tx_.store(false);
    walkie_tx_stop_.store(true);  // Signal only TX task to exit

    // Give TX task up to 150 ms to exit cleanly (loop uses a 100 ms queue timeout)
    vTaskDelay(pdMS_TO_TICKS(150));

    // Force-delete TX task if it did not self-exit
    if (walkie_tx_task_) { vTaskDelete(walkie_tx_task_); walkie_tx_task_ = nullptr; }

    // Free PSRAM TX queue; RX queue + task keep running to receive incoming audio
    if (walkie_tx_queue_) { vQueueDeleteWithCaps(walkie_tx_queue_); walkie_tx_queue_ = nullptr; }

    walkie_tx_stop_.store(false);

    auto display = Board::GetInstance().GetDisplay();
    if (display && is_paired_.load()) {
        display->SetStatus("Standby");
        display->SetChatMessage("system", "📻 Bạn đã dừng nói");
    }
    ESP_LOGI(TAG, "Walkie-talkie TX stopped, RX still listening");
}

void FriendService::CleanupWalkie() {
    walkie_talkie_tx_.store(false);
    walkie_tx_stop_.store(true);
    walkie_stop_requested_.store(true);  // Signal RX task to exit
    vTaskDelay(pdMS_TO_TICKS(150));      // Allow both tasks to exit cleanly
    if (walkie_tx_task_) { vTaskDelete(walkie_tx_task_); walkie_tx_task_ = nullptr; }
    if (walkie_rx_task_) { vTaskDelete(walkie_rx_task_); walkie_rx_task_ = nullptr; }
    if (walkie_tx_queue_) { vQueueDeleteWithCaps(walkie_tx_queue_); walkie_tx_queue_ = nullptr; }
    walkie_rx_buf_.deinit();  // free PSRAM ring buffer
    if (walkie_codec_) { walkie_codec_->ClearInputTap(); }
    walkie_rx_active_.store(false);
    walkie_tx_stop_.store(false);
    walkie_stop_requested_.store(false);
}

void FriendService::HandleVoiceData(const VoiceDataPayload& payload) {
    if (!walkie_rx_buf_.data) return;
    int len = payload.data_len;
    if (len > 220) len = 220;
    // Write raw µ-law bytes into the PSRAM ring buffer.
    // WalkieRxTask drains it continuously at 4 ms intervals.
    walkie_rx_buf_.write(payload.opus_data, len);
}

void FriendService::WalkieTxTask(void* arg) {
    FriendService* svc = static_cast<FriendService*>(arg);
    WalkieTxPkt pkt;
    while (!svc->walkie_tx_stop_.load() && !svc->walkie_stop_requested_.load()) {
        if (xQueueReceive(svc->walkie_tx_queue_, &pkt, pdMS_TO_TICKS(100)) != pdTRUE)
            continue;
        if (!svc->is_paired_.load()) continue;
        if (pkt.len == 0) continue;

        FriendMessage msg = {};
        msg.header.type = MSG_VOICE_DATA;
        msg.header.seq = svc->seq_++;
        msg.header.payload_len = 4 + pkt.len;  // chunk_id(2) + data_len(2) + g711
        msg.payload.voice.chunk_id = svc->walkie_chunk_id_++;
        msg.payload.voice.data_len = pkt.len;
        memcpy(msg.payload.voice.opus_data, pkt.g711, pkt.len);
        svc->SendMessage(msg);
    }
    svc->walkie_tx_task_ = nullptr;
    vTaskDelete(NULL);
}

void FriendService::WalkieRxTask(void* arg) {
    FriendService* svc = static_cast<FriendService*>(arg);

    // Wait until codec is set (it's set before task creation, but guard anyway)
    while (svc->walkie_codec_ == nullptr && !svc->walkie_stop_requested_.load())
        vTaskDelay(pdMS_TO_TICKS(20));
    if (svc->walkie_stop_requested_.load()) {
        svc->walkie_rx_task_ = nullptr;
        vTaskDelete(NULL);
    }

    // ---- atomic14-inspired continuous drain loop ----
    // Decodes 32 µ-law bytes (= 4 ms @ 8 kHz) per iteration from the PSRAM ring
    // buffer, upsamples to the codec output rate with linear interpolation, and feeds the speaker.
    const int ULAW_BLOCK           = 32;  // 4 ms @ 8 kHz
    const int SILENCE_THRESHOLD_MS = 600;
    const int IDLE_POLL_MS         = 4;

    int upsample = svc->walkie_codec_->output_sample_rate() / 8000;
    if (upsample < 1) upsample = 1;

    // Single pre-allocated output buffer (constant size, no per-frame alloc)
    std::vector<int16_t> pcm_out(ULAW_BLOCK * upsample, 0);
    uint8_t ulaw_block[ULAW_BLOCK];
    int silence_ms = 0;
    int16_t prev_sample = 0;  // for linear interpolation across blocks
    int16_t deemph_state = 0; // de-emphasis filter state

    while (!svc->walkie_stop_requested_.load()) {
        // Pause feeding the speaker while AI audio is playing
        if (svc->walkie_codec_ == nullptr ||
            Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
            if (svc->walkie_rx_active_.load()) {
                svc->walkie_rx_buf_.flush();  // discard stale audio
                svc->walkie_rx_active_.store(false);
                if (svc->on_walkie_cb_) svc->on_walkie_cb_(false);
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        int got = svc->walkie_rx_buf_.read(ulaw_block, ULAW_BLOCK);
        if (got > 0) {
            silence_ms = 0;

            if (!svc->walkie_rx_active_.load()) {
                svc->walkie_rx_active_.store(true);
                if (!svc->walkie_talkie_tx_.load()) {
                    auto display = Board::GetInstance().GetDisplay();
                    if (display) {
                        std::string name = svc->GetFriendName();
                        display->SetStatus(("📻" + name + " đang nói").c_str());
                        display->SetChatMessage("friend", ("📻 " + name + " đang nói...").c_str());
                    }
                }
                if (svc->on_walkie_cb_) svc->on_walkie_cb_(true);
            }

            // Decode µ-law → 16-bit → de-emphasis → linear interpolation upsample
            int n = 0;
            for (int i = 0; i < got; i++) {
                int16_t raw = ulaw_to_pcm16(ulaw_block[i]);
                // De-emphasis filter: inverse of TX pre-emphasis (coeff 15/16)
                int32_t deemph = (int32_t)raw + ((int32_t)deemph_state * 15 / 16);
                if (deemph > 32767) deemph = 32767;
                if (deemph < -32768) deemph = -32768;
                deemph_state = (int16_t)deemph;
                int16_t cur = (int16_t)deemph;
                // Linear interpolation between prev_sample and cur
                for (int j = 0; j < upsample; j++) {
                    int32_t interp = (int32_t)prev_sample + ((int32_t)(cur - prev_sample) * (j + 1)) / upsample;
                    pcm_out[n++] = (int16_t)interp;
                }
                prev_sample = cur;
            }
            // Zero-pad remainder of block (partial last frame)
            for (int i = n; i < (int)pcm_out.size(); i++) pcm_out[i] = 0;

            svc->walkie_codec_->OutputData(pcm_out);
        } else {
            // Ring buffer empty: pre-buffering or genuine silence
            if (svc->walkie_rx_active_.load()) {
                silence_ms += IDLE_POLL_MS;
                if (silence_ms >= SILENCE_THRESHOLD_MS) {
                    svc->walkie_rx_active_.store(false);
                    silence_ms = 0;
                    // Only restore status if TX call is not active
                    if (!svc->walkie_talkie_tx_.load()) {
                        auto display = Board::GetInstance().GetDisplay();
                        if (display) {
                            display->SetStatus("Standby");
                            std::string name = svc->GetFriendName();
                            display->SetChatMessage("friend", ("📻 " + name + " đã dừng nói").c_str());
                        }
                    }
                    if (svc->on_walkie_cb_) svc->on_walkie_cb_(false);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(IDLE_POLL_MS));
        }
    }
    svc->walkie_rx_active_.store(false);
    svc->walkie_rx_task_ = nullptr;
    vTaskDelete(NULL);
}

//=== NVS Functions ===

void FriendService::LoadFriendInfo() {
    Settings settings("friend", false);
    
    std::string mac_str = settings.GetString("friend_mac", "");
    friend_name_ = settings.GetString("friend_name", "");
    action_sync_enabled_.store(settings.GetBool("action_sync", false));
    
    // Load auto message settings
    auto_message_enabled_.store(settings.GetBool("auto_msg", false));
    int msg_interval = settings.GetInt("auto_interval", 30);
    if (msg_interval < 5) msg_interval = 5;
    if (msg_interval > 3600) msg_interval = 3600;
    auto_message_interval_sec_.store(msg_interval);
    
    // Load auto action settings
    auto_action_enabled_.store(settings.GetBool("auto_action", false));
    int action_interval = settings.GetInt("action_interval", 15);
    if (action_interval < 5) action_interval = 5;
    if (action_interval > 300) action_interval = 300;
    auto_action_interval_sec_.store(action_interval);
    
    // Load sound setting
    sound_enabled_.store(settings.GetBool("sound", true));  // Mặc định bật
    
    if (!mac_str.empty() && mac_str.length() == 17) {
        // Parse MAC string "XX:XX:XX:XX:XX:XX"
        int values[6];
        if (sscanf(mac_str.c_str(), "%02X:%02X:%02X:%02X:%02X:%02X",
                   &values[0], &values[1], &values[2],
                   &values[3], &values[4], &values[5]) == 6) {
            std::lock_guard<std::mutex> lock(friend_mutex_);
            for (int i = 0; i < 6; i++) {
                friend_mac_[i] = values[i];
            }
            is_paired_.store(true);
            
            // Add peer
            esp_now_peer_info_t peer_info = {};
            memcpy(peer_info.peer_addr, friend_mac_, 6);
            peer_info.channel = 0;
            peer_info.encrypt = false;
            esp_now_add_peer(&peer_info);
            
            ESP_LOGI(TAG, "Loaded friend info: %s (%s)", friend_name_.c_str(), mac_str.c_str());
        }
    }
}

void FriendService::SaveFriendInfo() {
    Settings settings("friend", true);
    
    std::string mac_str = GetFriendMac();
    settings.SetString("friend_mac", mac_str);
    settings.SetString("friend_name", friend_name_);
    
    ESP_LOGI(TAG, "Saved friend info: %s (%s)", friend_name_.c_str(), mac_str.c_str());
}

void FriendService::ClearFriendInfo() {
    Settings settings("friend", true);
    settings.EraseKey("friend_mac");
    settings.EraseKey("friend_name");
    
    ESP_LOGI(TAG, "Cleared friend info");
}

std::string FriendService::GenerateDeviceName() const {
    std::string mac = SystemInfo::GetMacAddress();
    // Lấy 6 ký tự cuối của MAC làm ID
    std::string short_id = mac.substr(mac.length() - 8);
    // Remove colons
    short_id.erase(std::remove(short_id.begin(), short_id.end(), ':'), short_id.end());
    
    return "Miniz-" + short_id;
}

#endif // CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT


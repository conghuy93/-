#ifndef FRIEND_MESSAGE_H
#define FRIEND_MESSAGE_H

#include <stdint.h>

// Message types cho ESP-NOW communication
enum FriendMessageType : uint8_t {
    // Pairing messages
    MSG_PAIR_BROADCAST = 0x01,    // Broadcast tìm bạn
    MSG_PAIR_RESPONSE = 0x02,     // Phản hồi đồng ý kết bạn
    MSG_PAIR_CONFIRM = 0x03,      // Xác nhận kết bạn thành công
    MSG_UNPAIR = 0x04,            // Hủy kết bạn
    
    // Communication messages
    MSG_EMOJI = 0x10,             // Gửi emoji/emotion
    MSG_TEXT = 0x11,              // Gửi tin nhắn text
    MSG_VOICE_START = 0x12,       // Bắt đầu voice message
    MSG_VOICE_DATA = 0x13,        // Voice data chunk
    MSG_VOICE_END = 0x14,         // Kết thúc voice
    
    // Action sync messages
    MSG_ACTION = 0x20,            // Gửi lệnh động tác
    MSG_ACTION_SYNC = 0x21,       // Đồng bộ động tác real-time
    
    // Status messages
    MSG_HEARTBEAT = 0x30,         // Ping/heartbeat
    MSG_STATUS = 0x31,            // Online/offline status
};

// Action IDs - map với Otto movements
enum FriendActionId : uint8_t {
    FR_ACTION_NONE = 0,
    FR_ACTION_HOME = 1,
    FR_ACTION_WALK = 2,
    FR_ACTION_TURN = 3,
    FR_ACTION_JUMP = 4,
    FR_ACTION_SWING = 5,
    FR_ACTION_MOONWALK = 6,
    FR_ACTION_BEND = 7,
    FR_ACTION_SHAKE_LEG = 8,
    FR_ACTION_UP_DOWN = 9,
    FR_ACTION_TIPTOE_SWING = 10,
    FR_ACTION_JITTER = 11,
    FR_ACTION_ASCENDING_TURN = 12,
    FR_ACTION_CRUSAITO = 13,
    FR_ACTION_FLAPPING = 14,
    FR_ACTION_HANDS_UP = 15,
    FR_ACTION_HANDS_DOWN = 16,
    FR_ACTION_HAND_WAVE = 17,
    FR_ACTION_STOP = 18,
    FR_ACTION_MOVE_FWD = 19,
    FR_ACTION_MOVE_BWD = 20,
    FR_ACTION_TURN_LEFT = 21,
    FR_ACTION_TURN_RIGHT = 22,
    FR_ACTION_SPIN = 23,
};

// Pack structures để đảm bảo alignment
#pragma pack(push, 1)

// Header chung cho tất cả messages
struct FriendMessageHeader {
    uint8_t type;           // FriendMessageType
    uint8_t seq;            // Sequence number (0-255)
    uint16_t payload_len;   // Length of payload
};

// Pairing broadcast payload
struct PairBroadcastPayload {
    char device_name[32];   // Tên thiết bị (vd: "Otto-ABC123")
    uint8_t device_type;    // Loại thiết bị (1=Otto, 2=Other)
    uint8_t version;        // Protocol version
};

// Emoji payload
struct EmojiPayload {
    char emotion[32];       // Tên emotion (vd: "happy", "wave", "love")
};

// Text message payload
struct TextPayload {
    uint8_t text_len;       // Độ dài text
    char text[200];         // Nội dung tin nhắn (UTF-8)
};

// Action payload
struct ActionPayload {
    uint8_t action_id;      // FriendActionId
    int16_t steps;          // Số bước
    int16_t speed;          // Tốc độ (ms period)
    int16_t direction;      // Hướng (-1, 0, 1)
    int16_t amount;         // Mức độ/biên độ
};

// Voice data payload
struct VoiceDataPayload {
    uint16_t chunk_id;      // ID của chunk (để reassemble)
    uint16_t data_len;      // Độ dài data
    uint8_t opus_data[220]; // OPUS encoded audio (max ~220 bytes to fit in 250 ESP-NOW limit)
};

// Heartbeat payload
struct HeartbeatPayload {
    uint32_t timestamp;     // Timestamp (ms từ boot)
    uint8_t battery;        // Battery level (0-100)
    uint8_t status;         // Device status flags
};

// Full message structure (max 250 bytes for ESP-NOW)
struct FriendMessage {
    FriendMessageHeader header;
    union {
        PairBroadcastPayload pair_broadcast;
        EmojiPayload emoji;
        TextPayload text;
        ActionPayload action;
        VoiceDataPayload voice;
        HeartbeatPayload heartbeat;
        uint8_t raw[244];   // Raw payload buffer
    } payload;
};

#pragma pack(pop)

// Kiểm tra kích thước message không vượt quá giới hạn ESP-NOW (250 bytes)
static_assert(sizeof(FriendMessage) <= 250, "FriendMessage exceeds ESP-NOW max payload size!");

#endif // FRIEND_MESSAGE_H


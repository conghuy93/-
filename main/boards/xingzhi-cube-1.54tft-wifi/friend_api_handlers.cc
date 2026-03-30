// Friend Connect API Handlers
// Tích hợp vào web_settings_service.cc

#include "sdkconfig.h"

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT

#include <esp_http_server.h>
#include <esp_log.h>
#include <cJSON.h>
#include "friend_service.h"
#include "friend_connect_page.h"
#include "friend_api_handlers.h"


#define TAG "FriendWebAPI"

namespace friend_connect {

// ============================================================================
// Page Handler
// ============================================================================

esp_err_t HandleFriendPage(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, FRIEND_CONNECT_PAGE_SOURCE, strlen(FRIEND_CONNECT_PAGE_SOURCE));
}

// ============================================================================
// API Handlers
// ============================================================================

// GET /api/friend/status - Lấy trạng thái Friend Connect
esp_err_t HandleFriendStatus(httpd_req_t *req) {
    auto& svc = FriendService::GetInstance();
    std::string json = svc.GetStatusJson();
    
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json.c_str(), json.length());
}

// POST /api/friend/enable - Bật/tắt Friend Connect / Action Sync / Auto Message / Auto Action / Sound
esp_err_t HandleFriendEnable(httpd_req_t *req) {
    char buf[256];
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return ESP_FAIL;
    }
    buf[ret] = '\0';
    
    cJSON* root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }
    
    auto& svc = FriendService::GetInstance();
    
    // Kiểm tra xem đây là toggle gì
    cJSON* action_sync = cJSON_GetObjectItem(root, "action_sync");
    cJSON* auto_message = cJSON_GetObjectItem(root, "auto_message");
    cJSON* auto_action = cJSON_GetObjectItem(root, "auto_action");
    cJSON* sound = cJSON_GetObjectItem(root, "sound");
    cJSON* enabled = cJSON_GetObjectItem(root, "enabled");
    cJSON* interval = cJSON_GetObjectItem(root, "interval");
    
    if (cJSON_IsTrue(action_sync)) {
        // Toggle Action Sync
        if (cJSON_IsBool(enabled)) {
            svc.SetActionSyncEnabled(cJSON_IsTrue(enabled));
        }
    } else if (cJSON_IsTrue(auto_message)) {
        // Toggle/Configure Auto Message (emoji/text)
        if (cJSON_IsBool(enabled)) {
            svc.SetAutoMessageEnabled(cJSON_IsTrue(enabled));
        }
        if (cJSON_IsNumber(interval)) {
            svc.SetAutoMessageInterval(interval->valueint);
        }
    } else if (cJSON_IsTrue(auto_action)) {
        // Toggle/Configure Auto Action (dance moves)
        if (cJSON_IsBool(enabled)) {
            svc.SetAutoActionEnabled(cJSON_IsTrue(enabled));
        }
        if (cJSON_IsNumber(interval)) {
            svc.SetAutoActionInterval(interval->valueint);
        }
    } else if (cJSON_IsTrue(sound)) {
        // Toggle Sound
        if (cJSON_IsBool(enabled)) {
            svc.SetSoundEnabled(cJSON_IsTrue(enabled));
        }
    } else {
        // Toggle Friend Connect service
        if (cJSON_IsBool(enabled)) {
            svc.SetEnabled(cJSON_IsTrue(enabled));
        }
    }
    
    cJSON_Delete(root);
    
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"success\":true}", 16);
}

// POST /api/friend/pair - Bắt đầu/dừng tìm bạn
esp_err_t HandleFriendPair(httpd_req_t *req) {
    char buf[128];
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return ESP_FAIL;
    }
    buf[ret] = '\0';
    
    cJSON* root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }
    
    auto& svc = FriendService::GetInstance();
    cJSON* start = cJSON_GetObjectItem(root, "start");
    
    if (cJSON_IsTrue(start)) {
        if (!svc.IsEnabled()) {
            cJSON_Delete(root);
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_send(req, "{\"success\":false,\"error\":\"Friend Connect is disabled\"}", -1);
        }
        
        if (svc.IsPaired()) {
            cJSON_Delete(root);
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_send(req, "{\"success\":false,\"error\":\"Already paired\"}", -1);
        }
        
        svc.StartPairing(60);  // 60 seconds timeout
    } else {
        svc.StopPairing();
    }
    
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"success\":true}", 16);
}

// POST /api/friend/unpair - Hủy kết bạn
esp_err_t HandleFriendUnpair(httpd_req_t *req) {
    FriendService::GetInstance().Unpair();
    
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"success\":true}", 16);
}

// POST /api/friend/emoji - Gửi emoji
esp_err_t HandleFriendSendEmoji(httpd_req_t *req) {
    char buf[128];
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return ESP_FAIL;
    }
    buf[ret] = '\0';
    
    cJSON* root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }
    
    bool success = false;
    cJSON* emotion = cJSON_GetObjectItem(root, "emotion");
    if (cJSON_IsString(emotion)) {
        success = FriendService::GetInstance().SendEmoji(emotion->valuestring);
    }
    cJSON_Delete(root);
    
    httpd_resp_set_type(req, "application/json");
    if (success) {
        return httpd_resp_send(req, "{\"success\":true}", 16);
    } else {
        return httpd_resp_send(req, "{\"success\":false,\"error\":\"Friend not online\"}", -1);
    }
}

// POST /api/friend/text - Gửi tin nhắn
esp_err_t HandleFriendSendText(httpd_req_t *req) {
    char buf[300];
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return ESP_FAIL;
    }
    buf[ret] = '\0';
    
    cJSON* root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }
    
    bool success = false;
    cJSON* text = cJSON_GetObjectItem(root, "text");
    if (cJSON_IsString(text)) {
        success = FriendService::GetInstance().SendText(text->valuestring);
    }
    cJSON_Delete(root);
    
    httpd_resp_set_type(req, "application/json");
    if (success) {
        return httpd_resp_send(req, "{\"success\":true}", 16);
    } else {
        return httpd_resp_send(req, "{\"success\":false,\"error\":\"Friend not online\"}", -1);
    }
}

// POST /api/friend/action - Gửi động tác
esp_err_t HandleFriendSendAction(httpd_req_t *req) {
    char buf[256];
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return ESP_FAIL;
    }
    buf[ret] = '\0';
    
    cJSON* root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }
    
    int action_id = 0, steps = 4, speed = 1000, direction = 1, amount = 20;
    
    cJSON* item;
    item = cJSON_GetObjectItem(root, "action_id");
    if (cJSON_IsNumber(item)) action_id = item->valueint;
    
    item = cJSON_GetObjectItem(root, "steps");
    if (cJSON_IsNumber(item)) steps = item->valueint;
    
    item = cJSON_GetObjectItem(root, "speed");
    if (cJSON_IsNumber(item)) speed = item->valueint;
    
    item = cJSON_GetObjectItem(root, "direction");
    if (cJSON_IsNumber(item)) direction = item->valueint;
    
    item = cJSON_GetObjectItem(root, "amount");
    if (cJSON_IsNumber(item)) amount = item->valueint;
    
    cJSON_Delete(root);
    
    bool success = FriendService::GetInstance().SendAction(action_id, steps, speed, direction, amount);
    
    httpd_resp_set_type(req, "application/json");
    if (success) {
        return httpd_resp_send(req, "{\"success\":true}", 16);
    } else {
        return httpd_resp_send(req, "{\"success\":false,\"error\":\"Friend not online\"}", -1);
    }
}

// GET /api/friend/history - Lấy lịch sử tin nhắn
esp_err_t HandleFriendHistory(httpd_req_t *req) {
    // Placeholder - sẽ implement sau khi có message history trong FriendService
    const char* json = "{\"messages\":[]}";
    
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, strlen(json));
}

// POST /api/friend/rename - Đổi tên bạn
esp_err_t HandleFriendRename(httpd_req_t *req) {
    char buf[128];
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return ESP_FAIL;
    }
    buf[ret] = '\0';

    cJSON* root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    bool success = false;
    cJSON* name = cJSON_GetObjectItem(root, "name");
    if (cJSON_IsString(name) && name->valuestring && name->valuestring[0] != '\0') {
        FriendService::GetInstance().SetFriendName(name->valuestring);
        success = true;
    }
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    if (success) {
        return httpd_resp_send(req, "{\"success\":true}", 16);
    } else {
        return httpd_resp_send(req, "{\"success\":false,\"error\":\"Tên không hợp lệ\"}", -1);
    }
}

// POST /api/friend/walkie/start - Bắt đầu PTT (giữ nút để nói)
esp_err_t HandleWalkieStart(httpd_req_t *req) {
    FriendService::GetInstance().StartWalkieTalkie();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"success\":true}", 16);
}

// POST /api/friend/walkie/stop - Dừng PTT (thả nút)
esp_err_t HandleWalkieStop(httpd_req_t *req) {
    FriendService::GetInstance().StopWalkieTalkie();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"success\":true}", 16);
}

// GET /api/friend/walkie/status - Trạng thái walkie (tx/rx)
esp_err_t HandleWalkieStatus(httpd_req_t *req) {
    auto& svc = FriendService::GetInstance();
    char json[64];
    snprintf(json, sizeof(json), "{\"tx\":%s,\"rx\":%s}",
        svc.IsWalkieTalkieActive() ? "true" : "false",
        svc.IsWalkieRxActive()     ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, strlen(json));
}

} // namespace friend_connect

// ============================================================================
// Register All Friend Connect Routes (Helper function)
// ============================================================================

void RegisterFriendConnectRoutes(httpd_handle_t server) {
    ESP_LOGI(TAG, "Registering Friend Connect routes...");
    
    // Page route
    httpd_uri_t page_uri = {
        .uri = "/friend",
        .method = HTTP_GET,
        .handler = friend_connect::HandleFriendPage,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &page_uri);
    
    // API routes
    httpd_uri_t status_uri = {
        .uri = "/api/friend/status",
        .method = HTTP_GET,
        .handler = friend_connect::HandleFriendStatus,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &status_uri);
    
    httpd_uri_t enable_uri = {
        .uri = "/api/friend/enable",
        .method = HTTP_POST,
        .handler = friend_connect::HandleFriendEnable,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &enable_uri);
    
    httpd_uri_t pair_uri = {
        .uri = "/api/friend/pair",
        .method = HTTP_POST,
        .handler = friend_connect::HandleFriendPair,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &pair_uri);
    
    httpd_uri_t unpair_uri = {
        .uri = "/api/friend/unpair",
        .method = HTTP_POST,
        .handler = friend_connect::HandleFriendUnpair,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &unpair_uri);
    
    httpd_uri_t send_emoji_uri = {
        .uri = "/api/friend/emoji",
        .method = HTTP_POST,
        .handler = friend_connect::HandleFriendSendEmoji,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &send_emoji_uri);
    
    httpd_uri_t send_text_uri = {
        .uri = "/api/friend/text",
        .method = HTTP_POST,
        .handler = friend_connect::HandleFriendSendText,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &send_text_uri);
    
    httpd_uri_t send_action_uri = {
        .uri = "/api/friend/action",
        .method = HTTP_POST,
        .handler = friend_connect::HandleFriendSendAction,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &send_action_uri);
    
    httpd_uri_t history_uri = {
        .uri = "/api/friend/history",
        .method = HTTP_GET,
        .handler = friend_connect::HandleFriendHistory,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &history_uri);

    httpd_uri_t rename_uri = {
        .uri = "/api/friend/rename",
        .method = HTTP_POST,
        .handler = friend_connect::HandleFriendRename,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &rename_uri);

    httpd_uri_t walkie_start_uri = {
        .uri = "/api/friend/walkie/start",
        .method = HTTP_POST,
        .handler = friend_connect::HandleWalkieStart,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &walkie_start_uri);

    httpd_uri_t walkie_stop_uri = {
        .uri = "/api/friend/walkie/stop",
        .method = HTTP_POST,
        .handler = friend_connect::HandleWalkieStop,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &walkie_stop_uri);

    httpd_uri_t walkie_status_uri = {
        .uri = "/api/friend/walkie/status",
        .method = HTTP_GET,
        .handler = friend_connect::HandleWalkieStatus,
        .user_ctx = nullptr
    };
    httpd_register_uri_handler(server, &walkie_status_uri);
    
    ESP_LOGI(TAG, "Friend Connect routes registered successfully");
}

#endif // CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT

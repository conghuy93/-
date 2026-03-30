// Friend Connect API Handlers Header
#ifndef FRIEND_API_HANDLERS_H
#define FRIEND_API_HANDLERS_H

#include "sdkconfig.h"

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT

#include <esp_http_server.h>

namespace friend_connect {

/**
 * @brief Handler cho trang Friend Connect
 */
esp_err_t HandleFriendPage(httpd_req_t *req);

/**
 * @brief Handler lấy trạng thái Friend Connect
 */
esp_err_t HandleFriendStatus(httpd_req_t *req);

/**
 * @brief Handler bật/tắt Friend Connect
 */
esp_err_t HandleFriendEnable(httpd_req_t *req);

/**
 * @brief Handler bắt đầu/dừng pairing
 */
esp_err_t HandleFriendPair(httpd_req_t *req);

/**
 * @brief Handler hủy kết bạn
 */
esp_err_t HandleFriendUnpair(httpd_req_t *req);

/**
 * @brief Handler gửi emoji đến bạn
 */
esp_err_t HandleFriendSendEmoji(httpd_req_t *req);

/**
 * @brief Handler gửi tin nhắn đến bạn
 */
esp_err_t HandleFriendSendText(httpd_req_t *req);

/**
 * @brief Handler gửi action đồng bộ đến bạn
 */
esp_err_t HandleFriendSendAction(httpd_req_t *req);

/**
 * @brief Handler lấy lịch sử tin nhắn
 */
esp_err_t HandleFriendHistory(httpd_req_t *req);

/**
 * @brief Handler đổi tên bạn
 */
esp_err_t HandleFriendRename(httpd_req_t *req);

/**
 * @brief Handler bắt đầu PTT (walkie-talkie)
 */
esp_err_t HandleWalkieStart(httpd_req_t *req);

/**
 * @brief Handler dừng PTT (walkie-talkie)
 */
esp_err_t HandleWalkieStop(httpd_req_t *req);

/**
 * @brief GET trạng thái walkie (tx/rx)
 */
esp_err_t HandleWalkieStatus(httpd_req_t *req);

} // namespace friend_connect

/**
 * @brief Đăng ký tất cả routes cho Friend Connect
 * 
 * Gọi hàm này trong WebSettingsService::Start() sau khi tạo HTTP server.
 * 
 * Routes được đăng ký:
 * - GET  /friend              - Trang Friend Connect
 * - GET  /api/friend/status   - Lấy trạng thái
 * - POST /api/friend/enable   - Bật/tắt
 * - POST /api/friend/pair     - Bắt đầu/dừng tìm bạn
 * - POST /api/friend/unpair   - Hủy kết bạn
 * - POST /api/friend/emoji    - Gửi emoji
 * - POST /api/friend/text     - Gửi tin nhắn
 * - POST /api/friend/action   - Gửi động tác
 * - GET  /api/friend/history  - Lấy lịch sử
 * 
 * @param server HTTP server handle
 */
void RegisterFriendConnectRoutes(httpd_handle_t server);

#endif // CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT

#endif // FRIEND_API_HANDLERS_H

// Friend Connect Page - Trang điều khiển kết bạn riêng biệt
// Tích hợp vào web_settings_service.cc

#ifndef FRIEND_CONNECT_PAGE_H
#define FRIEND_CONNECT_PAGE_H

#include "sdkconfig.h"

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT

// Friend Connect Page HTML
static const char FRIEND_CONNECT_PAGE_SOURCE[] = R"HTML(
<!DOCTYPE html>
<html>
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0, maximum-scale=1.0, user-scalable=no">
    <meta name="apple-mobile-web-app-capable" content="yes">
    <meta name="apple-mobile-web-app-status-bar-style" content="black-translucent">
    <meta name="apple-mobile-web-app-title" content="Friend Connect">
    <title>🤝 Friend Connect</title>
    <style>
        * { box-sizing: border-box; margin: 0; padding: 0; -webkit-tap-highlight-color: transparent; }
        body {
            font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, 'Helvetica Neue', Arial, sans-serif;
            background: linear-gradient(135deg, #f093fb 0%, #f5576c 100%);
            min-height: 100vh;
            padding: 10px;
            padding-bottom: env(safe-area-inset-bottom);
            -webkit-font-smoothing: antialiased;
        }
        .container {
            max-width: 600px;
            margin: 0 auto;
            background: white;
            border-radius: 16px;
            padding: 20px;
            box-shadow: 0 10px 40px rgba(0,0,0,0.2);
        }
        h1 {
            color: #f5576c;
            text-align: center;
            margin-bottom: 20px;
            font-size: 24px;
            background: linear-gradient(135deg, #f093fb 0%, #f5576c 100%);
            -webkit-background-clip: text;
            -webkit-text-fill-color: transparent;
            background-clip: text;
        }
        .back-link {
            display: inline-block;
            margin-bottom: 15px;
            color: #f5576c;
            text-decoration: none;
            font-size: 14px;
            transition: all 0.3s;
        }
        .back-link:hover { color: #f093fb; }
        
        /* Status Card */
        .status-card {
            background: linear-gradient(135deg, #ffecd2 0%, #fcb69f 100%);
            border-radius: 12px;
            padding: 20px;
            margin-bottom: 20px;
            text-align: center;
        }
        .status-icon {
            font-size: 48px;
            margin-bottom: 10px;
        }
        .status-text {
            font-size: 18px;
            font-weight: bold;
            color: #333;
        }
        .status-detail {
            font-size: 14px;
            color: #666;
            margin-top: 5px;
        }
        
        /* Enable Toggle */
        .enable-section {
            background: #f8f9fa;
            border-radius: 12px;
            padding: 15px;
            margin-bottom: 20px;
            display: flex;
            align-items: center;
            justify-content: space-between;
        }
        .enable-label {
            font-weight: bold;
            color: #333;
        }
        .toggle-switch {
            position: relative;
            display: inline-block;
            width: 56px;
            height: 30px;
        }
        .toggle-switch input {
            opacity: 0;
            width: 0;
            height: 0;
        }
        .toggle-slider {
            position: absolute;
            cursor: pointer;
            top: 0;
            left: 0;
            right: 0;
            bottom: 0;
            background-color: #ccc;
            transition: 0.3s;
            border-radius: 30px;
        }
        .toggle-slider:before {
            position: absolute;
            content: "";
            height: 24px;
            width: 24px;
            left: 3px;
            bottom: 3px;
            background-color: white;
            transition: 0.3s;
            border-radius: 50%;
            box-shadow: 0 2px 4px rgba(0,0,0,0.2);
        }
        .toggle-switch input:checked + .toggle-slider {
            background: linear-gradient(135deg, #f093fb 0%, #f5576c 100%);
        }
        .toggle-switch input:checked + .toggle-slider:before {
            transform: translateX(26px);
        }
        
        /* Friend Info */
        .friend-info {
            background: #e8f5e9;
            border-radius: 12px;
            padding: 15px;
            margin-bottom: 20px;
            display: none;
        }
        .friend-info.show { display: block; }
        .friend-info h3 {
            color: #2e7d32;
            margin-bottom: 10px;
            font-size: 16px;
        }
        .friend-detail {
            display: flex;
            justify-content: space-between;
            padding: 8px 0;
            border-bottom: 1px solid rgba(0,0,0,0.1);
        }
        .friend-detail:last-child { border-bottom: none; }
        .friend-label { color: #666; }
        .friend-value { font-weight: bold; color: #333; }
        .online-badge {
            display: inline-block;
            padding: 3px 10px;
            border-radius: 12px;
            font-size: 12px;
            font-weight: bold;
        }
        .online-badge.online { background: #4caf50; color: white; }
        .online-badge.offline { background: #9e9e9e; color: white; }
        
        /* Action Buttons */
        .action-buttons {
            display: flex;
            gap: 10px;
            margin-bottom: 20px;
            flex-wrap: wrap;
        }
        .btn {
            flex: 1;
            min-width: 120px;
            padding: 14px 20px;
            border: none;
            border-radius: 10px;
            font-size: 14px;
            font-weight: bold;
            cursor: pointer;
            transition: all 0.3s;
            display: flex;
            align-items: center;
            justify-content: center;
            gap: 8px;
        }
        .btn:active { transform: scale(0.95); }
        .btn-primary {
            background: linear-gradient(135deg, #f093fb 0%, #f5576c 100%);
            color: white;
        }
        .btn-secondary {
            background: #6c757d;
            color: white;
        }
        .btn-danger {
            background: linear-gradient(135deg, #ff416c 0%, #ff4b2b 100%);
            color: white;
        }
        .btn-success {
            background: linear-gradient(135deg, #11998e 0%, #38ef7d 100%);
            color: white;
        }
        .btn:disabled {
            opacity: 0.5;
            cursor: not-allowed;
        }
        
        /* Section Card */
        .section-card {
            background: #f8f9fa;
            border-radius: 12px;
            padding: 15px;
            margin-bottom: 15px;
        }
        .section-card h3 {
            color: #f5576c;
            margin-bottom: 15px;
            font-size: 16px;
            display: flex;
            align-items: center;
            gap: 8px;
        }
        
        /* Emoji Grid */
        .emoji-grid {
            display: grid;
            grid-template-columns: repeat(5, 1fr);
            gap: 8px;
        }
        .emoji-btn {
            aspect-ratio: 1;
            font-size: 28px;
            border: 2px solid #e0e0e0;
            border-radius: 12px;
            background: white;
            cursor: pointer;
            transition: all 0.2s;
            display: flex;
            align-items: center;
            justify-content: center;
        }
        .emoji-btn:hover {
            border-color: #f5576c;
            transform: scale(1.1);
            box-shadow: 0 4px 12px rgba(245, 87, 108, 0.3);
        }
        .emoji-btn:active {
            transform: scale(0.95);
        }
        
        /* Message Input */
        .message-input {
            display: flex;
            gap: 10px;
        }
        .message-input input {
            flex: 1;
            padding: 12px 15px;
            border: 2px solid #e0e0e0;
            border-radius: 10px;
            font-size: 14px;
            transition: border-color 0.3s;
        }
        .message-input input:focus {
            outline: none;
            border-color: #f5576c;
        }
        
        /* Action Sync */
        .action-sync-toggle {
            display: flex;
            align-items: center;
            justify-content: space-between;
            margin-bottom: 15px;
            padding: 10px;
            background: white;
            border-radius: 8px;
        }
        
        /* Dance Buttons */
        .dance-grid {
            display: grid;
            grid-template-columns: repeat(3, 1fr);
            gap: 8px;
        }
        .dance-btn {
            padding: 12px 8px;
            border: none;
            border-radius: 10px;
            font-size: 12px;
            font-weight: bold;
            cursor: pointer;
            background: linear-gradient(135deg, #667eea 0%, #764ba2 100%);
            color: white;
            transition: all 0.2s;
        }
        .dance-btn:hover {
            transform: translateY(-2px);
            box-shadow: 0 4px 12px rgba(102, 126, 234, 0.4);
        }
        .dance-btn:active {
            transform: scale(0.95);
        }
        
        /* Toast Notification */
        .toast {
            position: fixed;
            bottom: 20px;
            left: 50%;
            transform: translateX(-50%) translateY(100px);
            background: #333;
            color: white;
            padding: 12px 24px;
            border-radius: 25px;
            font-size: 14px;
            opacity: 0;
            transition: all 0.3s;
            z-index: 1000;
        }
        .toast.show {
            transform: translateX(-50%) translateY(0);
            opacity: 1;
        }
        .toast.success { background: #4caf50; }
        .toast.error { background: #f44336; }
        
        /* Loading Spinner */
        .spinner {
            display: inline-block;
            width: 20px;
            height: 20px;
            border: 3px solid rgba(255,255,255,0.3);
            border-radius: 50%;
            border-top-color: white;
            animation: spin 1s ease-in-out infinite;
        }
        @keyframes spin {
            to { transform: rotate(360deg); }
        }
        
        /* Pairing Animation */
        .pairing-animation {
            display: none;
            text-align: center;
            padding: 20px;
        }
        .pairing-animation.show { display: block; }
        .pairing-icon {
            font-size: 64px;
            animation: pulse 1.5s ease-in-out infinite;
        }
        @keyframes pulse {
            0%, 100% { transform: scale(1); }
            50% { transform: scale(1.1); }
        }
        .pairing-text {
            font-size: 16px;
            color: #666;
            margin-top: 10px;
        }
        
        /* Received Message */
        .received-message {
            background: #e3f2fd;
            border-left: 4px solid #2196f3;
            border-radius: 8px;
            padding: 12px;
            margin-top: 15px;
            display: none;
        }
        .received-message.show { display: block; }
        .received-header {
            font-size: 12px;
            color: #1976d2;
            margin-bottom: 5px;
        }
        .received-content {
            font-size: 16px;
            color: #333;
        }
    </style>
</head>
<body>
    <div class="container">
        <a href="/" class="back-link">← Quay lại Settings</a>
        <h1>🤝 Friend Connect</h1>
        
        <!-- Status Card -->
        <div class="status-card" id="status-card">
            <div class="status-icon" id="status-icon">🔗</div>
            <div class="status-text" id="status-text">Đang tải...</div>
            <div class="status-detail" id="status-detail"></div>
        </div>
        
        <!-- Enable Toggle -->
        <div class="enable-section">
            <span class="enable-label">🔌 Bật Friend Connect</span>
            <label class="toggle-switch">
                <input type="checkbox" id="enable-toggle" onchange="toggleEnable()">
                <span class="toggle-slider"></span>
            </label>
        </div>
        
        <!-- Friend Info (shown when paired) -->
        <div class="friend-info" id="friend-info">
            <h3>👤 Thông Tin Bạn</h3>
            <div class="friend-detail">
                <span class="friend-label">Tên:</span>
                <span class="friend-value" id="friend-name">-</span>
                <button style="background:none;border:none;cursor:pointer;font-size:15px;padding:0 4px;vertical-align:middle;" title="Đổi tên" onclick="showRenameInput()">✏️</button>
            </div>
            <!-- Rename input row -->
            <div id="rename-row" style="display:none;align-items:center;gap:6px;margin-top:6px;margin-bottom:4px;">
                <input type="text" id="rename-input" maxlength="32"
                    style="flex:1;padding:6px 10px;border:1px solid #bbb;border-radius:8px;font-size:14px;outline:none;"
                    placeholder="Nhập tên mới..."
                    onkeydown="if(event.key==='Enter')renameFriend();else if(event.key==='Escape')hideRenameInput();">
                <button onclick="renameFriend()"
                    style="padding:6px 10px;background:#43a047;color:#fff;border:none;border-radius:8px;cursor:pointer;font-size:14px;">✔</button>
                <button onclick="hideRenameInput()"
                    style="padding:6px 10px;background:#e0e0e0;color:#333;border:none;border-radius:8px;cursor:pointer;font-size:14px;">✖</button>
            </div>
            <div class="friend-detail">
                <span class="friend-label">MAC:</span>
                <span class="friend-value" id="friend-mac">-</span>
            </div>
            <div class="friend-detail">
                <span class="friend-label">Trạng thái:</span>
                <span class="friend-value">
                    <span class="online-badge" id="friend-online">Offline</span>
                </span>
            </div>
        </div>
        
        <!-- Pairing Animation -->
        <div class="pairing-animation" id="pairing-animation">
            <div class="pairing-icon">📡</div>
            <div class="pairing-text">Đang tìm bạn...<br>Hãy bật "Tìm Bạn" trên thiết bị khác!</div>
        </div>
        
        <!-- Action Buttons -->
        <div class="action-buttons" id="action-buttons">
            <button class="btn btn-primary" id="btn-pair" onclick="startPairing()">
                🔍 Tìm Bạn
            </button>
            <button class="btn btn-secondary" id="btn-stop-pair" onclick="stopPairing()" style="display:none;">
                ⏹️ Dừng Tìm
            </button>
            <button class="btn btn-danger" id="btn-unpair" onclick="unpair()" style="display:none;">
                💔 Hủy Kết Bạn
            </button>
        </div>
        
        <!-- Communication Section (shown when paired & online) -->
        <div id="communication-section" style="display:none;">
            
            <!-- Walkie-Talkie -->
            <div class="section-card" id="walkie-section">
                <h3>📻 Bộ Đàm</h3>

                <!-- Call toggle button -->
                <div style="text-align:center;margin-bottom:14px;">
                    <button id="btn-call"
                        style="width:90px;height:90px;border-radius:50%;border:none;cursor:pointer;font-size:34px;font-weight:700;background:linear-gradient(135deg,#43a047,#1b5e20);color:#fff;box-shadow:0 4px 16px rgba(0,0,0,.25);transition:background .2s,transform .1s;touch-action:manipulation;"
                        onclick="toggleCall()">
                        📞
                    </button>
                    <div id="call-label" style="margin-top:8px;font-size:14px;font-weight:600;color:#43a047;">Gọi bộ đàm</div>
                </div>

                <!-- RX indicator -->
                <div id="walkie-rx-bar" style="display:none;text-align:center;padding:6px 12px;background:#e3f2fd;border-radius:8px;font-size:13px;color:#1565c0;margin-bottom:10px;">
                    📶 Đang nhận tiếng từ bạn...
                </div>

                <!-- Divider -->
                <div style="border-top:1px solid #eee;margin:10px 0;"></div>
                <p style="font-size:12px;color:#888;margin:0 0 8px;text-align:center;">Hoặc giữ để nói ngay:</p>

                <!-- Hold-to-talk PTT -->
                <button id="btn-ptt"
                    style="width:100%;padding:14px 0;font-size:16px;font-weight:700;background:#1976d2;color:#fff;border:none;border-radius:10px;cursor:pointer;user-select:none;-webkit-user-select:none;touch-action:none;"
                    onmousedown="startPTT(event)" onmouseup="stopPTT(event)" onmouseleave="stopPTT(event)"
                    ontouchstart="startPTT(event)" ontouchend="stopPTT(event)">
                    🎙️ Giữ để nói
                </button>
                <div id="ptt-status" style="margin-top:6px;font-size:13px;color:#888;min-height:18px;text-align:center;"></div>
            </div>
            <div class="section-card">
                <h3>😊 Gửi Emoji</h3>
                <div class="emoji-grid">
                    <button class="emoji-btn" onclick="sendEmoji('happy')" title="Vui vẻ">😊</button>
                    <button class="emoji-btn" onclick="sendEmoji('love')" title="Yêu thương">❤️</button>
                    <button class="emoji-btn" onclick="sendEmoji('wave')" title="Vẫy tay">👋</button>
                    <button class="emoji-btn" onclick="sendEmoji('laugh')" title="Cười lớn">😂</button>
                    <button class="emoji-btn" onclick="sendEmoji('sad')" title="Buồn">😢</button>
                    <button class="emoji-btn" onclick="sendEmoji('angry')" title="Giận">😠</button>
                    <button class="emoji-btn" onclick="sendEmoji('surprised')" title="Ngạc nhiên">😮</button>
                    <button class="emoji-btn" onclick="sendEmoji('sleep')" title="Ngủ">😴</button>
                    <button class="emoji-btn" onclick="sendEmoji('cool')" title="Cool">😎</button>
                    <button class="emoji-btn" onclick="sendEmoji('thinking')" title="Suy nghĩ">🤔</button>
                    <button class="emoji-btn" onclick="sendEmoji('heart_eyes')" title="Thích">😍</button>
                    <button class="emoji-btn" onclick="sendEmoji('star')" title="Tuyệt vời">⭐</button>
                    <button class="emoji-btn" onclick="sendEmoji('fire')" title="Hot">🔥</button>
                    <button class="emoji-btn" onclick="sendEmoji('party')" title="Party">🎉</button>
                    <button class="emoji-btn" onclick="sendEmoji('music')" title="Nhạc">🎵</button>
                </div>
            </div>
            
            <!-- Send Message -->
            <div class="section-card">
                <h3>💬 Gửi Tin Nhắn</h3>
                <div class="message-input">
                    <input type="text" id="message-input" placeholder="Nhập tin nhắn..." maxlength="200"
                           onkeypress="if(event.key==='Enter')sendMessage()">
                    <button class="btn btn-primary" onclick="sendMessage()" style="min-width:auto;flex:0;">
                        📤
                    </button>
                </div>
                
                <!-- Received Message -->
                <div class="received-message" id="received-message">
                    <div class="received-header">📨 Tin nhắn từ bạn:</div>
                    <div class="received-content" id="received-content"></div>
                </div>
            </div>
            
            <!-- Action Sync -->
            <div class="section-card">
                <h3>🕺 Đồng Bộ Động Tác</h3>
                <div class="action-sync-toggle">
                    <span>Tự động đồng bộ khi làm động tác</span>
                    <label class="toggle-switch">
                        <input type="checkbox" id="action-sync-toggle" onchange="toggleActionSync()">
                        <span class="toggle-slider"></span>
                    </label>
                </div>
                <p style="font-size:12px;color:#666;margin-bottom:10px;">⚠️ Khi bật, động tác bạn thực hiện sẽ tự động gửi cho bạn bè.</p>
                <div class="dance-grid">
                    <button class="dance-btn" onclick="sendAction(19, 1500, 0)">⬆️ Tiến</button>
                    <button class="dance-btn" onclick="sendAction(20, 1500, 0)">⬇️ Lùi</button>
                    <button class="dance-btn" onclick="sendAction(21, 0, 600)">↰ Trái</button>
                    <button class="dance-btn" onclick="sendAction(22, 0, 600)">↱ Phải</button>
                    <button class="dance-btn" onclick="sendAction(23, 1500, 60)">🔃 Xoay</button>
                    <button class="dance-btn" onclick="sendAction(2, 4, 1000)">🚶 Đi Bộ</button>
                    <button class="dance-btn" onclick="sendAction(3, 4, 1000)">🔄 Lăn Xe</button>
                    <button class="dance-btn" onclick="sendAction(17, 2, 1000)">👋 Vẫy Tay</button>
                    <button class="dance-btn" onclick="sendAction(15, 1, 1000)">🙌 Giơ Tay</button>
                </div>
            </div>
            
            <!-- Auto Message Section - EMOJI/TIN NHẮN -->
            <div class="section-card">
                <h3>💬 Tự Động Gửi Emoji/Tin Nhắn</h3>
                <p style="font-size:12px;color:#666;margin-bottom:15px;">
                    Robot sẽ tự động gửi emoji và tin nhắn dễ thương cho bạn bè.
                </p>
                <div class="action-sync-toggle">
                    <span>😊 Bật gửi emoji/tin nhắn tự động</span>
                    <label class="toggle-switch">
                        <input type="checkbox" id="auto-message-toggle" onchange="toggleAutoMessage()">
                        <span class="toggle-slider"></span>
                    </label>
                </div>
                <div id="auto-msg-status" style="margin-top:10px;padding:8px;border-radius:8px;background:#e3f2fd;display:none;">
                    <span style="color:#1565c0;font-size:13px;">💬 Đang tự động gửi emoji/tin nhắn...</span>
                </div>
                <div style="margin-top:15px;">
                    <label style="font-size:14px;color:#333;display:block;margin-bottom:8px;">
                        ⏱️ Khoảng thời gian: <span id="msg-interval-display">30</span> giây
                    </label>
                    <input type="range" id="auto-msg-interval" min="10" max="120" value="30" 
                           style="width:100%;" onchange="updateMsgInterval()">
                    <div style="display:flex;justify-content:space-between;font-size:11px;color:#999;">
                        <span>10s</span>
                        <span>30s</span>
                        <span>1 phút</span>
                        <span>2 phút</span>
                    </div>
                </div>
            </div>
            
            <!-- Auto Action Section - ĐỘNG TÁC -->
            <div class="section-card">
                <h3>🕺 Tự Động Gửi Động Tác</h3>
                <p style="font-size:12px;color:#666;margin-bottom:15px;">
                    Robot sẽ tự động gửi các động tác nhảy múa cho bạn bè - 2 robot sẽ cùng nhảy!
                </p>
                <div class="action-sync-toggle">
                    <span>💃 Bật gửi động tác tự động</span>
                    <label class="toggle-switch">
                        <input type="checkbox" id="auto-action-toggle" onchange="toggleAutoAction()">
                        <span class="toggle-slider"></span>
                    </label>
                </div>
                <div id="auto-action-status" style="margin-top:10px;padding:8px;border-radius:8px;background:#fce4ec;display:none;">
                    <span style="color:#c2185b;font-size:13px;">🕺 Đang tự động gửi động tác...</span>
                </div>
                <div style="margin-top:15px;">
                    <label style="font-size:14px;color:#333;display:block;margin-bottom:8px;">
                        ⏱️ Khoảng thời gian: <span id="action-interval-display">15</span> giây
                    </label>
                    <input type="range" id="auto-action-interval" min="5" max="60" value="15" 
                           style="width:100%;" onchange="updateActionInterval()">
                    <div style="display:flex;justify-content:space-between;font-size:11px;color:#999;">
                        <span>5s</span>
                        <span>15s</span>
                        <span>30s</span>
                        <span>1 phút</span>
                    </div>
                </div>
            </div>
            
            <!-- Sound Settings -->
            <div class="section-card">
                <h3>🔔 Âm Thanh</h3>
                <div class="action-sync-toggle">
                    <span>🔊 Phát tiếng "tút" khi gửi thành công</span>
                    <label class="toggle-switch">
                        <input type="checkbox" id="sound-toggle" onchange="toggleSound()" checked>
                        <span class="toggle-slider"></span>
                    </label>
                </div>
            </div>
            
            <!-- Gợi ý -->
            <div style="padding:12px;background:#fff3e0;border-radius:8px;margin-top:10px;">
                <p style="font-size:12px;color:#e65100;margin:0;">
                    <b>💡 Gợi ý:</b> Bật các tính năng trên <b>CẢ 2 ROBOT</b> để chúng tự động tương tác với nhau!
                </p>
            </div>
        </div>
    </div>
    
    <!-- Toast -->
    <div class="toast" id="toast"></div>
    
    <script>
        let friendStatus = {
            enabled: false,
            initialized: false,
            pairing: false,
            paired: false,
            friend_online: false,
            friend_name: '',
            friend_mac: '',
            action_sync: false,
            auto_message: false,
            auto_message_interval: 30,
            auto_action: false,
            auto_action_interval: 15,
            sound: true
        };
        
        // Load status on page load
        document.addEventListener('DOMContentLoaded', loadStatus);
        
        // Refresh status every 3 seconds
        setInterval(loadStatus, 3000);

        // Poll walkie RX state every second when communication section is visible
        setInterval(async () => {
            const rxBar = document.getElementById('walkie-rx-bar');
            if (!rxBar || rxBar.closest('#communication-section').style.display === 'none') return;
            try {
                const r = await fetch('/api/friend/walkie/status');
                if (r.ok) {
                    const d = await r.json();
                    rxBar.style.display = d.rx ? 'block' : 'none';
                }
            } catch(e) {}
        }, 900);
        
        async function loadStatus() {
            try {
                const res = await fetch('/api/friend/status');
                if (res.ok) {
                    friendStatus = await res.json();
                    updateUI();
                }
            } catch (e) {
                console.error('Failed to load status:', e);
            }
        }
        
        function updateUI() {
            const enableToggle = document.getElementById('enable-toggle');
            const statusCard = document.getElementById('status-card');
            const statusIcon = document.getElementById('status-icon');
            const statusText = document.getElementById('status-text');
            const statusDetail = document.getElementById('status-detail');
            const friendInfo = document.getElementById('friend-info');
            const pairingAnimation = document.getElementById('pairing-animation');
            const btnPair = document.getElementById('btn-pair');
            const btnStopPair = document.getElementById('btn-stop-pair');
            const btnUnpair = document.getElementById('btn-unpair');
            const commSection = document.getElementById('communication-section');
            
            enableToggle.checked = friendStatus.enabled;
            
            if (!friendStatus.enabled) {
                statusIcon.textContent = '🔌';
                statusText.textContent = 'Friend Connect đã tắt';
                statusDetail.textContent = 'Bật để kết nối với thiết bị khác';
                statusCard.style.background = 'linear-gradient(135deg, #e0e0e0 0%, #bdbdbd 100%)';
                friendInfo.classList.remove('show');
                pairingAnimation.classList.remove('show');
                btnPair.style.display = 'none';
                btnStopPair.style.display = 'none';
                btnUnpair.style.display = 'none';
                commSection.style.display = 'none';
            } else if (friendStatus.pairing) {
                statusIcon.textContent = '📡';
                statusText.textContent = 'Đang tìm bạn...';
                if (friendStatus.pending_friend && friendStatus.pending_friend !== '') {
                    statusDetail.textContent = 'Tìm thấy: ' + friendStatus.pending_friend + ' - đang kết nối...';
                    statusCard.style.background = 'linear-gradient(135deg, #a8e6cf 0%, #88d8b0 100%)';
                } else {
                    statusDetail.textContent = 'Hãy bật "Tìm Bạn" trên thiết bị khác';
                    statusCard.style.background = 'linear-gradient(135deg, #fff3cd 0%, #ffc107 100%)';
                }
                friendInfo.classList.remove('show');
                pairingAnimation.classList.add('show');
                btnPair.style.display = 'none';
                btnStopPair.style.display = 'flex';
                btnUnpair.style.display = 'none';
                commSection.style.display = 'none';
            } else if (friendStatus.paired) {
                if (friendStatus.friend_online) {
                    statusIcon.textContent = '🤝';
                    statusText.textContent = 'Đã kết nối!';
                    statusDetail.textContent = friendStatus.friend_name + ' đang online';
                    statusCard.style.background = 'linear-gradient(135deg, #a8e6cf 0%, #88d8b0 100%)';
                } else {
                    statusIcon.textContent = '😴';
                    statusText.textContent = 'Bạn đang offline';
                    statusDetail.textContent = friendStatus.friend_name + ' không hoạt động';
                    statusCard.style.background = 'linear-gradient(135deg, #ffeaa7 0%, #dfe6e9 100%)';
                }
                
                friendInfo.classList.add('show');
                document.getElementById('friend-name').textContent = friendStatus.friend_name || '-';
                document.getElementById('friend-mac').textContent = friendStatus.friend_mac || '-';
                
                const onlineBadge = document.getElementById('friend-online');
                if (friendStatus.friend_online) {
                    onlineBadge.textContent = '🟢 Online';
                    onlineBadge.className = 'online-badge online';
                } else {
                    onlineBadge.textContent = '🔴 Offline';
                    onlineBadge.className = 'online-badge offline';
                }
                
                pairingAnimation.classList.remove('show');
                btnPair.style.display = 'none';
                btnStopPair.style.display = 'none';
                btnUnpair.style.display = 'flex';
                commSection.style.display = friendStatus.friend_online ? 'block' : 'none';
                
                // Cập nhật các toggle
                document.getElementById('action-sync-toggle').checked = friendStatus.action_sync;
                document.getElementById('auto-message-toggle').checked = friendStatus.auto_message;
                document.getElementById('auto-action-toggle').checked = friendStatus.auto_action;
                document.getElementById('sound-toggle').checked = friendStatus.sound;
                
                // Cập nhật interval displays
                document.getElementById('auto-msg-interval').value = friendStatus.auto_message_interval;
                document.getElementById('msg-interval-display').textContent = friendStatus.auto_message_interval;
                document.getElementById('auto-action-interval').value = friendStatus.auto_action_interval;
                document.getElementById('action-interval-display').textContent = friendStatus.auto_action_interval;
                
                // Hiển thị trạng thái auto message
                const autoMsgStatus = document.getElementById('auto-msg-status');
                if (friendStatus.auto_message && friendStatus.friend_online) {
                    autoMsgStatus.style.display = 'block';
                } else {
                    autoMsgStatus.style.display = 'none';
                }
                
                // Hiển thị trạng thái auto action
                const autoActionStatus = document.getElementById('auto-action-status');
                if (friendStatus.auto_action && friendStatus.friend_online) {
                    autoActionStatus.style.display = 'block';
                } else {
                    autoActionStatus.style.display = 'none';
                }
            } else {
                statusIcon.textContent = '🔗';
                statusText.textContent = 'Chưa kết bạn';
                statusDetail.textContent = 'Nhấn "Tìm Bạn" để bắt đầu';
                statusCard.style.background = 'linear-gradient(135deg, #ffecd2 0%, #fcb69f 100%)';
                friendInfo.classList.remove('show');
                pairingAnimation.classList.remove('show');
                btnPair.style.display = 'flex';
                btnStopPair.style.display = 'none';
                btnUnpair.style.display = 'none';
                commSection.style.display = 'none';
            }
        }
        
        async function toggleEnable() {
            const enabled = document.getElementById('enable-toggle').checked;
            try {
                const res = await fetch('/api/friend/enable', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({enabled})
                });
                const data = await res.json();
                if (data.success) {
                    showToast(enabled ? 'Friend Connect đã bật' : 'Friend Connect đã tắt', 'success');
                    loadStatus();
                } else {
                    showToast('Lỗi: ' + (data.error || 'Không thể thay đổi'), 'error');
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        async function startPairing() {
            try {
                const res = await fetch('/api/friend/pair', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({start: true})
                });
                const data = await res.json();
                if (data.success) {
                    showToast('Đang tìm bạn...', 'success');
                    loadStatus();
                } else {
                    showToast('Lỗi: ' + (data.error || 'Không thể bắt đầu'), 'error');
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        async function stopPairing() {
            try {
                const res = await fetch('/api/friend/pair', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({start: false})
                });
                const data = await res.json();
                if (data.success) {
                    showToast('Đã dừng tìm bạn', 'success');
                    loadStatus();
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        async function unpair() {
            if (!confirm('Bạn có chắc muốn hủy kết bạn với ' + friendStatus.friend_name + '?')) return;
            try {
                const res = await fetch('/api/friend/unpair', {method: 'POST'});
                const data = await res.json();
                if (data.success) {
                    showToast('Đã hủy kết bạn', 'success');
                    loadStatus();
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        let _pttActive = false;
        let _callActive = false;

        async function toggleCall() {
            const btn = document.getElementById('btn-call');
            const lbl = document.getElementById('call-label');
            if (!_callActive) {
                _callActive = true;
                btn.style.background = 'linear-gradient(135deg,#e53935,#b71c1c)';
                btn.style.transform = 'scale(1.05)';
                btn.textContent = '📵';
                lbl.textContent = 'Đang gọi...';
                lbl.style.color = '#e53935';
                try { await fetch('/api/friend/walkie/start', {method:'POST'}); } catch(e) {}
            } else {
                _callActive = false;
                btn.style.background = 'linear-gradient(135deg,#43a047,#1b5e20)';
                btn.style.transform = '';
                btn.textContent = '📞';
                lbl.textContent = 'Gọi bộ đàm';
                lbl.style.color = '#43a047';
                try { await fetch('/api/friend/walkie/stop', {method:'POST'}); } catch(e) {}
            }
        }

        async function startPTT(e) {
            if (e) e.preventDefault();
            if (_pttActive) return;
            _pttActive = true;
            const btn = document.getElementById('btn-ptt');
            const st = document.getElementById('ptt-status');
            btn.style.background = '#c62828';
            btn.textContent = '🔴 Đang phát...';
            if (st) st.textContent = 'Đang truyền giọng nói đến bạn...';
            try { await fetch('/api/friend/walkie/start', {method:'POST'}); } catch(e) {}
        }
        async function stopPTT(e) {
            if (e) e.preventDefault();
            if (!_pttActive) return;
            _pttActive = false;
            const btn = document.getElementById('btn-ptt');
            const st = document.getElementById('ptt-status');
            btn.style.background = '#1976d2';
            btn.textContent = '🎙️ Giữ để nói';
            if (st) st.textContent = '';
            // If call toggle was also active, reset it too
            if (_callActive) {
                _callActive = false;
                const cb = document.getElementById('btn-call');
                const cl = document.getElementById('call-label');
                if (cb) { cb.style.background = 'linear-gradient(135deg,#43a047,#1b5e20)'; cb.style.transform = ''; cb.textContent = '📞'; }
                if (cl) { cl.textContent = 'Gọi bộ đàm'; cl.style.color = '#43a047'; }
            }
            try { await fetch('/api/friend/walkie/stop', {method:'POST'}); } catch(e) {}
        }
        
        async function sendEmoji(emotion) {
            try {
                const res = await fetch('/api/friend/emoji', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({emotion})
                });
                const data = await res.json();
                if (data.success) {
                    showToast('Đã gửi ' + emotion, 'success');
                } else {
                    showToast('Gửi thất bại', 'error');
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        async function sendMessage() {
            const input = document.getElementById('message-input');
            const text = input.value.trim();
            if (!text) return;
            
            try {
                const res = await fetch('/api/friend/text', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({text})
                });
                const data = await res.json();
                if (data.success) {
                    input.value = '';
                    showToast('Đã gửi tin nhắn', 'success');
                } else {
                    showToast('Gửi thất bại', 'error');
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        async function sendAction(actionId, steps, speed) {
            try {
                const res = await fetch('/api/friend/action', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({
                        action_id: actionId,
                        steps: steps,
                        speed: speed,
                        direction: 1,
                        amount: 20
                    })
                });
                const data = await res.json();
                if (data.success) {
                    showToast('Đã gửi động tác!', 'success');
                } else {
                    showToast('Gửi thất bại', 'error');
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        async function toggleActionSync() {
            const enabled = document.getElementById('action-sync-toggle').checked;
            try {
                const res = await fetch('/api/friend/enable', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({enabled, action_sync: true})
                });
                const data = await res.json();
                if (data.success) {
                    showToast(enabled ? 'Đồng bộ động tác đã bật' : 'Đồng bộ động tác đã tắt', 'success');
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        async function toggleAutoMessage() {
            const enabled = document.getElementById('auto-message-toggle').checked;
            try {
                const res = await fetch('/api/friend/enable', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({enabled, auto_message: true})
                });
                const data = await res.json();
                if (data.success) {
                    showToast(enabled ? '💬 Tự động gửi emoji/tin nhắn đã bật!' : 'Tự động gửi emoji/tin nhắn đã tắt', 'success');
                    loadStatus();
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        async function toggleAutoAction() {
            const enabled = document.getElementById('auto-action-toggle').checked;
            try {
                const res = await fetch('/api/friend/enable', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({enabled, auto_action: true})
                });
                const data = await res.json();
                if (data.success) {
                    showToast(enabled ? '🕺 Tự động gửi động tác đã bật - 2 robot sẽ cùng nhảy!' : 'Tự động gửi động tác đã tắt', 'success');
                    loadStatus();
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        async function toggleSound() {
            const enabled = document.getElementById('sound-toggle').checked;
            try {
                const res = await fetch('/api/friend/enable', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({enabled, sound: true})
                });
                const data = await res.json();
                if (data.success) {
                    showToast(enabled ? '🔊 Âm thanh đã bật' : '🔇 Âm thanh đã tắt', 'success');
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        async function updateMsgInterval() {
            const interval = parseInt(document.getElementById('auto-msg-interval').value);
            document.getElementById('msg-interval-display').textContent = interval;
            try {
                const res = await fetch('/api/friend/enable', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({auto_message: true, interval: interval})
                });
                const data = await res.json();
                if (data.success) {
                    showToast('💬 Khoảng thời gian emoji/tin nhắn: ' + interval + 's', 'success');
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        async function updateActionInterval() {
            const interval = parseInt(document.getElementById('auto-action-interval').value);
            document.getElementById('action-interval-display').textContent = interval;
            try {
                const res = await fetch('/api/friend/enable', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({auto_action: true, interval: interval})
                });
                const data = await res.json();
                if (data.success) {
                    showToast('🕺 Khoảng thời gian động tác: ' + interval + 's', 'success');
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        function showToast(message, type = '') {
            const toast = document.getElementById('toast');
            toast.textContent = message;
            toast.className = 'toast ' + type;
            toast.classList.add('show');
            setTimeout(() => toast.classList.remove('show'), 3000);
        }

        function showRenameInput() {
            const row = document.getElementById('rename-row');
            const input = document.getElementById('rename-input');
            input.value = friendStatus.friend_name || '';
            row.style.display = 'flex';
            input.focus();
            input.select();
        }

        function hideRenameInput() {
            document.getElementById('rename-row').style.display = 'none';
        }

        async function renameFriend() {
            const input = document.getElementById('rename-input');
            const name = input.value.trim();
            if (!name) { showToast('Vui lòng nhập tên', 'error'); return; }
            try {
                const res = await fetch('/api/friend/rename', {
                    method: 'POST',
                    headers: {'Content-Type': 'application/json'},
                    body: JSON.stringify({name})
                });
                const data = await res.json();
                if (data.success) {
                    showToast('Đã đổi tên thành “' + name + '”', 'success');
                    hideRenameInput();
                    loadStatus();
                } else {
                    showToast(data.error || 'Đổi tên thất bại', 'error');
                }
            } catch (e) {
                showToast('Lỗi kết nối', 'error');
            }
        }
        
        // Handle received messages (for future WebSocket implementation)
        function showReceivedMessage(text) {
            const container = document.getElementById('received-message');
            const content = document.getElementById('received-content');
            content.textContent = text;
            container.classList.add('show');
            setTimeout(() => container.classList.remove('show'), 10000);
        }
    </script>
</body>
</html>
)HTML";

#endif // CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT

#endif // FRIEND_CONNECT_PAGE_H

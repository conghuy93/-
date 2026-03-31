#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/lcd_display.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "power_save_timer.h"
#include "led/single_led.h"
#include "assets/lang_config.h"
#include "power_manager.h"

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lvgl_port.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <nvs_flash.h>
#include <atomic>
#include <cerrno>

#include "mcp_server.h"
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <esp_vfs_fat.h>
#include <sdmmc_cmd.h>
#include <driver/sdspi_host.h>
#include "mp3_player.h"
#include "mp3_player_c.h"
#include "stream_player.h"

// 16px Vietnamese font (generated from Arial, includes U+1EA0-U+1EF9 + fallback to montserrat_14 for LVGL symbols)
extern const lv_font_t font_vietnamese_16;
#include "radio_player.h"
#include "minitv_player.h"

// Robot control
#include "robot_control.h"
#include "webserver.h"
#include "robot_mcp_controller.h"
#include "qrcode_display.h"
#include <esp_event.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <dirent.h>
#include <sys/stat.h>

// Friend Connect (ESP-NOW peer-to-peer)
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
#include "friend_api_handlers.h"
#include "friend_service.h"
#endif

// Forward declaration for C function in robot_control.c
extern "C" void set_music_player_ptr(void* mp3_player_ptr);

#define TAG "XINGZHI_CUBE_1_54TFT_WIFI"

// Forward declaration
class XINGZHI_CUBE_1_54TFT_WIFI;

// ====== Global pointers for C interface (must be before class methods) ======
static XINGZHI_CUBE_1_54TFT_WIFI* g_board_instance = nullptr;
static Mp3Player* g_sd_player = nullptr;
static bool g_sd_mounted = false;
static std::vector<std::string>* g_playlist_cache = nullptr;

// ====== Sleep config & music power save (C-accessible from webserver.c) ======
static PowerSaveTimer* g_pst_ptr = nullptr;
static std::atomic<bool> g_music_power_save{false};
static std::atomic<bool> g_music_power_save_applied{false};

extern "C" void set_sleep_config(int sleep_sec, int shutdown_sec) {
    if (g_pst_ptr) {
        g_pst_ptr->SetSleepSeconds(sleep_sec);
        g_pst_ptr->SetShutdownSeconds(shutdown_sec);
        ESP_LOGI(TAG, "Sleep config updated: sleep=%ds, shutdown=%ds", sleep_sec, shutdown_sec);
    }
    // Save to NVS
    nvs_handle_t handle;
    if (nvs_open("sleep_cfg", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_i32(handle, "sleep_s", sleep_sec);
        nvs_set_i32(handle, "shut_s", shutdown_sec);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

extern "C" void get_sleep_config(int* sleep_sec, int* shutdown_sec) {
    if (g_pst_ptr) {
        *sleep_sec = g_pst_ptr->GetSleepSeconds();
        *shutdown_sec = g_pst_ptr->GetShutdownSeconds();
    } else {
        *sleep_sec = 60;
        *shutdown_sec = 300;
    }
}

extern "C" void set_music_power_save(int enable) {
    g_music_power_save.store(enable != 0);
    ESP_LOGI(TAG, "Music power save: %s", enable ? "ON" : "OFF");
}

extern "C" int get_music_power_save(void) {
    return g_music_power_save.load() ? 1 : 0;
}

class XINGZHI_CUBE_1_54TFT_WIFI : public WifiBoard {
private:
    Button boot_button_;
    Button volume_up_button_;
    Button volume_down_button_;
    SpiLcdDisplay* display_;
    PowerSaveTimer* power_save_timer_;
    PowerManager* power_manager_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Mp3Player* mp3_player_ = nullptr;
    bool music_mode_ = false;
    bool sd_card_mounted_ = false;
    httpd_handle_t robot_webserver_ = nullptr;
    bool robot_initialized_ = false;

    // Music display overlay (LVGL)
    lv_obj_t* music_panel_ = nullptr;
    lv_obj_t* music_icon_label_ = nullptr;
    lv_obj_t* music_icon_bg_ = nullptr;  // Background circle for icon
    lv_obj_t* music_title_label_ = nullptr;
    lv_obj_t* music_artist_label_ = nullptr;
    lv_obj_t* music_state_label_ = nullptr;
    lv_obj_t* music_track_label_ = nullptr;
    lv_obj_t* music_next_lyric_label_ = nullptr;
    lv_obj_t* music_progress_bar_ = nullptr;
    lv_obj_t* music_time_label_ = nullptr;  // Elapsed / Duration time display
    esp_timer_handle_t music_display_timer_ = nullptr;
    bool music_display_visible_ = false;
    
    // SD Album art circle (large circular area like reference image)
    lv_obj_t* sd_album_inner_ = nullptr;    // Inner filled circle (album art area)
    lv_obj_t* sd_album_icon_ = nullptr;     // Music icon inside circle
    
    // Multi-color arc rings around album (like smartwatch activity rings)
    static constexpr int SD_ARC_RING_COUNT = 3;
    lv_obj_t* sd_arc_rings_[SD_ARC_RING_COUNT] = {nullptr};
    int sd_arc_targets_[SD_ARC_RING_COUNT] = {0};    // Target end angles (bounce to)
    int sd_arc_current_[SD_ARC_RING_COUNT] = {0};    // Current end angles
    int sd_ring_angle_ = 0;                 // Beat counter
    int sd_icon_rotation_ = 0;              // Icon spin angle (0.1 deg units)
    int sd_arc_base_rotation_ = 0;          // Arc rings rotation angle (degrees)
    
    // SD time labels (left elapsed, right total)
    lv_obj_t* sd_time_left_ = nullptr;      // Elapsed time "1:23"
    lv_obj_t* sd_time_right_ = nullptr;     // Remaining / info
    
    // SD control icons row
    lv_obj_t* sd_ctrl_row_ = nullptr;       // Container for control icons
    lv_obj_t* sd_ctrl_prev_ = nullptr;      // |< prev
    lv_obj_t* sd_ctrl_play_ = nullptr;      // || or > play/pause
    lv_obj_t* sd_ctrl_next_ = nullptr;      // >| next
    lv_obj_t* sd_repeat_label_ = nullptr;    // Repeat mode icon (loop/1)
    
    // Spectrum bars for music visualization
    static constexpr int SPECTRUM_BAR_COUNT = 12;
    lv_obj_t* spectrum_bars_[SPECTRUM_BAR_COUNT] = {nullptr};
    int spectrum_heights_[SPECTRUM_BAR_COUNT] = {0};
    uint32_t spectrum_seed_ = 12345;  // For pseudo-random animation

    // Auto LED music mode tracking
    bool music_led_active_ = false;        // True when we switched LEDs for music
    led_state_t led_saved_before_music_;    // LED state before music auto-switch

    // Volume popup overlay (LVGL)
    lv_obj_t* volume_popup_ = nullptr;
    lv_obj_t* volume_bar_ = nullptr;
    lv_obj_t* volume_icon_label_ = nullptr;
    lv_obj_t* volume_value_label_ = nullptr;
    esp_timer_handle_t volume_popup_timer_ = nullptr;

    // Playlist selection mode
    bool playlist_selection_mode_ = false;
    int playlist_selected_index_ = 0;
    static constexpr int PLAYLIST_VISIBLE_ITEMS = 5;  // Number of items visible on screen
    lv_obj_t* playlist_panel_ = nullptr;
    lv_obj_t* playlist_title_label_ = nullptr;
    lv_obj_t* playlist_items_[7] = {nullptr};  // Max visible items + buffer
    esp_timer_handle_t playlist_timeout_timer_ = nullptr;

    // Media cycle (double-click BOOT): 0=off→Music, 1=Music→off, 2=off→Radio, 3=Radio→off
    int media_cycle_step_ = 0;

    // Video mode (MiniTV)
    bool minitv_mode_ = false;
    MiniTvPlayer* minitv_player_ = nullptr;
    bool video_selection_mode_ = false;
    int video_selected_index_ = 0;
    lv_obj_t* video_panel_ = nullptr;
    lv_obj_t* video_title_label_ = nullptr;
    lv_obj_t* video_items_[7] = {nullptr};
    esp_timer_handle_t video_selection_timer_ = nullptr;
    static constexpr int VIDEO_VISIBLE_ITEMS = 5;

    // Radio mode
    bool radio_mode_ = false;
    bool radio_selection_mode_ = false;     // Radio station selection UI visible
    int radio_selected_index_ = 0;          // Currently highlighted station in selection UI
    int64_t radio_start_time_ = 0;          // esp_timer_get_time when radio started (for elapsed display)
    
    // Volume button combo detection for entering radio mode
    bool volume_up_pressed_ = false;
    bool volume_down_pressed_ = false;
    bool volume_combo_triggered_ = false;  // Suppresses the 2nd release click after a combo

    // Walkie-talkie mode (entered via Vol+ hold + double Vol-)
    bool walkie_mode_ = false;
    bool walkie_call_active_ = false;  // Whether TX call is active in walkie mode

    // Walkie-talkie UI panel
    lv_obj_t* walkie_panel_ = nullptr;
    lv_obj_t* walkie_status_label_ = nullptr;
    lv_obj_t* walkie_hint_label_ = nullptr;
    static constexpr int WALKIE_BAR_COUNT = 16;
    lv_obj_t* walkie_bars_[WALKIE_BAR_COUNT] = {nullptr};
    int walkie_bar_heights_[WALKIE_BAR_COUNT] = {0};
    esp_timer_handle_t walkie_anim_timer_ = nullptr;

    // App Menu (BOOT long press)
    enum AppMenuItem {
        APP_MENU_WALKIE = 0,   // Bộ đàm
        APP_MENU_MUSIC,        // Nhạc SD
        APP_MENU_RADIO,        // Radio online
        APP_MENU_VIDEO,        // Video player
        APP_MENU_COUNT
    };
    bool app_menu_visible_ = false;
    int app_menu_selected_ = 0;
    lv_obj_t* app_menu_panel_ = nullptr;
    lv_obj_t* app_menu_icons_[APP_MENU_COUNT] = {nullptr};
    lv_obj_t* app_menu_labels_[APP_MENU_COUNT] = {nullptr};
    lv_obj_t* app_menu_bgs_[APP_MENU_COUNT] = {nullptr};
    esp_timer_handle_t app_menu_timer_ = nullptr;
    
    // Radio UI panel (LVGL)
    lv_obj_t* radio_panel_ = nullptr;
    lv_obj_t* radio_title_label_ = nullptr;
    lv_obj_t* radio_station_items_[7] = {nullptr};  // Visible station items
    esp_timer_handle_t radio_selection_timer_ = nullptr;
    static constexpr int RADIO_VISIBLE_ITEMS = 5;

    // Format milliseconds as "M:SS" string
    static std::string FormatTimeMs(int64_t ms) {
        if (ms < 0) ms = 0;
        int total_sec = (int)(ms / 1000);
        int minutes = total_sec / 60;
        int seconds = total_sec % 60;
        char buf[16];
        snprintf(buf, sizeof(buf), "%d:%02d", minutes, seconds);
        return std::string(buf);
    }

    // Sanitize a string to valid UTF-8 for safe LVGL display.
    // Replaces any invalid/incomplete UTF-8 sequences with '?'
    static std::string SanitizeUtf8(const std::string& input) {
        std::string out;
        out.reserve(input.size());
        size_t i = 0;
        while (i < input.size()) {
            unsigned char c = (unsigned char)input[i];
            int seq = 0;
            if      (c < 0x80)               seq = 1;
            else if ((c & 0xE0) == 0xC0)     seq = 2;
            else if ((c & 0xF0) == 0xE0)     seq = 3;
            else if ((c & 0xF8) == 0xF0)     seq = 4;
            else { out += '?'; i++; continue; }  // invalid lead byte

            if (i + seq > input.size()) { out += '?'; break; }  // truncated

            bool ok = true;
            for (int k = 1; k < seq; k++) {
                if (((unsigned char)input[i + k] & 0xC0) != 0x80) { ok = false; break; }
            }
            if (ok) {
                out.append(input, i, seq);
            } else {
                out += '?';
            }
            i += seq;
        }
        return out;
    }

    // Strip unsupported glyphs: check each UTF-8 codepoint against the active LVGL font,
    // replace missing glyphs with closest ASCII base letter.
    std::string StripUnsupportedGlyphs(const std::string& input, const lv_font_t* font) {
        if (!font) return input;
        // Vietnamese decomposition: map codepoint -> ASCII base char
        static const struct { uint32_t cp; char base; } viet_map[] = {
            // Latin Extended-A
            {0x0102, 'A'}, {0x0103, 'a'}, // Ă ă
            {0x0110, 'D'}, {0x0111, 'd'}, // Đ đ
            // Latin Extended-B
            {0x01A0, 'O'}, {0x01A1, 'o'}, // Ơ ơ
            {0x01AF, 'U'}, {0x01B0, 'u'}, // Ư ư
            // Latin Extended Additional (Vietnamese block U+1EA0..U+1EF9)
            {0x1EA0, 'A'}, {0x1EA1, 'a'}, {0x1EA2, 'A'}, {0x1EA3, 'a'},
            {0x1EA4, 'A'}, {0x1EA5, 'a'}, {0x1EA6, 'A'}, {0x1EA7, 'a'},
            {0x1EA8, 'A'}, {0x1EA9, 'a'}, {0x1EAA, 'A'}, {0x1EAB, 'a'},
            {0x1EAC, 'A'}, {0x1EAD, 'a'}, {0x1EAE, 'A'}, {0x1EAF, 'a'},
            {0x1EB0, 'A'}, {0x1EB1, 'a'}, {0x1EB2, 'A'}, {0x1EB3, 'a'},
            {0x1EB4, 'A'}, {0x1EB5, 'a'}, {0x1EB6, 'A'}, {0x1EB7, 'a'},
            {0x1EB8, 'E'}, {0x1EB9, 'e'}, {0x1EBA, 'E'}, {0x1EBB, 'e'},
            {0x1EBC, 'E'}, {0x1EBD, 'e'}, {0x1EBE, 'E'}, {0x1EBF, 'e'},
            {0x1EC0, 'E'}, {0x1EC1, 'e'}, {0x1EC2, 'E'}, {0x1EC3, 'e'},
            {0x1EC4, 'E'}, {0x1EC5, 'e'}, {0x1EC6, 'E'}, {0x1EC7, 'e'},
            {0x1EC8, 'I'}, {0x1EC9, 'i'}, {0x1ECA, 'I'}, {0x1ECB, 'i'},
            {0x1ECC, 'O'}, {0x1ECD, 'o'}, {0x1ECE, 'O'}, {0x1ECF, 'o'},
            {0x1ED0, 'O'}, {0x1ED1, 'o'}, {0x1ED2, 'O'}, {0x1ED3, 'o'},
            {0x1ED4, 'O'}, {0x1ED5, 'o'}, {0x1ED6, 'O'}, {0x1ED7, 'o'},
            {0x1ED8, 'O'}, {0x1ED9, 'o'}, {0x1EDA, 'O'}, {0x1EDB, 'o'},
            {0x1EDC, 'O'}, {0x1EDD, 'o'}, {0x1EDE, 'O'}, {0x1EDF, 'o'},
            {0x1EE0, 'O'}, {0x1EE1, 'o'}, {0x1EE2, 'O'}, {0x1EE3, 'o'},
            {0x1EE4, 'U'}, {0x1EE5, 'u'}, {0x1EE6, 'U'}, {0x1EE7, 'u'},
            {0x1EE8, 'U'}, {0x1EE9, 'u'}, {0x1EEA, 'U'}, {0x1EEB, 'u'},
            {0x1EEC, 'U'}, {0x1EED, 'u'}, {0x1EEE, 'U'}, {0x1EEF, 'u'},
            {0x1EF0, 'U'}, {0x1EF1, 'u'},
            {0x1EF2, 'Y'}, {0x1EF3, 'y'}, {0x1EF4, 'Y'}, {0x1EF5, 'y'},
            {0x1EF6, 'Y'}, {0x1EF7, 'y'}, {0x1EF8, 'Y'}, {0x1EF9, 'y'},
            // Common diacritics (Latin-1 Supplement) - fallback if font missing
            {0x00C0, 'A'}, {0x00C1, 'A'}, {0x00C2, 'A'}, {0x00C3, 'A'},
            {0x00C8, 'E'}, {0x00C9, 'E'}, {0x00CA, 'E'},
            {0x00CC, 'I'}, {0x00CD, 'I'},
            {0x00D2, 'O'}, {0x00D3, 'O'}, {0x00D4, 'O'}, {0x00D5, 'O'},
            {0x00D9, 'U'}, {0x00DA, 'U'}, {0x00DD, 'Y'},
            {0x00E0, 'a'}, {0x00E1, 'a'}, {0x00E2, 'a'}, {0x00E3, 'a'},
            {0x00E8, 'e'}, {0x00E9, 'e'}, {0x00EA, 'e'},
            {0x00EC, 'i'}, {0x00ED, 'i'},
            {0x00F2, 'o'}, {0x00F3, 'o'}, {0x00F4, 'o'}, {0x00F5, 'o'},
            {0x00F9, 'u'}, {0x00FA, 'u'}, {0x00FD, 'y'},
            {0, 0}
        };

        std::string out;
        out.reserve(input.size());
        size_t i = 0;
        while (i < input.size()) {
            unsigned char c = (unsigned char)input[i];
            uint32_t cp = 0;
            int seq = 0;
            if (c < 0x80) { cp = c; seq = 1; }
            else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; seq = 2; }
            else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; seq = 3; }
            else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; seq = 4; }
            else { out += '?'; i++; continue; }

            if (i + seq > input.size()) { out += '?'; break; }
            bool valid = true;
            for (int k = 1; k < seq; k++) {
                unsigned char cb = (unsigned char)input[i + k];
                if ((cb & 0xC0) != 0x80) { valid = false; break; }
                cp = (cp << 6) | (cb & 0x3F);
            }
            if (!valid) { out += '?'; i++; continue; }

            // Check if font has this glyph (LVGL 9: also check is_placeholder)
            lv_font_glyph_dsc_t gdsc;
            lv_memzero(&gdsc, sizeof(gdsc));
            if (cp < 0x80 || (lv_font_get_glyph_dsc(font, &gdsc, cp, 0) && !gdsc.is_placeholder)) {
                // Font genuinely has glyph - keep original bytes
                out.append(input, i, seq);
            } else {
                // Glyph missing - try Vietnamese fallback map
                bool found = false;
                for (int m = 0; viet_map[m].cp != 0; m++) {
                    if (viet_map[m].cp == cp) {
                        out += viet_map[m].base;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    out += '?';  // Unknown missing glyph
                }
            }
            i += seq;
        }
        return out;
    }

    // Get text font from theme (supports Vietnamese/Chinese), fallback to montserrat
    const lv_font_t* GetTextFont() {
        if (display_ && display_->GetTheme()) {
            auto lvgl_theme = static_cast<LvglTheme*>(display_->GetTheme());
            if (lvgl_theme && lvgl_theme->text_font()) {
                return lvgl_theme->text_font()->font();
            }
        }
        return &lv_font_montserrat_14;  // Fallback for icons/ASCII only
    }
    
    // Simple pseudo-random for spectrum animation variation
    uint32_t NextRandom() {
        spectrum_seed_ = spectrum_seed_ * 1103515245 + 12345;
        return (spectrum_seed_ / 65536) % 32768;
    }
    
    // Update spectrum bars animation based on actual audio energy
    void UpdateSpectrumBars(bool playing) {
        if (!music_panel_) return;
        
        // Get actual audio energy (0.0 - 1.0)
        float energy = ninja_led_get_audio_energy();
        
        for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
            if (!spectrum_bars_[i]) continue;
            
            int target_height;
            if (playing && energy > 0.01f) {
                // Original: base height from energy (5-50 pixels)
                int base_height = (int)(5 + energy * 45);
                // Add random variation (-10 to +10 pixels) for different bars
                int variation = (int)((NextRandom() % 21) - 10);
                // Apply position-based multiplier (center bars higher)
                float position_factor = 1.0f - 0.3f * abs(i - SPECTRUM_BAR_COUNT/2) / (float)(SPECTRUM_BAR_COUNT/2);
                target_height = (int)((base_height + variation) * position_factor);
                // Clamp to valid range
                if (target_height < 5) target_height = 5;
                if (target_height > 55) target_height = 55;
            } else if (playing) {
                // Playing but very low energy - show minimal movement
                target_height = 5 + (NextRandom() % 8);
            } else {
                // Paused/stopped - low idle heights
                target_height = 5 + (NextRandom() % 8);
            }
            
            // Smooth interpolation for fluid animation
            spectrum_heights_[i] = (spectrum_heights_[i] * 2 + target_height) / 3;
            
            lv_obj_set_height(spectrum_bars_[i], spectrum_heights_[i]);
            lv_obj_align(spectrum_bars_[i], LV_ALIGN_BOTTOM_MID, 
                        (i - SPECTRUM_BAR_COUNT/2) * 16 + 8, -10);
        }
    }

    // ===== App Menu (BOOT long press) =====
    void CreateAppMenu() {
        if (app_menu_panel_) return;
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        app_menu_panel_ = lv_obj_create(screen);
        lv_obj_set_size(app_menu_panel_, 240, 240);
        lv_obj_align(app_menu_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(app_menu_panel_, lv_color_hex(0x0a0a1a), 0);
        lv_obj_set_style_bg_grad_color(app_menu_panel_, lv_color_hex(0x1a1040), 0);
        lv_obj_set_style_bg_grad_dir(app_menu_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(app_menu_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(app_menu_panel_, 0, 0);
        lv_obj_set_style_radius(app_menu_panel_, 0, 0);
        lv_obj_set_style_pad_all(app_menu_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(app_menu_panel_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_add_flag(app_menu_panel_, LV_OBJ_FLAG_HIDDEN);
        
        // Title
        lv_obj_t* title = lv_label_create(app_menu_panel_);
        lv_obj_set_style_text_font(title, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0x8899cc), 0);
        lv_label_set_text(title, LV_SYMBOL_SETTINGS " Ch\xe1\xbb\x8dn \xe1\xbb\xa9ng d\xe1\xbb\xa5ng");
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 12);
        
        // Menu items: icon circles + labels, laid out horizontally
        const char* icons[] = { LV_SYMBOL_CALL, LV_SYMBOL_AUDIO, LV_SYMBOL_WIFI, LV_SYMBOL_VIDEO };
        const char* labels[] = { "B\xe1\xbb\x99 \xc4\x91\xc3\xa0m", "Music", "Radio", "Video" };
        const uint32_t colors[] = { 0x2ecc71, 0x3498db, 0xe67e22, 0x9b59b6 };
        
        int spacing = 240 / APP_MENU_COUNT;
        int icon_size = 44;
        
        for (int i = 0; i < APP_MENU_COUNT; i++) {
            int cx = spacing / 2 + i * spacing;
            
            // Background circle
            app_menu_bgs_[i] = lv_obj_create(app_menu_panel_);
            lv_obj_set_size(app_menu_bgs_[i], icon_size, icon_size);
            lv_obj_set_style_radius(app_menu_bgs_[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(app_menu_bgs_[i], lv_color_hex(colors[i]), 0);
            lv_obj_set_style_bg_opa(app_menu_bgs_[i], LV_OPA_30, 0);
            lv_obj_set_style_border_color(app_menu_bgs_[i], lv_color_hex(colors[i]), 0);
            lv_obj_set_style_border_width(app_menu_bgs_[i], 2, 0);
            lv_obj_set_style_border_opa(app_menu_bgs_[i], LV_OPA_60, 0);
            lv_obj_set_style_pad_all(app_menu_bgs_[i], 0, 0);
            lv_obj_set_scrollbar_mode(app_menu_bgs_[i], LV_SCROLLBAR_MODE_OFF);
            lv_obj_align(app_menu_bgs_[i], LV_ALIGN_TOP_MID, cx - 120, 65);
            
            // Icon inside circle
            app_menu_icons_[i] = lv_label_create(app_menu_bgs_[i]);
            lv_obj_set_style_text_font(app_menu_icons_[i], &lv_font_montserrat_14, 0);
            lv_obj_set_style_text_color(app_menu_icons_[i], lv_color_hex(colors[i]), 0);
            lv_label_set_text(app_menu_icons_[i], icons[i]);
            lv_obj_center(app_menu_icons_[i]);
            
            // Label below circle
            app_menu_labels_[i] = lv_label_create(app_menu_panel_);
            lv_obj_set_style_text_font(app_menu_labels_[i], &font_vietnamese_16, 0);
            lv_obj_set_style_text_color(app_menu_labels_[i], lv_color_hex(0xcccccc), 0);
            lv_label_set_text(app_menu_labels_[i], labels[i]);
            lv_obj_align(app_menu_labels_[i], LV_ALIGN_TOP_MID, cx - 120, 128);
        }
        
        // Hint
        lv_obj_t* hint = lv_label_create(app_menu_panel_);
        lv_label_set_text(hint, LV_SYMBOL_LEFT " " LV_SYMBOL_RIGHT " ch\xe1\xbb\x8dn | BOOT = m\xe1\xbb\x9f");
        lv_obj_set_style_text_color(hint, lv_color_hex(0x556688), 0);
        lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);
        
        // Auto-hide timer (8 seconds)
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            self->HideAppMenu();
        };
        timer_args.arg = this;
        timer_args.name = "app_menu_timeout";
        esp_timer_create(&timer_args, &app_menu_timer_);
        
        lvgl_port_unlock();
    }
    
    void UpdateAppMenuSelection() {
        if (!app_menu_panel_) return;
        
        lvgl_port_lock(0);
        for (int i = 0; i < APP_MENU_COUNT; i++) {
            if (i == app_menu_selected_) {
                lv_obj_set_style_bg_opa(app_menu_bgs_[i], LV_OPA_70, 0);
                lv_obj_set_style_border_width(app_menu_bgs_[i], 3, 0);
                lv_obj_set_style_border_opa(app_menu_bgs_[i], LV_OPA_COVER, 0);
                lv_obj_set_style_text_color(app_menu_labels_[i], lv_color_hex(0xffffff), 0);
                // Scale up effect: slightly larger
                lv_obj_set_size(app_menu_bgs_[i], 52, 52);
                lv_obj_set_style_text_font(app_menu_icons_[i], &lv_font_montserrat_14, 0);
            } else {
                lv_obj_set_style_bg_opa(app_menu_bgs_[i], LV_OPA_30, 0);
                lv_obj_set_style_border_width(app_menu_bgs_[i], 2, 0);
                lv_obj_set_style_border_opa(app_menu_bgs_[i], LV_OPA_60, 0);
                lv_obj_set_style_text_color(app_menu_labels_[i], lv_color_hex(0x888888), 0);
                lv_obj_set_size(app_menu_bgs_[i], 44, 44);
                lv_obj_set_style_text_font(app_menu_icons_[i], &lv_font_montserrat_14, 0);
            }
            // Re-center icon after size change
            lv_obj_center(app_menu_icons_[i]);
            
            // Re-align bg circles
            int spacing = 240 / APP_MENU_COUNT;
            int cx = spacing / 2 + i * spacing;
            int size = (i == app_menu_selected_) ? 52 : 44;
            lv_obj_align(app_menu_bgs_[i], LV_ALIGN_TOP_MID, cx - 120, 65 - (size - 44) / 2);
        }
        lvgl_port_unlock();
        
        // Reset timeout
        esp_timer_stop(app_menu_timer_);
        esp_timer_start_once(app_menu_timer_, 8000000);  // 8 seconds
    }
    
    void ShowAppMenu() {
        if (app_menu_visible_) return;
        
        if (!app_menu_panel_) CreateAppMenu();
        if (!app_menu_panel_) return;
        
        app_menu_visible_ = true;
        app_menu_selected_ = 0;
        
        UpdateAppMenuSelection();
        
        lvgl_port_lock(0);
        lv_obj_remove_flag(app_menu_panel_, LV_OBJ_FLAG_HIDDEN);
        // Hide other panels
        if (music_panel_) lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();
        
        esp_timer_start_once(app_menu_timer_, 8000000);
    }
    
    void HideAppMenu() {
        if (!app_menu_visible_) return;
        app_menu_visible_ = false;
        
        if (app_menu_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(app_menu_panel_, LV_OBJ_FLAG_HIDDEN);
            // Restore music panel if in music mode
            if (music_panel_ && music_mode_) {
                lv_obj_remove_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
            }
            lvgl_port_unlock();
        }
        
        if (app_menu_timer_) esp_timer_stop(app_menu_timer_);
    }
    
    void AppMenuMoveLeft() {
        if (!app_menu_visible_) return;
        app_menu_selected_--;
        if (app_menu_selected_ < 0) app_menu_selected_ = APP_MENU_COUNT - 1;
        UpdateAppMenuSelection();
    }
    
    void AppMenuMoveRight() {
        if (!app_menu_visible_) return;
        app_menu_selected_++;
        if (app_menu_selected_ >= APP_MENU_COUNT) app_menu_selected_ = 0;
        UpdateAppMenuSelection();
    }
    
    void AppMenuSelect() {
        if (!app_menu_visible_) return;
        int selected = app_menu_selected_;
        HideAppMenu();
        
        switch (selected) {
            case APP_MENU_WALKIE:
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
                if (walkie_mode_) {
                    ExitWalkieMode();
                } else {
                    if (music_mode_) StopMusicMode();
                    if (radio_mode_) StopRadio();
                    EnterWalkieMode();
                }
#else
                GetDisplay()->ShowNotification("Friend Connect chua bat");
#endif
                break;
                
            case APP_MENU_MUSIC:
                if (music_mode_) {
                    // Already in music mode → show playlist
                    if (mp3_player_ && mp3_player_->GetPlaylistSize() > 0) {
                        ShowPlaylistSelection();
                    }
                } else {
                    if (radio_mode_) StopRadio();
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
                    if (walkie_mode_) ExitWalkieMode();
#endif
                    StartMusicMode(false, true);  // show_playlist_first = true
                }
                break;
                
            case APP_MENU_RADIO:
                // Always show radio station list first
                ShowRadioSelection();
                break;

            case APP_MENU_VIDEO:
                // Always show video selection list first
                ShowVideoSelection();
                break;
        }
    }

    // ===== Playlist Selection UI =====
    void CreatePlaylistSelection() {
        if (playlist_panel_) return;  // Already created
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        // Full-screen panel for playlist selection
        playlist_panel_ = lv_obj_create(screen);
        lv_obj_set_size(playlist_panel_, 240, 240);
        lv_obj_align(playlist_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(playlist_panel_, lv_color_hex(0x1a1a2e), 0);
        lv_obj_set_style_bg_grad_color(playlist_panel_, lv_color_hex(0x16213e), 0);
        lv_obj_set_style_bg_grad_dir(playlist_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_border_width(playlist_panel_, 0, 0);
        lv_obj_set_style_radius(playlist_panel_, 0, 0);
        lv_obj_set_style_pad_all(playlist_panel_, 0, 0);
        lv_obj_add_flag(playlist_panel_, LV_OBJ_FLAG_HIDDEN);
        
        // Title label
        playlist_title_label_ = lv_label_create(playlist_panel_);
        lv_obj_set_style_text_font(playlist_title_label_, GetTextFont(), 0);
        lv_obj_set_style_text_color(playlist_title_label_, lv_color_hex(0x3498db), 0);
        lv_label_set_text(playlist_title_label_, LV_SYMBOL_LIST " Ch\xe1\xbb\x8dn b\xc3\xa0i h\xc3\xa1t");
        lv_obj_align(playlist_title_label_, LV_ALIGN_TOP_MID, 0, 10);
        
        // Create playlist item labels (5 visible items)
        for (int i = 0; i < PLAYLIST_VISIBLE_ITEMS; i++) {
            playlist_items_[i] = lv_label_create(playlist_panel_);
            lv_obj_set_style_text_font(playlist_items_[i], GetTextFont(), 0);
            lv_obj_set_style_text_color(playlist_items_[i], lv_color_hex(0xecf0f1), 0);
            lv_obj_set_width(playlist_items_[i], 220);
            lv_obj_set_style_pad_left(playlist_items_[i], 10, 0);
            lv_obj_set_style_pad_ver(playlist_items_[i], 5, 0);
            lv_label_set_long_mode(playlist_items_[i], LV_LABEL_LONG_SCROLL_CIRCULAR);
            lv_label_set_text(playlist_items_[i], "");
            lv_obj_align(playlist_items_[i], LV_ALIGN_TOP_LEFT, 5, 40 + i * 38);
        }
        
        // Auto-hide timer (10 seconds)
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            self->HidePlaylistSelection();
        };
        timer_args.arg = this;
        timer_args.name = "playlist_timeout";
        esp_timer_create(&timer_args, &playlist_timeout_timer_);
        
        lvgl_port_unlock();
    }

    void ShowPlaylistSelection() {
        if (!playlist_panel_) {
            CreatePlaylistSelection();
        }
        if (!playlist_panel_ || !mp3_player_) return;
        
        playlist_selection_mode_ = true;
        // Start at current playing index
        playlist_selected_index_ = mp3_player_->GetCurrentIndex();
        if (playlist_selected_index_ < 0) playlist_selected_index_ = 0;
        
        UpdatePlaylistSelection();
        
        lvgl_port_lock(0);
        lv_obj_remove_flag(playlist_panel_, LV_OBJ_FLAG_HIDDEN);
        // Hide music panel while selecting
        if (music_panel_) {
            lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        }
        lvgl_port_unlock();
        
        // Reset timeout timer
        esp_timer_stop(playlist_timeout_timer_);
        esp_timer_start_once(playlist_timeout_timer_, 10000000);  // 10 seconds
    }

    void UpdatePlaylistSelection() {
        if (!playlist_panel_ || !mp3_player_) return;
        
        int playlist_size = mp3_player_->GetPlaylistSize();
        if (playlist_size == 0) return;
        
        // Calculate visible range (center selected item)
        int start_index = playlist_selected_index_ - PLAYLIST_VISIBLE_ITEMS / 2;
        if (start_index < 0) start_index = 0;
        if (start_index + PLAYLIST_VISIBLE_ITEMS > playlist_size) {
            start_index = playlist_size - PLAYLIST_VISIBLE_ITEMS;
            if (start_index < 0) start_index = 0;
        }
        
        lvgl_port_lock(0);
        
        // Update title with count
        char title[64];
        snprintf(title, sizeof(title), LV_SYMBOL_LIST " Ch\xe1\xbb\x8dn b\xc3\xa0i (%d/%d)", 
                 playlist_selected_index_ + 1, playlist_size);
        lv_label_set_text(playlist_title_label_, title);
        
        // Update visible items
        for (int i = 0; i < PLAYLIST_VISIBLE_ITEMS; i++) {
            int item_index = start_index + i;
            
            if (item_index >= playlist_size) {
                lv_label_set_text(playlist_items_[i], "");
                lv_obj_set_style_bg_opa(playlist_items_[i], LV_OPA_0, 0);
                continue;
            }
            
            // Get track name (extract filename without path and extension)
            std::string track = mp3_player_->GetPlaylistEntry(item_index);
            size_t pos = track.find_last_of("/");
            std::string name = (pos != std::string::npos) ? track.substr(pos + 1) : track;
            size_t ext = name.find_last_of(".");
            if (ext != std::string::npos) name = name.substr(0, ext);
            
            // Format: index. name
            char item_text[128];
            snprintf(item_text, sizeof(item_text), "%d. %s", item_index + 1, SanitizeUtf8(name).c_str());
            lv_label_set_text(playlist_items_[i], item_text);
            
            // Highlight selected item
            if (item_index == playlist_selected_index_) {
                lv_obj_set_style_bg_color(playlist_items_[i], lv_color_hex(0x3498db), 0);
                lv_obj_set_style_bg_opa(playlist_items_[i], LV_OPA_50, 0);
                lv_obj_set_style_text_color(playlist_items_[i], lv_color_hex(0xffffff), 0);
                lv_obj_set_style_radius(playlist_items_[i], 5, 0);
            } else {
                lv_obj_set_style_bg_opa(playlist_items_[i], LV_OPA_0, 0);
                lv_obj_set_style_text_color(playlist_items_[i], lv_color_hex(0xbdc3c7), 0);
            }
        }
        
        lvgl_port_unlock();
        
        // Reset timeout
        esp_timer_stop(playlist_timeout_timer_);
        esp_timer_start_once(playlist_timeout_timer_, 10000000);
    }

    void HidePlaylistSelection() {
        playlist_selection_mode_ = false;
        
        if (playlist_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(playlist_panel_, LV_OBJ_FLAG_HIDDEN);
            // Show music panel again
            if (music_panel_ && music_mode_) {
                lv_obj_remove_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
            }
            lvgl_port_unlock();
        }
        
        esp_timer_stop(playlist_timeout_timer_);
    }

    void PlaylistMoveUp() {
        if (!playlist_selection_mode_ || !mp3_player_) return;
        
        playlist_selected_index_--;
        if (playlist_selected_index_ < 0) {
            playlist_selected_index_ = mp3_player_->GetPlaylistSize() - 1;
        }
        UpdatePlaylistSelection();
    }

    void PlaylistMoveDown() {
        if (!playlist_selection_mode_ || !mp3_player_) return;
        
        playlist_selected_index_++;
        if (playlist_selected_index_ >= mp3_player_->GetPlaylistSize()) {
            playlist_selected_index_ = 0;
        }
        UpdatePlaylistSelection();
    }

    void PlaylistSelectCurrent() {
        if (!playlist_selection_mode_ || !mp3_player_) return;
        
        int idx = playlist_selected_index_;
        HidePlaylistSelection();
        
        // Play the selected track
        mp3_player_->PlayAt(idx);
        GetDisplay()->ShowNotification("\xc4\x90" "ang ph\xc3\xa1t...");
    }

    // ===== Radio Station Selection UI =====
    void CreateRadioSelectionPanel() {
        if (radio_panel_) return;
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        radio_panel_ = lv_obj_create(screen);
        lv_obj_set_size(radio_panel_, 240, 240);
        lv_obj_align(radio_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(radio_panel_, lv_color_hex(0x0a1628), 0);
        lv_obj_set_style_bg_grad_color(radio_panel_, lv_color_hex(0x1a0a2e), 0);
        lv_obj_set_style_bg_grad_dir(radio_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(radio_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(radio_panel_, 0, 0);
        lv_obj_set_style_radius(radio_panel_, 0, 0);
        lv_obj_set_style_pad_all(radio_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(radio_panel_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_add_flag(radio_panel_, LV_OBJ_FLAG_HIDDEN);
        
        // Title
        radio_title_label_ = lv_label_create(radio_panel_);
        lv_obj_set_style_text_font(radio_title_label_, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(radio_title_label_, lv_color_hex(0x00ff88), 0);
        lv_label_set_text(radio_title_label_, LV_SYMBOL_AUDIO " \xc4\x90\xc3\xa0i ph\xc3\xa1t thanh");
        lv_obj_align(radio_title_label_, LV_ALIGN_TOP_MID, 0, 8);
        
        // Decorative line
        lv_obj_t* line = lv_obj_create(radio_panel_);
        lv_obj_set_size(line, 200, 2);
        lv_obj_align(line, LV_ALIGN_TOP_MID, 0, 28);
        lv_obj_set_style_bg_color(line, lv_color_hex(0x00ff88), 0);
        lv_obj_set_style_bg_opa(line, LV_OPA_60, 0);
        lv_obj_set_style_border_width(line, 0, 0);
        lv_obj_set_style_radius(line, 1, 0);
        
        // Station items
        for (int i = 0; i < RADIO_VISIBLE_ITEMS; i++) {
            radio_station_items_[i] = lv_label_create(radio_panel_);
            lv_obj_set_style_text_font(radio_station_items_[i], &font_vietnamese_16, 0);
            lv_obj_set_style_text_color(radio_station_items_[i], lv_color_hex(0xecf0f1), 0);
            lv_obj_set_width(radio_station_items_[i], 220);
            lv_obj_set_style_pad_left(radio_station_items_[i], 10, 0);
            lv_obj_set_style_pad_ver(radio_station_items_[i], 6, 0);
            lv_label_set_long_mode(radio_station_items_[i], LV_LABEL_LONG_SCROLL_CIRCULAR);
            lv_label_set_text(radio_station_items_[i], "");
            lv_obj_set_style_text_line_space(radio_station_items_[i], 4, 0);
            lv_obj_align(radio_station_items_[i], LV_ALIGN_TOP_LEFT, 5, 36 + i * 40);
        }
        
        // Hint at bottom
        lv_obj_t* hint = lv_label_create(radio_panel_);
        lv_label_set_text(hint, LV_SYMBOL_UP " " LV_SYMBOL_DOWN " ch\xe1\xbb\x8dn | BOOT = ph\xc3\xa1t");
        lv_obj_set_style_text_color(hint, lv_color_hex(0x556688), 0);
        lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);
        
        // Auto-hide timer (15 seconds)
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            self->HideRadioSelection();
        };
        timer_args.arg = this;
        timer_args.name = "radio_sel_timeout";
        esp_timer_create(&timer_args, &radio_selection_timer_);
        
        lvgl_port_unlock();
    }

    void ShowRadioSelection() {
        if (!radio_panel_) {
            CreateRadioSelectionPanel();
        }
        if (!radio_panel_) return;
        
        radio_selection_mode_ = true;
        int cur = RadioPlayer_GetCurrentStation();
        radio_selected_index_ = (cur >= 0) ? cur : 0;
        
        UpdateRadioSelection();
        
        lvgl_port_lock(0);
        lv_obj_remove_flag(radio_panel_, LV_OBJ_FLAG_HIDDEN);
        // Hide music panel while selecting
        if (music_panel_) lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();
        
        esp_timer_stop(radio_selection_timer_);
        esp_timer_start_once(radio_selection_timer_, 15000000);  // 15 seconds
    }

    void UpdateRadioSelection() {
        if (!radio_panel_) return;
        
        int count = RadioPlayer_GetStationCount();
        if (count == 0) return;
        
        int start = radio_selected_index_ - RADIO_VISIBLE_ITEMS / 2;
        if (start < 0) start = 0;
        if (start + RADIO_VISIBLE_ITEMS > count) {
            start = count - RADIO_VISIBLE_ITEMS;
            if (start < 0) start = 0;
        }
        
        lvgl_port_lock(0);
        
        char title[64];
        int cur_playing = RadioPlayer_GetCurrentStation();
        snprintf(title, sizeof(title), LV_SYMBOL_AUDIO " Radio (%d/%d)", 
                 radio_selected_index_ + 1, count);
        lv_label_set_text(radio_title_label_, title);
        
        for (int i = 0; i < RADIO_VISIBLE_ITEMS; i++) {
            int idx = start + i;
            if (idx >= count) {
                lv_label_set_text(radio_station_items_[i], "");
                lv_obj_set_style_bg_opa(radio_station_items_[i], LV_OPA_0, 0);
                continue;
            }
            
            const char* name = RadioPlayer_GetStationName(idx);
            char item_text[128];
            if (idx == cur_playing && RadioPlayer_GetState() >= 1) {
                snprintf(item_text, sizeof(item_text), LV_SYMBOL_PLAY " %s", name);
            } else {
                snprintf(item_text, sizeof(item_text), "%d. %s", idx + 1, name);
            }
            lv_label_set_text(radio_station_items_[i], item_text);
            
            if (idx == radio_selected_index_) {
                lv_obj_set_style_bg_color(radio_station_items_[i], lv_color_hex(0x00ff88), 0);
                lv_obj_set_style_bg_opa(radio_station_items_[i], LV_OPA_40, 0);
                lv_obj_set_style_text_color(radio_station_items_[i], lv_color_hex(0xffffff), 0);
                lv_obj_set_style_radius(radio_station_items_[i], 5, 0);
            } else if (idx == cur_playing && RadioPlayer_GetState() >= 1) {
                lv_obj_set_style_bg_opa(radio_station_items_[i], LV_OPA_20, 0);
                lv_obj_set_style_bg_color(radio_station_items_[i], lv_color_hex(0xff6b6b), 0);
                lv_obj_set_style_text_color(radio_station_items_[i], lv_color_hex(0xff6b6b), 0);
            } else {
                lv_obj_set_style_bg_opa(radio_station_items_[i], LV_OPA_0, 0);
                lv_obj_set_style_text_color(radio_station_items_[i], lv_color_hex(0xbdc3c7), 0);
            }
        }
        
        lvgl_port_unlock();
        
        esp_timer_stop(radio_selection_timer_);
        esp_timer_start_once(radio_selection_timer_, 15000000);
    }

    void HideRadioSelection() {
        radio_selection_mode_ = false;
        if (radio_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(radio_panel_, LV_OBJ_FLAG_HIDDEN);
            // Show music panel if radio/music playing
            if (music_panel_ && (radio_mode_ || music_mode_)) {
                lv_obj_remove_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
            }
            lvgl_port_unlock();
        }
        if (radio_selection_timer_) esp_timer_stop(radio_selection_timer_);
    }

    void RadioSelectionMoveUp() {
        if (!radio_selection_mode_) return;
        radio_selected_index_--;
        if (radio_selected_index_ < 0) radio_selected_index_ = RadioPlayer_GetStationCount() - 1;
        UpdateRadioSelection();
    }

    void RadioSelectionMoveDown() {
        if (!radio_selection_mode_) return;
        radio_selected_index_++;
        if (radio_selected_index_ >= RadioPlayer_GetStationCount()) radio_selected_index_ = 0;
        UpdateRadioSelection();
    }

    void RadioSelectionConfirm() {
        if (!radio_selection_mode_) return;
        int idx = radio_selected_index_;
        HideRadioSelection();
        StartRadio(idx);
    }

    // ===== Video Selection UI =====
    void CreateVideoSelectionPanel() {
        if (video_panel_) return;
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        video_panel_ = lv_obj_create(screen);
        lv_obj_set_size(video_panel_, 240, 240);
        lv_obj_align(video_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(video_panel_, lv_color_hex(0x0a0a28), 0);
        lv_obj_set_style_bg_grad_color(video_panel_, lv_color_hex(0x1a0a2e), 0);
        lv_obj_set_style_bg_grad_dir(video_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(video_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(video_panel_, 0, 0);
        lv_obj_set_style_radius(video_panel_, 0, 0);
        lv_obj_set_style_pad_all(video_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(video_panel_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_add_flag(video_panel_, LV_OBJ_FLAG_HIDDEN);
        
        video_title_label_ = lv_label_create(video_panel_);
        lv_obj_set_style_text_font(video_title_label_, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(video_title_label_, lv_color_hex(0x9b59b6), 0);
        lv_label_set_text(video_title_label_, LV_SYMBOL_VIDEO " Video");
        lv_obj_align(video_title_label_, LV_ALIGN_TOP_MID, 0, 8);
        
        lv_obj_t* line = lv_obj_create(video_panel_);
        lv_obj_set_size(line, 200, 2);
        lv_obj_align(line, LV_ALIGN_TOP_MID, 0, 28);
        lv_obj_set_style_bg_color(line, lv_color_hex(0x9b59b6), 0);
        lv_obj_set_style_bg_opa(line, LV_OPA_60, 0);
        lv_obj_set_style_border_width(line, 0, 0);
        lv_obj_set_style_radius(line, 1, 0);
        
        for (int i = 0; i < VIDEO_VISIBLE_ITEMS; i++) {
            video_items_[i] = lv_label_create(video_panel_);
            lv_obj_set_style_text_font(video_items_[i], &font_vietnamese_16, 0);
            lv_obj_set_style_text_color(video_items_[i], lv_color_hex(0xecf0f1), 0);
            lv_obj_set_width(video_items_[i], 220);
            lv_obj_set_style_pad_left(video_items_[i], 10, 0);
            lv_obj_set_style_pad_ver(video_items_[i], 6, 0);
            lv_label_set_long_mode(video_items_[i], LV_LABEL_LONG_SCROLL_CIRCULAR);
            lv_label_set_text(video_items_[i], "");
            lv_obj_set_style_text_line_space(video_items_[i], 4, 0);
            lv_obj_align(video_items_[i], LV_ALIGN_TOP_LEFT, 5, 36 + i * 40);
        }
        
        lv_obj_t* hint = lv_label_create(video_panel_);
        lv_label_set_text(hint, LV_SYMBOL_UP " " LV_SYMBOL_DOWN " ch\xe1\xbb\x8dn | BOOT = ph\xc3\xa1t");
        lv_obj_set_style_text_color(hint, lv_color_hex(0x556688), 0);
        lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);
        
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            self->HideVideoSelection();
        };
        timer_args.arg = this;
        timer_args.name = "video_sel_timeout";
        esp_timer_create(&timer_args, &video_selection_timer_);
        
        lvgl_port_unlock();
    }

    void ShowVideoSelection() {
        // Ensure player exists and has scanned
        if (!minitv_player_) {
            minitv_player_ = new MiniTvPlayer(panel_, GetAudioCodec(), 240, 240);
            minitv_player_->SetRepeatMode(MiniTvRepeatMode::REPEAT_ALL);
            minitv_player_->OnDisplayAcquire([]() { lvgl_port_lock(0); });
            minitv_player_->OnDisplayRelease([]() { lvgl_port_unlock(); });
            minitv_player_->OnPlaybackFinished([this]() {
                ESP_LOGI(TAG, "Video playback finished");
                StopVideoMode();
            });
            minitv_player_->OnTrackChanged([this](const std::string& name) {
                ESP_LOGI(TAG, "Video track: %s", name.c_str());
            });
            minitv_player_->OnError([this](const std::string& err) {
                ESP_LOGE(TAG, "Video error: %s", err.c_str());
                StopVideoMode();
            });
        }
        if (minitv_player_->GetPlaylistSize() == 0) {
            minitv_player_->ScanDirectory(std::string(SDCARD_MOUNT_POINT));
        }
        if (minitv_player_->GetPlaylistSize() == 0) {
            GetDisplay()->ShowNotification("Can file .mjpeg");
            return;
        }

        if (!video_panel_) CreateVideoSelectionPanel();
        if (!video_panel_) return;
        
        video_selection_mode_ = true;
        int cur = minitv_player_->GetCurrentIndex();
        video_selected_index_ = (cur >= 0) ? cur : 0;
        
        UpdateVideoSelection();
        
        lvgl_port_lock(0);
        lv_obj_remove_flag(video_panel_, LV_OBJ_FLAG_HIDDEN);
        if (music_panel_) lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();
        
        esp_timer_stop(video_selection_timer_);
        esp_timer_start_once(video_selection_timer_, 15000000);
    }

    void UpdateVideoSelection() {
        if (!video_panel_ || !minitv_player_) return;
        
        int count = minitv_player_->GetPlaylistSize();
        if (count == 0) return;
        
        int start = video_selected_index_ - VIDEO_VISIBLE_ITEMS / 2;
        if (start < 0) start = 0;
        if (start + VIDEO_VISIBLE_ITEMS > count) {
            start = count - VIDEO_VISIBLE_ITEMS;
            if (start < 0) start = 0;
        }
        
        lvgl_port_lock(0);
        
        char title[64];
        int cur_playing = minitv_player_->GetCurrentIndex();
        snprintf(title, sizeof(title), LV_SYMBOL_VIDEO " Video (%d/%d)", 
                 video_selected_index_ + 1, count);
        lv_label_set_text(video_title_label_, title);
        
        for (int i = 0; i < VIDEO_VISIBLE_ITEMS; i++) {
            int idx = start + i;
            if (idx >= count) {
                lv_label_set_text(video_items_[i], "");
                lv_obj_set_style_bg_opa(video_items_[i], LV_OPA_0, 0);
                continue;
            }
            
            std::string name = minitv_player_->GetVideoName(idx);
            char item_text[128];
            if (idx == cur_playing && minitv_player_->GetState() == MiniTvState::PLAYING) {
                snprintf(item_text, sizeof(item_text), LV_SYMBOL_PLAY " %s", name.c_str());
            } else {
                snprintf(item_text, sizeof(item_text), "%d. %s", idx + 1, name.c_str());
            }
            lv_label_set_text(video_items_[i], item_text);
            
            if (idx == video_selected_index_) {
                lv_obj_set_style_bg_color(video_items_[i], lv_color_hex(0x9b59b6), 0);
                lv_obj_set_style_bg_opa(video_items_[i], LV_OPA_40, 0);
                lv_obj_set_style_text_color(video_items_[i], lv_color_hex(0xffffff), 0);
                lv_obj_set_style_radius(video_items_[i], 5, 0);
            } else if (idx == cur_playing && minitv_player_->GetState() == MiniTvState::PLAYING) {
                lv_obj_set_style_bg_opa(video_items_[i], LV_OPA_20, 0);
                lv_obj_set_style_bg_color(video_items_[i], lv_color_hex(0xff6b6b), 0);
                lv_obj_set_style_text_color(video_items_[i], lv_color_hex(0xff6b6b), 0);
            } else {
                lv_obj_set_style_bg_opa(video_items_[i], LV_OPA_0, 0);
                lv_obj_set_style_text_color(video_items_[i], lv_color_hex(0xbdc3c7), 0);
            }
        }
        
        lvgl_port_unlock();
        
        esp_timer_stop(video_selection_timer_);
        esp_timer_start_once(video_selection_timer_, 15000000);
    }

    void HideVideoSelection() {
        video_selection_mode_ = false;
        if (video_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(video_panel_, LV_OBJ_FLAG_HIDDEN);
            if (music_panel_ && (minitv_mode_ || music_mode_)) {
                lv_obj_remove_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
            }
            lvgl_port_unlock();
        }
        if (video_selection_timer_) esp_timer_stop(video_selection_timer_);
    }

    void VideoSelectionMoveUp() {
        if (!video_selection_mode_) return;
        video_selected_index_--;
        if (video_selected_index_ < 0) video_selected_index_ = minitv_player_->GetPlaylistSize() - 1;
        UpdateVideoSelection();
    }

    void VideoSelectionMoveDown() {
        if (!video_selection_mode_) return;
        video_selected_index_++;
        if (video_selected_index_ >= minitv_player_->GetPlaylistSize()) video_selected_index_ = 0;
        UpdateVideoSelection();
    }

    void VideoSelectionConfirm() {
        if (!video_selection_mode_) return;
        int idx = video_selected_index_;
        HideVideoSelection();
        PlayVideoAt(idx);
    }

    void PlayVideoAt(int index) {
        if (!minitv_player_ || index < 0 || index >= minitv_player_->GetPlaylistSize()) return;
        
        // Enter video mode if not already
        if (!minitv_mode_) {
            if (music_mode_) StopMusicMode();
            if (radio_mode_) StopRadio();
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            if (walkie_mode_) ExitWalkieMode();
#endif
            StreamPlayer_Stop();

            minitv_mode_ = true;
            auto& app = Application::GetInstance();
            app.GetAudioService().EnableWakeWordDetection(false);
            app.GetAudioService().SuspendPowerManagement();
            power_save_timer_->SetEnabled(false);

            // Auto LED: switch to music-reactive for video
            if (!music_led_active_) {
                led_state_t* led = get_led_state();
                led_saved_before_music_ = *led;
                music_led_active_ = true;
                ninja_led_set_mode(LED_MODE_MUSIC_REACTIVE);
            }

            ESP_LOGI(TAG, "Video: isolated mode (wake_word=OFF, power_mgmt=OFF, MQTT=alive)");
        }
        
        minitv_player_->PlayAt(index);
        ESP_LOGI(TAG, "Video playing: %s", minitv_player_->GetVideoName(index).c_str());
    }

    struct RadioStartParams {
        XINGZHI_CUBE_1_54TFT_WIFI* self;
        int station;
    };

    void StartRadio(int station_index = 0) {
        // Defer to a FreeRTOS task — button callbacks run on esp_timer task
        // which has limited stack and cannot create std::thread safely
        auto* params = new RadioStartParams{this, station_index};
        
        // Allocate task stack from PSRAM (internal SRAM is too low)
        // Use static vars so we can free on next call (vTaskDelete doesn't free static task memory)
        static StackType_t* s_radio_stack = nullptr;
        static StaticTask_t* s_radio_tcb = nullptr;
        if (s_radio_stack) { heap_caps_free(s_radio_stack); s_radio_stack = nullptr; }
        if (s_radio_tcb) { heap_caps_free(s_radio_tcb); s_radio_tcb = nullptr; }
        
        const size_t RADIO_START_STACK = 4096;
        s_radio_stack = (StackType_t*)heap_caps_malloc(RADIO_START_STACK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_radio_tcb = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_radio_stack || !s_radio_tcb) {
            ESP_LOGE(TAG, "StartRadio: failed to alloc PSRAM stack");
            if (s_radio_stack) { heap_caps_free(s_radio_stack); s_radio_stack = nullptr; }
            if (s_radio_tcb) { heap_caps_free(s_radio_tcb); s_radio_tcb = nullptr; }
            delete params;
            return;
        }
        
        xTaskCreateStaticPinnedToCore([](void* arg) {
            auto* p = static_cast<RadioStartParams*>(arg);
            auto* self = p->self;
            int station = p->station;
            delete p;

            // Stop other modes
            if (self->music_mode_) self->StopMusicMode();
            if (self->minitv_mode_) self->StopVideoMode();
            StreamPlayer_Stop();
            
            self->radio_mode_ = true;
            self->radio_start_time_ = esp_timer_get_time();
            
            auto& app = Application::GetInstance();
            app.GetAudioService().EnableWakeWordDetection(false);
            app.GetAudioService().SuspendPowerManagement();
            self->power_save_timer_->SetEnabled(false);
            ESP_LOGI(TAG, "Radio: isolated mode (wake_word=OFF, power_mgmt=OFF, MQTT=alive)");
            
            if (!RadioPlayer_PlayStation(station)) {
                ESP_LOGE(TAG, "Radio: failed to start, restoring services");
                self->radio_mode_ = false;
                self->power_save_timer_->SetEnabled(true);
                app.GetAudioService().ResumePowerManagement();
                app.GetAudioService().EnableWakeWordDetection(true);
                self->GetDisplay()->ShowNotification("Radio: Loi!");
            } else {
                const char* name = RadioPlayer_GetStationName(station);
                self->GetDisplay()->ShowNotification(std::string("Radio: ") + name);
                ESP_LOGI(TAG, "Radio started: %s", name);
            }
            
            vTaskDelete(nullptr);
        }, "start_radio", RADIO_START_STACK, params, 5, s_radio_stack, s_radio_tcb, tskNO_AFFINITY);
    }

    void StopRadio() {
        if (!radio_mode_) return;
        radio_mode_ = false;
        RadioPlayer_Stop();
        
        auto& app = Application::GetInstance();
        
        // === Restore all system services ===
        // 1. Re-enable power save timer
        power_save_timer_->SetEnabled(true);
        
        // 2. Resume AudioService power management
        app.GetAudioService().ResumePowerManagement();
        
        // 3. Re-enable wake word detection
        app.GetAudioService().EnableWakeWordDetection(true);
        
        ESP_LOGI(TAG, "Radio stopped, all services restored");
        
        GetDisplay()->ShowNotification("Radio OFF");
    }

    // ===== Video Mode (MiniTV Player) =====
    void StartVideoMode() {
        // Show video selection list instead of auto-playing
        ShowVideoSelection();
    }

    void StopVideoMode() {
        // Always close the selection UI if open
        if (video_selection_mode_) HideVideoSelection();

        if (!minitv_mode_) return;
        minitv_mode_ = false;

        // minitv_player_->Stop() blocks (vTaskDelay) waiting for tasks to finish.
        // Button callbacks run on esp_timer task — must NOT block.
        // Defer the stop to a short-lived task.
        if (minitv_player_) {
            struct StopCtx {
                MiniTvPlayer* player;
                XINGZHI_CUBE_1_54TFT_WIFI* self;
            };
            auto* ctx = new StopCtx{minitv_player_, this};
            xTaskCreateWithCaps([](void* arg) {
                auto* c = static_cast<StopCtx*>(arg);
                c->player->Stop();

                // Restore LED state
                if (c->self->music_led_active_) {
                    led_state_t* led = get_led_state();
                    *led = c->self->led_saved_before_music_;
                    ninja_led_update();
                    c->self->music_led_active_ = false;
                }

                auto& app = Application::GetInstance();
                c->self->power_save_timer_->SetEnabled(true);
                app.GetAudioService().ResumePowerManagement();
                app.GetAudioService().EnableWakeWordDetection(true);

                ESP_LOGI(TAG, "Video stopped, all services restored");
                c->self->GetDisplay()->ShowNotification("Video OFF");
                delete c;
                vTaskDeleteWithCaps(nullptr);
            }, "stop_video", 3072, ctx, 5, nullptr, MALLOC_CAP_SPIRAM);
        } else {
            // Restore LED state
            if (music_led_active_) {
                led_state_t* led = get_led_state();
                *led = led_saved_before_music_;
                ninja_led_update();
                music_led_active_ = false;
            }

            auto& app = Application::GetInstance();
            power_save_timer_->SetEnabled(true);
            app.GetAudioService().ResumePowerManagement();
            app.GetAudioService().EnableWakeWordDetection(true);
            ESP_LOGI(TAG, "Video stopped, all services restored");
            GetDisplay()->ShowNotification("Video OFF");
        }
    }

    void ToggleLed() {
        led_state_t* led = get_led_state();
        if (led->mode == LED_MODE_OFF || led->brightness == 0) {
            // Turn ON: restore last mode/brightness or use defaults
            if (led->mode == LED_MODE_OFF) led->mode = LED_MODE_SOLID;
            if (led->brightness == 0) led->brightness = 50;
            ninja_led_set_mode(led->mode);
            ninja_led_set_brightness(led->brightness);
            GetDisplay()->ShowNotification("LED ON");
            ESP_LOGI(TAG, "LED toggled ON (mode=%d, brightness=%d)", led->mode, led->brightness);
        } else {
            // Turn OFF
            ninja_led_off();
            GetDisplay()->ShowNotification("LED OFF");
            ESP_LOGI(TAG, "LED toggled OFF");
        }
        save_led_state_to_nvs();
    }

    void CreateMusicDisplay() {
        if (music_panel_) return;  // Already created
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        // ===== Full-screen overlay with gradient background =====
        music_panel_ = lv_obj_create(screen);
        lv_obj_set_size(music_panel_, 240, 240);
        lv_obj_align(music_panel_, LV_ALIGN_CENTER, 0, 0);
        // Dark gradient background: deep navy to dark purple
        lv_obj_set_style_bg_color(music_panel_, lv_color_hex(0x0a0a1a), 0);
        lv_obj_set_style_bg_grad_color(music_panel_, lv_color_hex(0x1a0a2e), 0);
        lv_obj_set_style_bg_grad_dir(music_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(music_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(music_panel_, 0, 0);
        lv_obj_set_style_radius(music_panel_, 0, 0);
        lv_obj_set_style_pad_all(music_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(music_panel_, LV_SCROLLBAR_MODE_OFF);
        
        // ===== Decorative top accent line (neon pink, compact) =====
        lv_obj_t* accent_line = lv_obj_create(music_panel_);
        lv_obj_set_size(accent_line, 160, 2);
        lv_obj_align(accent_line, LV_ALIGN_TOP_MID, 0, 3);
        lv_obj_set_style_bg_color(accent_line, lv_color_hex(0xff1493), 0);
        lv_obj_set_style_bg_opa(accent_line, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(accent_line, 0, 0);
        lv_obj_set_style_radius(accent_line, 1, 0);
        lv_obj_set_style_shadow_color(accent_line, lv_color_hex(0xff1493), 0);
        lv_obj_set_style_shadow_width(accent_line, 10, 0);
        lv_obj_set_style_shadow_spread(accent_line, 2, 0);
        lv_obj_set_style_shadow_opa(accent_line, LV_OPA_50, 0);
        
        // ===== Compact music icon (small circle) + state label inline =====
        music_icon_bg_ = lv_obj_create(music_panel_);
        lv_obj_set_size(music_icon_bg_, 30, 30);
        lv_obj_align(music_icon_bg_, LV_ALIGN_TOP_MID, -55, 6);
        lv_obj_set_style_bg_color(music_icon_bg_, lv_color_hex(0x1e0a3c), 0);
        lv_obj_set_style_bg_opa(music_icon_bg_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(music_icon_bg_, lv_color_hex(0xff1493), 0);
        lv_obj_set_style_border_width(music_icon_bg_, 1, 0);
        lv_obj_set_style_border_opa(music_icon_bg_, LV_OPA_70, 0);
        lv_obj_set_style_radius(music_icon_bg_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_shadow_color(music_icon_bg_, lv_color_hex(0xff1493), 0);
        lv_obj_set_style_shadow_width(music_icon_bg_, 8, 0);
        lv_obj_set_style_shadow_spread(music_icon_bg_, 2, 0);
        lv_obj_set_style_shadow_opa(music_icon_bg_, LV_OPA_30, 0);
        lv_obj_set_style_pad_all(music_icon_bg_, 0, 0);
        
        music_icon_label_ = lv_label_create(music_icon_bg_);
        lv_label_set_text(music_icon_label_, LV_SYMBOL_AUDIO);
        lv_obj_set_style_text_color(music_icon_label_, lv_color_hex(0xff69b4), 0);
        lv_obj_set_style_text_font(music_icon_label_, &lv_font_montserrat_14, 0);
        lv_obj_center(music_icon_label_);
        
        // ===== State label (inline next to icon) =====
        music_state_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_state_label_, "");
        lv_obj_align(music_state_label_, LV_ALIGN_TOP_MID, 15, 10);
        lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0x00ff88), 0);
        lv_obj_set_style_text_font(music_state_label_, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_letter_space(music_state_label_, 1, 0);
        
        // ===== Track Title =====
        music_title_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_title_label_, "");
        lv_obj_set_width(music_title_label_, 220);
        lv_obj_align(music_title_label_, LV_ALIGN_TOP_MID, 0, 42);
        lv_label_set_long_mode(music_title_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_text_align(music_title_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(music_title_label_, GetTextFont(), 0);
        lv_obj_set_style_text_color(music_title_label_, lv_color_hex(0xffffff), 0);
        
        // ===== Artist / folder label (muted blue-white) =====
        music_artist_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_artist_label_, "");
        lv_obj_set_width(music_artist_label_, 220);
        lv_obj_align(music_artist_label_, LV_ALIGN_TOP_MID, 0, 66);
        lv_label_set_long_mode(music_artist_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_text_align(music_artist_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(music_artist_label_, lv_color_hex(0x8899bb), 0);
        lv_obj_set_style_text_font(music_artist_label_, GetTextFont(), 0);
        
        // ===== Progress bar (slim, neon glow) =====

        music_progress_bar_ = lv_bar_create(music_panel_);
        lv_obj_set_size(music_progress_bar_, 200, 4);
        lv_obj_align(music_progress_bar_, LV_ALIGN_TOP_MID, 0, 90);
        lv_bar_set_range(music_progress_bar_, 0, 100);
        lv_bar_set_value(music_progress_bar_, 0, LV_ANIM_OFF);
        // Track background
        lv_obj_set_style_bg_color(music_progress_bar_, lv_color_hex(0x1a1a3e), 0);
        lv_obj_set_style_bg_opa(music_progress_bar_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(music_progress_bar_, 2, 0);
        // Indicator (neon pink with glow)
        lv_obj_set_style_bg_color(music_progress_bar_, lv_color_hex(0xff1493), LV_PART_INDICATOR);
        lv_obj_set_style_bg_grad_color(music_progress_bar_, lv_color_hex(0xff69b4), LV_PART_INDICATOR);
        lv_obj_set_style_bg_grad_dir(music_progress_bar_, LV_GRAD_DIR_HOR, LV_PART_INDICATOR);
        lv_obj_set_style_radius(music_progress_bar_, 2, LV_PART_INDICATOR);
        lv_obj_set_style_shadow_color(music_progress_bar_, lv_color_hex(0xff1493), LV_PART_INDICATOR);
        lv_obj_set_style_shadow_width(music_progress_bar_, 6, LV_PART_INDICATOR);
        lv_obj_set_style_shadow_spread(music_progress_bar_, 1, LV_PART_INDICATOR);
        lv_obj_set_style_shadow_opa(music_progress_bar_, LV_OPA_50, LV_PART_INDICATOR);
        
        // ===== Time label (below progress bar: "1:23 / 3:45") =====
        music_time_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_time_label_, "");
        lv_obj_align(music_time_label_, LV_ALIGN_TOP_MID, 0, 98);
        lv_obj_set_style_text_color(music_time_label_, lv_color_hex(0x8899bb), 0);
        lv_obj_set_style_text_font(music_time_label_, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_align(music_time_label_, LV_TEXT_ALIGN_CENTER, 0);
        
        // ===== Current lyric line (bright white, 16px noto with Vietnamese, wrap) =====
        music_track_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_track_label_, "");
        lv_obj_set_size(music_track_label_, 236, 48);  // Full width, multi-line
        lv_obj_align(music_track_label_, LV_ALIGN_TOP_MID, 0, 116);
        lv_label_set_long_mode(music_track_label_, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(music_track_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(music_track_label_, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_font(music_track_label_, GetTextFont(), 0);
        
        // ===== Next lyric label (preview, lighter white, same 16px noto) =====
        music_next_lyric_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_next_lyric_label_, "");
        lv_obj_set_size(music_next_lyric_label_, 236, 40);  // Full width, multi-line
        lv_obj_align(music_next_lyric_label_, LV_ALIGN_TOP_MID, 0, 170);
        lv_label_set_long_mode(music_next_lyric_label_, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(music_next_lyric_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(music_next_lyric_label_, lv_color_hex(0xaabbcc), 0);
        lv_obj_set_style_text_opa(music_next_lyric_label_, LV_OPA_70, 0);
        lv_obj_set_style_text_font(music_next_lyric_label_, GetTextFont(), 0);
        
        // ===== Spectrum bars (music visualizer, original size) =====
        // Colors cycling through neon spectrum
        const uint32_t bar_colors[] = {
            0xFF1493, 0xFF69B4, 0x00FF88, 0x00FFFF, 
            0x7B68EE, 0xFF6B6B, 0xFFD700, 0x00CED1,
            0xFF1493, 0xFF69B4, 0x00FF88, 0x00FFFF
        };
        for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
            spectrum_bars_[i] = lv_obj_create(music_panel_);
            lv_obj_set_size(spectrum_bars_[i], 10, 20);  // Original size
            lv_obj_align(spectrum_bars_[i], LV_ALIGN_BOTTOM_MID, 
                        (i - SPECTRUM_BAR_COUNT/2) * 16 + 8, -10);
            lv_obj_set_style_bg_color(spectrum_bars_[i], lv_color_hex(bar_colors[i]), 0);
            lv_obj_set_style_bg_opa(spectrum_bars_[i], LV_OPA_90, 0);
            lv_obj_set_style_border_width(spectrum_bars_[i], 0, 0);
            lv_obj_set_style_radius(spectrum_bars_[i], 3, 0);
            lv_obj_set_style_shadow_color(spectrum_bars_[i], lv_color_hex(bar_colors[i]), 0);
            lv_obj_set_style_shadow_width(spectrum_bars_[i], 8, 0);
            lv_obj_set_style_shadow_spread(spectrum_bars_[i], 2, 0);
            lv_obj_set_style_shadow_opa(spectrum_bars_[i], LV_OPA_60, 0);
            spectrum_heights_[i] = 20;
        }
        
        // ===== Multi-color Arc Rings (like smartwatch activity rings) =====
        // 3 concentric arcs with different colors, thicker, wider
        const uint32_t arc_ring_colors[SD_ARC_RING_COUNT] = {
            0x00ffcc, // Outermost: cyan-green
            0xaa66ff, // Purple
            0xffaa33  // Innermost: Orange-yellow
        };
        const int arc_ring_sizes[SD_ARC_RING_COUNT] = {140, 118, 96};
        const int arc_ring_widths[SD_ARC_RING_COUNT] = {8, 8, 8};
        
        for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
            sd_arc_rings_[i] = lv_arc_create(music_panel_);
            lv_obj_set_size(sd_arc_rings_[i], arc_ring_sizes[i], arc_ring_sizes[i]);
            lv_obj_align(sd_arc_rings_[i], LV_ALIGN_TOP_MID, 0, 4 + (140 - arc_ring_sizes[i]) / 2);
            lv_arc_set_bg_angles(sd_arc_rings_[i], 0, 360);
            lv_arc_set_rotation(sd_arc_rings_[i], 180);
            lv_arc_set_angles(sd_arc_rings_[i], 0, 80 + i * 40);
            lv_obj_remove_style(sd_arc_rings_[i], NULL, LV_PART_KNOB);
            lv_obj_clear_flag(sd_arc_rings_[i], LV_OBJ_FLAG_CLICKABLE);
            // Background arc (dim track)
            lv_obj_set_style_arc_width(sd_arc_rings_[i], arc_ring_widths[i], LV_PART_MAIN);
            lv_obj_set_style_arc_color(sd_arc_rings_[i], lv_color_hex(0x111128), LV_PART_MAIN);
            lv_obj_set_style_arc_opa(sd_arc_rings_[i], LV_OPA_70, LV_PART_MAIN);
            // Colored indicator
            lv_obj_set_style_arc_width(sd_arc_rings_[i], arc_ring_widths[i], LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(sd_arc_rings_[i], lv_color_hex(arc_ring_colors[i]), LV_PART_INDICATOR);
            lv_obj_set_style_arc_opa(sd_arc_rings_[i], LV_OPA_90, LV_PART_INDICATOR);
            lv_obj_set_style_arc_rounded(sd_arc_rings_[i], true, LV_PART_INDICATOR);
            // Transparent bg
            lv_obj_set_style_bg_opa(sd_arc_rings_[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(sd_arc_rings_[i], 0, 0);
            lv_obj_set_style_pad_all(sd_arc_rings_[i], 0, 0);
            
            sd_arc_targets_[i] = 80 + i * 40;
            sd_arc_current_[i] = 80 + i * 40;
            
            lv_obj_add_flag(sd_arc_rings_[i], LV_OBJ_FLAG_HIDDEN);
        }
        
        // Inner filled circle (album art area) - sits inside the arcs
        sd_album_inner_ = lv_obj_create(music_panel_);
        lv_obj_set_size(sd_album_inner_, 64, 64);
        lv_obj_align(sd_album_inner_, LV_ALIGN_TOP_MID, 0, 42);
        lv_obj_set_style_radius(sd_album_inner_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(sd_album_inner_, lv_color_hex(0x0a0e1e), 0);
        lv_obj_set_style_bg_opa(sd_album_inner_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(sd_album_inner_, lv_color_hex(0x222244), 0);
        lv_obj_set_style_border_width(sd_album_inner_, 1, 0);
        lv_obj_set_style_border_opa(sd_album_inner_, LV_OPA_60, 0);
        lv_obj_set_style_pad_all(sd_album_inner_, 0, 0);
        lv_obj_set_scrollbar_mode(sd_album_inner_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_clear_flag(sd_album_inner_, LV_OBJ_FLAG_SCROLLABLE);
        
        // Music icon inside the center circle
        sd_album_icon_ = lv_label_create(sd_album_inner_);
        lv_label_set_text(sd_album_icon_, LV_SYMBOL_AUDIO);
        lv_obj_center(sd_album_icon_);
        lv_obj_set_style_text_color(sd_album_icon_, lv_color_hex(0x88aaff), 0);
        lv_obj_set_style_text_font(sd_album_icon_, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_opa(sd_album_icon_, LV_OPA_70, 0);
        
        // Hide SD-specific widgets initially
        lv_obj_add_flag(sd_album_inner_, LV_OBJ_FLAG_HIDDEN);
        
        // SD time labels: left (elapsed) and right (track info)
        sd_time_left_ = lv_label_create(music_panel_);
        lv_label_set_text(sd_time_left_, "0:00");
        lv_obj_align(sd_time_left_, LV_ALIGN_TOP_LEFT, 20, 181);
        lv_obj_set_style_text_color(sd_time_left_, lv_color_hex(0x99aabb), 0);
        lv_obj_set_style_text_font(sd_time_left_, &lv_font_montserrat_14, 0);
        lv_obj_add_flag(sd_time_left_, LV_OBJ_FLAG_HIDDEN);
        
        sd_time_right_ = lv_label_create(music_panel_);
        lv_label_set_text(sd_time_right_, "");
        lv_obj_align(sd_time_right_, LV_ALIGN_TOP_RIGHT, -20, 181);
        lv_obj_set_style_text_color(sd_time_right_, lv_color_hex(0x99aabb), 0);
        lv_obj_set_style_text_font(sd_time_right_, &lv_font_montserrat_14, 0);
        lv_obj_add_flag(sd_time_right_, LV_OBJ_FLAG_HIDDEN);
        
        // SD control icons row
        sd_ctrl_row_ = lv_obj_create(music_panel_);
        lv_obj_set_size(sd_ctrl_row_, 200, 30);
        lv_obj_align(sd_ctrl_row_, LV_ALIGN_TOP_MID, 0, 198);
        lv_obj_set_style_bg_opa(sd_ctrl_row_, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(sd_ctrl_row_, 0, 0);
        lv_obj_set_style_pad_all(sd_ctrl_row_, 0, 0);
        lv_obj_set_scrollbar_mode(sd_ctrl_row_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_clear_flag(sd_ctrl_row_, LV_OBJ_FLAG_SCROLLABLE);
        
        sd_ctrl_prev_ = lv_label_create(sd_ctrl_row_);
        lv_label_set_text(sd_ctrl_prev_, LV_SYMBOL_PREV);
        lv_obj_align(sd_ctrl_prev_, LV_ALIGN_CENTER, -40, 0);
        lv_obj_set_style_text_color(sd_ctrl_prev_, lv_color_hex(0xccddee), 0);
        lv_obj_set_style_text_font(sd_ctrl_prev_, &lv_font_montserrat_14, 0);
        
        sd_ctrl_play_ = lv_label_create(sd_ctrl_row_);
        lv_label_set_text(sd_ctrl_play_, LV_SYMBOL_PAUSE);
        lv_obj_align(sd_ctrl_play_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_text_color(sd_ctrl_play_, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_font(sd_ctrl_play_, &lv_font_montserrat_14, 0);
        
        sd_ctrl_next_ = lv_label_create(sd_ctrl_row_);
        lv_label_set_text(sd_ctrl_next_, LV_SYMBOL_NEXT);
        lv_obj_align(sd_ctrl_next_, LV_ALIGN_CENTER, 40, 0);
        lv_obj_set_style_text_color(sd_ctrl_next_, lv_color_hex(0xccddee), 0);
        lv_obj_set_style_text_font(sd_ctrl_next_, &lv_font_montserrat_14, 0);
        
        // Repeat mode icon (right of next button)
        sd_repeat_label_ = lv_label_create(sd_ctrl_row_);
        lv_label_set_text(sd_repeat_label_, "");
        lv_obj_align(sd_repeat_label_, LV_ALIGN_CENTER, 80, 0);
        lv_obj_set_style_text_color(sd_repeat_label_, lv_color_hex(0x66ddff), 0);
        lv_obj_set_style_text_font(sd_repeat_label_, &lv_font_montserrat_14, 0);
        lv_obj_add_flag(sd_repeat_label_, LV_OBJ_FLAG_HIDDEN);
        
        lv_obj_add_flag(sd_ctrl_row_, LV_OBJ_FLAG_HIDDEN);
        
        // Initially hidden
        lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        music_display_visible_ = false;
        
        lvgl_port_unlock();
    }

    void CreateVolumePopup() {
        if (volume_popup_) return;  // Already created
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        // ===== Volume popup container =====
        volume_popup_ = lv_obj_create(screen);
        lv_obj_set_size(volume_popup_, 180, 70);
        lv_obj_align(volume_popup_, LV_ALIGN_TOP_MID, 0, 40);
        // Semi-transparent dark background
        lv_obj_set_style_bg_color(volume_popup_, lv_color_hex(0x1a1a2e), 0);
        lv_obj_set_style_bg_opa(volume_popup_, LV_OPA_90, 0);
        lv_obj_set_style_border_color(volume_popup_, lv_color_hex(0x3498db), 0);
        lv_obj_set_style_border_width(volume_popup_, 2, 0);
        lv_obj_set_style_border_opa(volume_popup_, LV_OPA_70, 0);
        lv_obj_set_style_radius(volume_popup_, 12, 0);
        lv_obj_set_style_pad_all(volume_popup_, 8, 0);
        lv_obj_set_scrollbar_mode(volume_popup_, LV_SCROLLBAR_MODE_OFF);
        // Shadow for depth
        lv_obj_set_style_shadow_color(volume_popup_, lv_color_hex(0x000000), 0);
        lv_obj_set_style_shadow_width(volume_popup_, 15, 0);
        lv_obj_set_style_shadow_spread(volume_popup_, 2, 0);
        lv_obj_set_style_shadow_opa(volume_popup_, LV_OPA_50, 0);
        
        // ===== Volume icon =====
        volume_icon_label_ = lv_label_create(volume_popup_);
        lv_label_set_text(volume_icon_label_, LV_SYMBOL_VOLUME_MAX);
        lv_obj_align(volume_icon_label_, LV_ALIGN_TOP_LEFT, 4, 4);
        lv_obj_set_style_text_color(volume_icon_label_, lv_color_hex(0x3498db), 0);
        lv_obj_set_style_text_font(volume_icon_label_, &lv_font_montserrat_14, 0);
        
        // ===== Volume value label =====
        volume_value_label_ = lv_label_create(volume_popup_);
        lv_label_set_text(volume_value_label_, "70%");
        lv_obj_align(volume_value_label_, LV_ALIGN_TOP_RIGHT, -4, 4);
        lv_obj_set_style_text_color(volume_value_label_, lv_color_hex(0xecf0f1), 0);
        lv_obj_set_style_text_font(volume_value_label_, &lv_font_montserrat_14, 0);
        
        // ===== Volume progress bar =====
        volume_bar_ = lv_bar_create(volume_popup_);
        lv_obj_set_size(volume_bar_, 160, 14);
        lv_obj_align(volume_bar_, LV_ALIGN_BOTTOM_MID, 0, -4);
        lv_bar_set_range(volume_bar_, 0, 100);
        lv_bar_set_value(volume_bar_, 70, LV_ANIM_OFF);
        // Track background
        lv_obj_set_style_bg_color(volume_bar_, lv_color_hex(0x2c3e50), 0);
        lv_obj_set_style_bg_opa(volume_bar_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(volume_bar_, 7, 0);
        // Indicator
        lv_obj_set_style_bg_color(volume_bar_, lv_color_hex(0x3498db), LV_PART_INDICATOR);
        lv_obj_set_style_bg_grad_color(volume_bar_, lv_color_hex(0x2ecc71), LV_PART_INDICATOR);
        lv_obj_set_style_bg_grad_dir(volume_bar_, LV_GRAD_DIR_HOR, LV_PART_INDICATOR);
        lv_obj_set_style_radius(volume_bar_, 7, LV_PART_INDICATOR);
        
        // Initially hidden
        lv_obj_add_flag(volume_popup_, LV_OBJ_FLAG_HIDDEN);
        
        // Create timer for auto-hide
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            if (self->volume_popup_) {
                lvgl_port_lock(0);
                lv_obj_add_flag(self->volume_popup_, LV_OBJ_FLAG_HIDDEN);
                lvgl_port_unlock();
            }
        };
        timer_args.arg = this;
        timer_args.name = "vol_popup";
        esp_timer_create(&timer_args, &volume_popup_timer_);
        
        lvgl_port_unlock();
    }

    void ShowVolumePopup(int volume) {
        if (!volume_popup_) {
            CreateVolumePopup();
        }
        if (!volume_popup_) return;
        
        lvgl_port_lock(0);
        
        // Update icon based on volume level
        if (volume == 0) {
            lv_label_set_text(volume_icon_label_, LV_SYMBOL_MUTE);
            lv_obj_set_style_text_color(volume_icon_label_, lv_color_hex(0xe74c3c), 0);
        } else if (volume < 30) {
            lv_label_set_text(volume_icon_label_, LV_SYMBOL_VOLUME_MID);
            lv_obj_set_style_text_color(volume_icon_label_, lv_color_hex(0xf39c12), 0);
        } else {
            lv_label_set_text(volume_icon_label_, LV_SYMBOL_VOLUME_MAX);
            lv_obj_set_style_text_color(volume_icon_label_, lv_color_hex(0x3498db), 0);
        }
        
        // Update value label
        char vol_str[8];
        snprintf(vol_str, sizeof(vol_str), "%d%%", volume);
        lv_label_set_text(volume_value_label_, vol_str);
        
        // Update progress bar with animation
        lv_bar_set_value(volume_bar_, volume, LV_ANIM_ON);
        
        // Update bar color based on volume
        if (volume == 0) {
            lv_obj_set_style_bg_color(volume_bar_, lv_color_hex(0xe74c3c), LV_PART_INDICATOR);
            lv_obj_set_style_bg_grad_color(volume_bar_, lv_color_hex(0xc0392b), LV_PART_INDICATOR);
        } else if (volume >= 80) {
            lv_obj_set_style_bg_color(volume_bar_, lv_color_hex(0x2ecc71), LV_PART_INDICATOR);
            lv_obj_set_style_bg_grad_color(volume_bar_, lv_color_hex(0x27ae60), LV_PART_INDICATOR);
        } else {
            lv_obj_set_style_bg_color(volume_bar_, lv_color_hex(0x3498db), LV_PART_INDICATOR);
            lv_obj_set_style_bg_grad_color(volume_bar_, lv_color_hex(0x2ecc71), LV_PART_INDICATOR);
        }
        
        // Show popup
        lv_obj_remove_flag(volume_popup_, LV_OBJ_FLAG_HIDDEN);
        
        lvgl_port_unlock();
        
        // Reset and start auto-hide timer (2 seconds)
        esp_timer_stop(volume_popup_timer_);
        esp_timer_start_once(volume_popup_timer_, 2000000);  // 2 seconds
    }

    void ShowMusicDisplay(bool show) {
        if (!music_panel_) return;
        if (show == music_display_visible_) return;
        
        lvgl_port_lock(0);
        if (show) {
            lv_obj_remove_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        }
        lvgl_port_unlock();
        music_display_visible_ = show;
    }

    void UpdateMusicDisplay() {
        if (!music_panel_) return;
        
        bool any_playing = false;
        
        // Keep display visible during music_mode_ even in brief STOPPED transitions
        if (music_mode_) {
            any_playing = true;
        }

        // Prevent power save sleep while media is actively playing
        if (music_mode_ || radio_mode_) {
            power_save_timer_->WakeUp();
        }
        
        // Check SD player
        if (mp3_player_ && mp3_player_->GetState() != Mp3PlayerState::STOPPED) {
            any_playing = true;
            lvgl_port_lock(0);
            
            // Title
            std::string track = mp3_player_->GetCurrentTrack();
            size_t pos = track.find_last_of("/");
            std::string name = (pos != std::string::npos) ? track.substr(pos + 1) : track;
            // Remove .mp3 extension
            size_t ext = name.find_last_of(".");
            if (ext != std::string::npos) name = name.substr(0, ext);
            const lv_font_t* sd_title_font = GetTextFont();
            lv_obj_set_style_text_font(music_title_label_, sd_title_font, 0);
            lv_label_set_text(music_title_label_, StripUnsupportedGlyphs(name, sd_title_font).c_str());
            
            // ===== SD mode: reference-style layout =====
            // Hide shared widgets not used in SD layout
            lv_obj_add_flag(music_icon_bg_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(music_state_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(music_artist_label_, LV_OBJ_FLAG_HIDDEN);
            if (music_next_lyric_label_) lv_obj_add_flag(music_next_lyric_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(music_time_label_, LV_OBJ_FLAG_HIDDEN);
            for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
                if (spectrum_bars_[i]) lv_obj_add_flag(spectrum_bars_[i], LV_OBJ_FLAG_HIDDEN);
            }
            
            // Show SD-specific widgets
            for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                if (sd_arc_rings_[i]) lv_obj_clear_flag(sd_arc_rings_[i], LV_OBJ_FLAG_HIDDEN);
            }
            if (sd_album_inner_) lv_obj_clear_flag(sd_album_inner_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_left_) lv_obj_clear_flag(sd_time_left_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_right_) lv_obj_clear_flag(sd_time_right_, LV_OBJ_FLAG_HIDDEN);
            if (sd_ctrl_row_) lv_obj_clear_flag(sd_ctrl_row_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(music_progress_bar_, LV_OBJ_FLAG_HIDDEN);
            
            // Song title - centered below album circle
            lv_obj_align(music_title_label_, LV_ALIGN_TOP_MID, 0, 136);
            lv_obj_set_width(music_title_label_, 210);
            
            // Artist/folder below title
            size_t folder_end = track.find_last_of("/");
            std::string folder = "";
            if (folder_end != std::string::npos && folder_end > 0) {
                size_t folder_start = track.find_last_of("/", folder_end - 1);
                if (folder_start != std::string::npos) {
                    folder = track.substr(folder_start + 1, folder_end - folder_start - 1);
                }
            }
            // Hide folder label if it's just the SD card mount name or empty
            if (folder == "sdcard" || folder.empty()) {
                lv_obj_add_flag(music_artist_label_, LV_OBJ_FLAG_HIDDEN);
            } else {
                const lv_font_t* sd_artist_font = GetTextFont();
                lv_obj_set_style_text_font(music_artist_label_, sd_artist_font, 0);
                lv_label_set_text(music_artist_label_, StripUnsupportedGlyphs(folder, sd_artist_font).c_str());
                lv_obj_clear_flag(music_artist_label_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_align(music_artist_label_, LV_ALIGN_TOP_MID, 0, 156);
                lv_obj_set_width(music_artist_label_, 210);
            }
            
            // ===== Multi-color arc rings - bounce to music =====
            if (mp3_player_->GetState() == Mp3PlayerState::PLAYING) {
                // Spin the music icon at center
                sd_icon_rotation_ = (sd_icon_rotation_ + 15) % 3600;  // ~0.5°/frame
                if (sd_album_icon_) {
                    lv_obj_set_style_transform_pivot_x(sd_album_icon_, lv_pct(50), 0);
                    lv_obj_set_style_transform_pivot_y(sd_album_icon_, lv_pct(50), 0);
                    lv_obj_set_style_transform_rotation(sd_album_icon_, sd_icon_rotation_, 0);
                }
                
                // Rotate all arc rings smoothly in the same direction
                sd_arc_base_rotation_ = (sd_arc_base_rotation_ + 3) % 360;
                for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                    if (sd_arc_rings_[i]) {
                        lv_arc_set_rotation(sd_arc_rings_[i], sd_arc_base_rotation_);
                    }
                }
                
                // Generate new random targets faster (every ~10 frames ≈ beat tempo)
                sd_ring_angle_ = (sd_ring_angle_ + 1) % 10;
                if (sd_ring_angle_ == 0) {
                    for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                        spectrum_seed_ = spectrum_seed_ * 1103515245 + 12345;
                        sd_arc_targets_[i] = 50 + (int)((spectrum_seed_ >> 8) % 300);
                    }
                }
                // Faster interpolation toward targets (divide by 3 instead of 4)
                for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                    int diff = sd_arc_targets_[i] - sd_arc_current_[i];
                    sd_arc_current_[i] += diff / 3 + (diff > 0 ? 2 : (diff < 0 ? -2 : 0));
                    if (sd_arc_rings_[i]) {
                        lv_arc_set_angles(sd_arc_rings_[i], 0, sd_arc_current_[i]);
                    }
                }
            } else {
                // Paused: keep icon at last rotation
                if (sd_album_icon_) {
                    lv_obj_set_style_transform_pivot_x(sd_album_icon_, lv_pct(50), 0);
                    lv_obj_set_style_transform_pivot_y(sd_album_icon_, lv_pct(50), 0);
                    lv_obj_set_style_transform_rotation(sd_album_icon_, sd_icon_rotation_, 0);
                }
                for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                    if (sd_arc_current_[i] > 40 + i * 20) {
                        sd_arc_current_[i] -= 4;
                    }
                    if (sd_arc_rings_[i]) {
                        lv_arc_set_angles(sd_arc_rings_[i], 0, sd_arc_current_[i]);
                    }
                }
            }
            
            // ===== Progress bar - positioned below artist =====
            lv_obj_set_size(music_progress_bar_, 190, 3);
            lv_obj_align(music_progress_bar_, LV_ALIGN_TOP_MID, 0, 174);
            // Cycling progress (no total duration for MP3)
            int64_t sd_elapsed_ms = mp3_player_->GetPlayTimeMs();
            int sd_progress = (int)((sd_elapsed_ms / 1000) % 240) * 100 / 240;
            lv_bar_set_value(music_progress_bar_, sd_progress, LV_ANIM_ON);
            
            // Time labels beside progress bar
            if (sd_time_left_) {
                lv_label_set_text(sd_time_left_, FormatTimeMs(sd_elapsed_ms).c_str());
            }
            if (sd_time_right_) {
                char track_info[32];
                snprintf(track_info, sizeof(track_info), "%d/%d",
                         mp3_player_->GetCurrentIndex() + 1, mp3_player_->GetPlaylistSize());
                lv_label_set_text(sd_time_right_, track_info);
            }
            
            // Track label hidden in SD mode (use ctrl row instead)
            lv_label_set_text(music_track_label_, "");
            
            // Control icons: update play/pause state
            if (sd_ctrl_play_) {
                if (mp3_player_->GetState() == Mp3PlayerState::PLAYING) {
                    lv_label_set_text(sd_ctrl_play_, LV_SYMBOL_PAUSE);
                } else {
                    lv_label_set_text(sd_ctrl_play_, LV_SYMBOL_PLAY);
                }
            }
            
            // Repeat mode icon
            if (sd_repeat_label_) {
                auto rmode = mp3_player_->GetRepeatMode();
                if (rmode == Mp3RepeatMode::REPEAT_ONE) {
                    lv_label_set_text(sd_repeat_label_, LV_SYMBOL_LOOP " 1");
                    lv_obj_clear_flag(sd_repeat_label_, LV_OBJ_FLAG_HIDDEN);
                } else if (rmode == Mp3RepeatMode::REPEAT_ALL) {
                    lv_label_set_text(sd_repeat_label_, LV_SYMBOL_LOOP);
                    lv_obj_clear_flag(sd_repeat_label_, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(sd_repeat_label_, LV_OBJ_FLAG_HIDDEN);
                }
            }
            
            lvgl_port_unlock();
        }
        
        // Check stream player
        int stream_state = StreamPlayer_GetState();
        if (stream_state >= 1 && stream_state <= 3) {  // SEARCHING, BUFFERING, PLAYING
            any_playing = true;
            lvgl_port_lock(0);
            
            // Hide SD-specific widgets in stream mode
            for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                if (sd_arc_rings_[i]) lv_obj_add_flag(sd_arc_rings_[i], LV_OBJ_FLAG_HIDDEN);
            }
            if (sd_album_inner_) lv_obj_add_flag(sd_album_inner_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_left_) lv_obj_add_flag(sd_time_left_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_right_) lv_obj_add_flag(sd_time_right_, LV_OBJ_FLAG_HIDDEN);
            if (sd_ctrl_row_) lv_obj_add_flag(sd_ctrl_row_, LV_OBJ_FLAG_HIDDEN);
            // Restore shared widgets for stream mode
            lv_obj_clear_flag(music_icon_bg_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(music_state_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(music_artist_label_, LV_OBJ_FLAG_HIDDEN);
            if (music_next_lyric_label_) lv_obj_clear_flag(music_next_lyric_label_, LV_OBJ_FLAG_HIDDEN);
            if (music_time_label_) {
                lv_obj_clear_flag(music_time_label_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_align(music_time_label_, LV_ALIGN_TOP_MID, 0, 98);
            }
            // Restore shared widget positions
            lv_obj_align(music_title_label_, LV_ALIGN_TOP_MID, 0, 42);
            lv_obj_set_width(music_title_label_, 220);
            lv_obj_align(music_artist_label_, LV_ALIGN_TOP_MID, 0, 66);
            lv_obj_set_width(music_artist_label_, 220);
            lv_obj_set_size(music_progress_bar_, 200, 4);
            lv_obj_align(music_progress_bar_, LV_ALIGN_TOP_MID, 0, 90);
            // Show spectrum bars
            for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
                if (spectrum_bars_[i]) lv_obj_clear_flag(spectrum_bars_[i], LV_OBJ_FLAG_HIDDEN);
            }
            
            const char* title = StreamPlayer_GetTitle();
            
            if (title && strlen(title) > 0) {
                const lv_font_t* title_font = GetTextFont();
                lv_obj_set_style_text_font(music_title_label_, title_font, 0);
                lv_label_set_text(music_title_label_, StripUnsupportedGlyphs(title, title_font).c_str());
            } else {
                lv_label_set_text(music_title_label_, "Searching...");
            }
            
            const char* artist = StreamPlayer_GetArtist();
            if (artist && strlen(artist) > 0) {
                const lv_font_t* viet_font = GetTextFont();
                lv_obj_set_style_text_font(music_artist_label_, viet_font, 0);
                lv_label_set_text(music_artist_label_, StripUnsupportedGlyphs(artist, viet_font).c_str());
            } else {
                lv_label_set_text(music_artist_label_, "Online Stream");
            }
            
            // Show progress bar and reset spectrum width in streaming mode
            lv_obj_clear_flag(music_progress_bar_, LV_OBJ_FLAG_HIDDEN);
            for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
                if (spectrum_bars_[i]) {
                    lv_obj_set_width(spectrum_bars_[i], 10);
                }
            }
            
            // State
            if (stream_state == 1) {
                lv_label_set_text(music_state_label_, LV_SYMBOL_REFRESH " Searching...");
                lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0x3498db), 0);
            } else if (stream_state == 2) {
                lv_label_set_text(music_state_label_, LV_SYMBOL_DOWNLOAD " Buffering...");
                lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0xf39c12), 0);
            } else if (stream_state == 3) {
                lv_label_set_text(music_state_label_, LV_SYMBOL_PLAY " Streaming");
                lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0x2ecc71), 0);
            }
            
            // Lyric display: main = CURRENT (accurate timing, bright white)
            // Secondary = NEXT (preview, dimmer)
            const lv_font_t* lyrics_font = GetTextFont();
            const char* current_lyric = StreamPlayer_GetCurrentLyricText();
            if (current_lyric && strlen(current_lyric) > 0) {
                lv_obj_set_style_text_font(music_track_label_, lyrics_font, 0);
                lv_label_set_text(music_track_label_, StripUnsupportedGlyphs(current_lyric, lyrics_font).c_str());
                // Center align for lyrics
                lv_obj_align(music_track_label_, LV_ALIGN_TOP_MID, 0, 116);
                lv_obj_set_style_text_align(music_track_label_, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_set_style_text_color(music_track_label_, lv_color_hex(0xffffff), 0);
                lv_obj_set_style_text_opa(music_track_label_, LV_OPA_COVER, 0);
            } else {
                int lyric_count = StreamPlayer_GetLyricCount();
                if (lyric_count > 0) {
                    lv_label_set_text(music_track_label_, LV_SYMBOL_AUDIO " ...");
                } else {
                    lv_label_set_text(music_track_label_, "");
                }
                lv_obj_set_style_text_color(music_track_label_, lv_color_hex(0x6677aa), 0);
            }
            
            // Secondary line: NEXT lyric (preview, dimmer)
            if (music_next_lyric_label_) {
                const char* next_lyric = StreamPlayer_GetNextLyricText();
                if (next_lyric && strlen(next_lyric) > 0) {
                    lv_obj_set_style_text_font(music_next_lyric_label_, lyrics_font, 0);
                    lv_label_set_text(music_next_lyric_label_, StripUnsupportedGlyphs(next_lyric, lyrics_font).c_str());
                } else {
                    lv_label_set_text(music_next_lyric_label_, "");
                }
            }
            
            // Progress based on play time with estimated duration
            int64_t play_ms = StreamPlayer_GetPlayTimeMs();
            int64_t duration_ms = StreamPlayer_GetEstimatedDurationMs();
            int progress = (duration_ms > 0) ? (int)(play_ms * 100 / duration_ms) : 0;
            if (progress > 100) progress = 100;
            lv_bar_set_value(music_progress_bar_, progress, LV_ANIM_ON);
            
            // Time label: "1:23 / 3:45"
            if (music_time_label_) {
                std::string time_str = FormatTimeMs(play_ms) + " / " + FormatTimeMs(duration_ms);
                lv_label_set_text(music_time_label_, time_str.c_str());
            }
            
            // Animate spectrum bars
            UpdateSpectrumBars(stream_state == 3);  // PLAYING state
            
            lvgl_port_unlock();
        }
        
        // Check radio player
        int radio_state = RadioPlayer_GetState();
        if (radio_state >= 1 && radio_state <= 3) {  // CONNECTING, BUFFERING, PLAYING
            any_playing = true;
            lvgl_port_lock(0);
            
            // Hide SD-specific widgets in radio mode
            for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                if (sd_arc_rings_[i]) lv_obj_add_flag(sd_arc_rings_[i], LV_OBJ_FLAG_HIDDEN);
            }
            if (sd_album_inner_) lv_obj_add_flag(sd_album_inner_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_left_) lv_obj_add_flag(sd_time_left_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_right_) lv_obj_add_flag(sd_time_right_, LV_OBJ_FLAG_HIDDEN);
            if (sd_ctrl_row_) lv_obj_add_flag(sd_ctrl_row_, LV_OBJ_FLAG_HIDDEN);
            // Restore shared widgets for radio mode
            lv_obj_clear_flag(music_icon_bg_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(music_state_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(music_artist_label_, LV_OBJ_FLAG_HIDDEN);
            if (music_next_lyric_label_) lv_obj_clear_flag(music_next_lyric_label_, LV_OBJ_FLAG_HIDDEN);
            if (music_time_label_) {
                lv_obj_clear_flag(music_time_label_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_align(music_time_label_, LV_ALIGN_TOP_MID, 0, 118);
            }
            // Radio layout: wider spacing for font_vietnamese_16
            lv_obj_align(music_title_label_, LV_ALIGN_TOP_MID, 0, 44);
            lv_obj_set_width(music_title_label_, 220);
            lv_obj_align(music_artist_label_, LV_ALIGN_TOP_MID, 0, 72);
            lv_obj_set_width(music_artist_label_, 220);
            lv_obj_set_size(music_progress_bar_, 200, 4);
            lv_obj_align(music_progress_bar_, LV_ALIGN_TOP_MID, 0, 100);
            // Show spectrum bars
            for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
                if (spectrum_bars_[i]) lv_obj_clear_flag(spectrum_bars_[i], LV_OBJ_FLAG_HIDDEN);
            }
            
            int station_idx = RadioPlayer_GetCurrentStation();
            const char* station_name = RadioPlayer_GetStationName(station_idx);
            
            const lv_font_t* radio_font = &font_vietnamese_16;
            lv_obj_set_style_text_font(music_title_label_, radio_font, 0);
            if (station_name && strlen(station_name) > 0) {
                // Add decorative markers to make the scrolling name lively
                std::string display_name = std::string("~ ") + station_name + " ~";
                lv_label_set_text(music_title_label_, display_name.c_str());
            } else {
                lv_label_set_text(music_title_label_, "Radio");
            }
            
            const char* station_desc = RadioPlayer_GetStationDesc(station_idx);
            lv_obj_set_style_text_font(music_artist_label_, radio_font, 0);
            if (station_desc && strlen(station_desc) > 0) {
                lv_label_set_text(music_artist_label_, station_desc);
            } else {
                lv_label_set_text(music_artist_label_, "Internet Radio");
            }
            
            // Show progress bar and reset spectrum width in radio mode
            lv_obj_clear_flag(music_progress_bar_, LV_OBJ_FLAG_HIDDEN);
            for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
                if (spectrum_bars_[i]) {
                    lv_obj_set_width(spectrum_bars_[i], 10);
                }
            }
            
            lv_obj_set_style_text_font(music_state_label_, &font_vietnamese_16, 0);
            if (radio_state == 1) {
                lv_label_set_text(music_state_label_, LV_SYMBOL_REFRESH " \xc4\x90ang k\xe1\xba\xbft n\xe1\xbb\x91i...");
                lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0x3498db), 0);
            } else if (radio_state == 2) {
                lv_label_set_text(music_state_label_, LV_SYMBOL_DOWNLOAD " \xc4\x90ang t\xe1\xba\xa3i...");
                lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0xf39c12), 0);
            } else if (radio_state == 3) {
                lv_label_set_text(music_state_label_, LV_SYMBOL_AUDIO " \xc4\x90\xc3\xa0i ph\xc3\xa1t");
                lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0x00ff88), 0);
            }
            
            // Station number as track info
            char track_info[64];
            snprintf(track_info, sizeof(track_info), "\xc4\x90\xc3\xa0i %d / %d",
                     station_idx + 1, RadioPlayer_GetStationCount());
            lv_label_set_text(music_track_label_, track_info);
            lv_obj_set_style_text_font(music_track_label_, &font_vietnamese_16, 0);
            lv_obj_align(music_track_label_, LV_ALIGN_TOP_RIGHT, -2, 140);
            lv_obj_set_style_text_align(music_track_label_, LV_TEXT_ALIGN_RIGHT, 0);
            lv_obj_set_style_text_color(music_track_label_, lv_color_hex(0x6677aa), 0);
            // Show hint at bottom for radio
            if (music_next_lyric_label_) {
                lv_label_set_text(music_next_lyric_label_, "2x Boot = Tho\xc3\xa1t");
                lv_obj_set_style_text_font(music_next_lyric_label_, &font_vietnamese_16, 0);
                lv_obj_set_style_text_color(music_next_lyric_label_, lv_color_hex(0x445566), 0);
                lv_obj_align(music_next_lyric_label_, LV_ALIGN_BOTTOM_MID, 0, -30);
            }
            
            // Time label: elapsed listening time
            if (music_time_label_) {
                int64_t radio_elapsed = (radio_start_time_ > 0) ? 
                    (esp_timer_get_time() - radio_start_time_) / 1000 : 0;
                std::string time_str = FormatTimeMs(radio_elapsed);
                lv_label_set_text(music_time_label_, time_str.c_str());
            }
            
            // Progress: smooth cycling animation for live radio
            static int radio_anim_progress = 0;
            if (radio_state == 3) {
                radio_anim_progress = (radio_anim_progress + 1) % 100;
            }
            lv_bar_set_value(music_progress_bar_, radio_anim_progress, LV_ANIM_ON);
            
            // Animate spectrum bars
            UpdateSpectrumBars(radio_state == 3);
            
            lvgl_port_unlock();
        }
        
        ShowMusicDisplay(any_playing);
        
        // ====== Auto LED music mode & Power save ======
        if (any_playing && !music_led_active_) {
            // Save current LED state before switching
            led_state_t* led = get_led_state();
            led_saved_before_music_ = *led;
            music_led_active_ = true;
            
            if (g_music_power_save.load()) {
                // Power save: turn off LED, dim display
                ninja_led_off();
                GetBacklight()->SetBrightness(1);
                g_music_power_save_applied.store(true);
                ESP_LOGI(TAG, "Music power save: LED off, display dimmed");
            } else {
                // Auto switch to MUSIC_REACTIVE mode
                ninja_led_set_mode(LED_MODE_MUSIC_REACTIVE);
                ESP_LOGI(TAG, "Auto LED: switched to MUSIC_REACTIVE");
            }
        } else if (any_playing && music_led_active_) {
            // Check if power save mode toggled while playing
            bool ps = g_music_power_save.load();
            bool ps_applied = g_music_power_save_applied.load();
            if (ps && !ps_applied) {
                // Just enabled power save -> turn off LED, dim display
                ninja_led_off();
                GetBacklight()->SetBrightness(1);
                g_music_power_save_applied.store(true);
            } else if (!ps && ps_applied) {
                // Just disabled power save -> switch to MUSIC_REACTIVE
                ninja_led_set_mode(LED_MODE_MUSIC_REACTIVE);
                GetBacklight()->RestoreBrightness();
                g_music_power_save_applied.store(false);
            }
        } else if (!any_playing && music_led_active_) {
            // Music stopped -> restore previous LED state
            led_state_t* led = get_led_state();
            *led = led_saved_before_music_;
            ninja_led_update();
            music_led_active_ = false;
            if (g_music_power_save_applied.load()) {
                GetBacklight()->RestoreBrightness();
                g_music_power_save_applied.store(false);
            }
            ESP_LOGI(TAG, "Auto LED: restored previous state");
        }
    }

    static void MusicDisplayTimerCallback(void* arg) {
        auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
        self->UpdateMusicDisplay();
    }

    void StartMusicDisplayTimer() {
        if (music_display_timer_) return;
        
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = MusicDisplayTimerCallback;
        timer_args.arg = this;
        timer_args.name = "music_disp";
        esp_timer_create(&timer_args, &music_display_timer_);
        esp_timer_start_periodic(music_display_timer_, 300000);  // 300ms interval (faster lyric sync)
    }

    void InitializePowerManager() {
        power_manager_ = new PowerManager(GPIO_NUM_38);
        power_manager_->OnChargingStatusChanged([this](bool is_charging) {
            if (is_charging) {
                power_save_timer_->SetEnabled(false);
            } else {
                power_save_timer_->SetEnabled(true);
            }
        });
    }

    void InitializePowerSaveTimer() {
        // GPIO 21 now used for LED strip - power control disabled
        // rtc_gpio_init(GPIO_NUM_21);
        // rtc_gpio_set_direction(GPIO_NUM_21, RTC_GPIO_MODE_OUTPUT_ONLY);
        // rtc_gpio_set_level(GPIO_NUM_21, 1);

        // Load saved sleep config from NVS (defaults: sleep=60s, shutdown=300s)
        int sleep_sec = 60, shutdown_sec = 300;
        {
            nvs_handle_t handle;
            if (nvs_open("sleep_cfg", NVS_READONLY, &handle) == ESP_OK) {
                int32_t val;
                if (nvs_get_i32(handle, "sleep_s", &val) == ESP_OK) sleep_sec = val;
                if (nvs_get_i32(handle, "shut_s", &val) == ESP_OK) shutdown_sec = val;
                nvs_close(handle);
                ESP_LOGI(TAG, "Loaded sleep config: sleep=%ds, shutdown=%ds", sleep_sec, shutdown_sec);
            }
        }

        power_save_timer_ = new PowerSaveTimer(-1, sleep_sec, shutdown_sec);
        g_pst_ptr = power_save_timer_;  // Expose to C interface
        power_save_timer_->OnEnterSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(1);
            // Turn off LED strip and detach all servos before sleep
            robot_prepare_sleep();
        });
        power_save_timer_->OnExitSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(false);
            GetBacklight()->RestoreBrightness();
        });
        power_save_timer_->OnShutdownRequest([this]() {
            ESP_LOGI(TAG, "Shutting down");
            // Ensure LED and servos are off before deep sleep
            robot_prepare_sleep();
            esp_lcd_panel_disp_on_off(panel_, false); //关闭显示
            esp_deep_sleep_start();
        });
        power_save_timer_->SetEnabled(true);
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_SDA;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_SCL;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeButtons() {
        // BOOT button: Press-and-hold PTT for walkie-talkie mode
        boot_button_.OnPressDown([this]() {
            power_save_timer_->WakeUp();
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            if (walkie_mode_ && !walkie_call_active_) {
                auto& svc = FriendService::GetInstance();
                if (svc.IsPaired()) {
                    svc.StartWalkieTalkie();
                    walkie_call_active_ = true;
                    SetWalkieStatus("\xc4\x90" "ang n\xc3\xb3i...", 0xff6b6b);
                } else {
                    GetDisplay()->ShowNotification("Ch\u01b0a k\u1ebft b\u1ea1n");
                }
            }
#endif
        });

        boot_button_.OnPressUp([this]() {
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            if (walkie_mode_ && walkie_call_active_) {
                auto& svc = FriendService::GetInstance();
                svc.StopWalkieTalkie();
                walkie_call_active_ = false;
                SetWalkieStatus("S\xe1\xba\xb5n s\xc3\xa0ng", 0xaaaaaa);
                GetDisplay()->SetStatus("\xf0\x9f\x93\xbb B\u1ed9 \u0111\u00e0m s\u1eb5n s\u00e0ng");
                GetDisplay()->SetEmotion("phone");
            }
#endif
        });

        boot_button_.OnClick([this]() {
            power_save_timer_->WakeUp();

            // App menu open: click = select
            if (app_menu_visible_) {
                AppMenuSelect();
                return;
            }

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            // In walkie mode: PTT handled by OnPressDown/OnPressUp, skip click
            if (walkie_mode_) {
                return;
            }
#endif
            
            // If in radio selection mode - confirm selection
            if (radio_selection_mode_) {
                RadioSelectionConfirm();
                return;
            }
            
            // If in playlist selection mode - select and play
            if (playlist_selection_mode_) {
                PlaylistSelectCurrent();
                return;
            }
            
            // If in video selection mode - select and play
            if (video_selection_mode_) {
                VideoSelectionConfirm();
                return;
            }
            
            // In radio mode - single click shows station selection
            if (radio_mode_) {
                ESP_LOGI(TAG, "Boot button: show radio station list");
                ShowRadioSelection();
                return;
            }
            
            // In video mode - single click shows video selection
            if (minitv_mode_) {
                ESP_LOGI(TAG, "Boot button: show video list");
                ShowVideoSelection();
                return;
            }
            
            // Check if streaming music - single click stops it
            int stream_state = StreamPlayer_GetState();
            if (stream_state == 2 || stream_state == 3) {  // BUFFERING=2 or PLAYING=3
                ESP_LOGI(TAG, "Boot button: stopping streaming music");
                StreamPlayer_Stop();
                GetDisplay()->ShowNotification("Da tat nhac");
                auto& app = Application::GetInstance();
                app.SetDeviceState(kDeviceStateIdle);
                return;
            }
            
            // Block AI when in music mode
            if (music_mode_) {
                if (mp3_player_) {
                    // Single click = Pause/Resume when in music mode
                    if (mp3_player_->GetState() == Mp3PlayerState::PLAYING) {
                        mp3_player_->Pause();
                        GetDisplay()->ShowNotification("Paused");
                    } else if (mp3_player_->GetState() == Mp3PlayerState::PAUSED) {
                        mp3_player_->Resume();
                        GetDisplay()->ShowNotification("Playing");
                    }
                }
                return;
            }
            
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

        boot_button_.OnLongPress([this]() {
            power_save_timer_->WakeUp();
            // Long press BOOT = hide selection panels OR show app menu
            if (app_menu_visible_) {
                HideAppMenu();
                return;
            }
            if (radio_selection_mode_) {
                HideRadioSelection();
                return;
            }
            if (video_selection_mode_) {
                HideVideoSelection();
                return;
            }
            if (playlist_selection_mode_) {
                HidePlaylistSelection();
                return;
            }
            // Show app menu
            ShowAppMenu();
        });

        boot_button_.OnDoubleClick([this]() {
            power_save_timer_->WakeUp();

            // Double-click BOOT: đóng mọi UI và thoát tất cả ứng dụng đang chạy

            // Đóng app menu nếu đang hiện
            if (app_menu_visible_) HideAppMenu();

            // Đóng các selection UI nếu đang mở
            if (video_selection_mode_) HideVideoSelection();
            if (radio_selection_mode_) HideRadioSelection();
            if (playlist_selection_mode_) HidePlaylistSelection();

            // Dừng tất cả app đang chạy
            bool any_stopped = false;

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            if (walkie_mode_) {
                ExitWalkieMode();
                any_stopped = true;
            }
#endif
            if (radio_mode_) {
                StopRadio();
                media_cycle_step_ = 0;
                any_stopped = true;
            }
            if (minitv_mode_) {
                StopVideoMode();
                media_cycle_step_ = 0;
                any_stopped = true;
            }
            if (music_mode_) {
                StopMusicMode();
                media_cycle_step_ = 0;
                any_stopped = true;
            }
            if (any_stopped || video_selection_mode_ || radio_selection_mode_) {
                ESP_LOGI(TAG, "Double-click BOOT: exited all apps");
            }
        });

        // Volume Up Button - adjust volume in radio mode
        volume_up_button_.OnPressDown([this]() {
            volume_up_pressed_ = true;
        });

        volume_up_button_.OnPressUp([this]() {
            volume_up_pressed_ = false;
        });

        volume_up_button_.OnClick([this]() {
            power_save_timer_->WakeUp();

            // App menu: Vol Up = move left
            if (app_menu_visible_) {
                AppMenuMoveLeft();
                return;
            }

            // === COMBO: Vol Down (giữ) + Vol Up (bấm) → bật/tắt Radio ===
            if (volume_down_pressed_) {
                volume_combo_triggered_ = true;  // suppress Vol Down click when released
                if (radio_mode_) {
                    ESP_LOGI(TAG, "[COMBO] Vol Down+Up → Stop Radio");
                    StopRadio();
                    media_cycle_step_ = 0;
                } else {
                    ESP_LOGI(TAG, "[COMBO] Vol Down+Up → Start Radio");
                    if (music_mode_) StopMusicMode();
                    StartRadio(0);
                    media_cycle_step_ = 3;
                }
                return;
            }
            
            // In radio selection mode - scroll up
            if (radio_selection_mode_) {
                RadioSelectionMoveUp();
                return;
            }
            
            // In video selection mode - scroll up
            if (video_selection_mode_) {
                VideoSelectionMoveUp();
                return;
            }
            
            // In playlist selection mode - scroll up
            if (playlist_selection_mode_) {
                PlaylistMoveUp();
                return;
            }
            
            // All modes (including radio): adjust volume
            {
                auto codec = GetAudioCodec();
                auto volume = codec->output_volume() + 10;
                if (volume > 100) volume = 100;
                codec->SetOutputVolume(volume);
                if (!minitv_mode_) ShowVolumePopup(volume);
            }
        });

        volume_up_button_.OnLongPress([this]() {
            power_save_timer_->WakeUp();
            // *** In radio mode - NEXT STATION ***
            if (radio_mode_) {
                RadioPlayer_Next();
                const char* name = RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                GetDisplay()->ShowNotification(std::string(">> ") + name);
                return;
            }
            // Long press = gradual volume increase
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 5;
            if (volume > 100) volume = 100;
            codec->SetOutputVolume(volume);
            if (!minitv_mode_) ShowVolumePopup(volume);
        });

        volume_up_button_.OnLongPressRepeat([this]() {
            // *** In radio mode - keep switching next station ***
            if (radio_mode_) {
                RadioPlayer_Next();
                const char* name = RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                GetDisplay()->ShowNotification(std::string(">> ") + name);
                vTaskDelay(pdMS_TO_TICKS(300));  // Slow repeat
                return;
            }
            // Continue increasing volume slowly
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 5;
            if (volume > 100) volume = 100;
            codec->SetOutputVolume(volume);
            if (!minitv_mode_) ShowVolumePopup(volume);
        });

        volume_up_button_.OnDoubleClick([this]() {
            power_save_timer_->WakeUp();
            // In music mode: double-click = Next track
            if (music_mode_ && mp3_player_) {
                mp3_player_->Next();
                return;
            }
            // Double-click Volume Up = Cycle LED color & random effect
            // Cycle through predefined colors
            static int color_index = 0;
            const uint32_t colors[] = {0xFF1493, 0x00FF88, 0x7B68EE, 0xFFD700, 0x00CED1, 0xFF6B6B};
            uint32_t color = colors[color_index];
            color_index = (color_index + 1) % 6;
            ninja_led_set_color((color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF);
            // Random effect
            led_mode_t modes[] = {LED_MODE_SOLID, LED_MODE_RAINBOW, LED_MODE_BREATHING, LED_MODE_CHASE, LED_MODE_COMET, LED_MODE_SPARKLE};
            int random_mode_idx = esp_random() % 6;
            ninja_led_set_mode(modes[random_mode_idx]);
            ESP_LOGI(TAG, "LED: color=%06X, mode=%d", color, modes[random_mode_idx]);
        });

        // Volume Down Button - adjust volume in radio mode
        volume_down_button_.OnPressDown([this]() {
            volume_down_pressed_ = true;
        });

        volume_down_button_.OnPressUp([this]() {
            volume_down_pressed_ = false;
        });

        volume_down_button_.OnClick([this]() {
            power_save_timer_->WakeUp();

            // App menu: Vol Down = move right
            if (app_menu_visible_) {
                AppMenuMoveRight();
                return;
            }

            // === COMBO: suppress Vol Down click nếu combo vừa được kích hoạt ===
            if (volume_combo_triggered_) {
                volume_combo_triggered_ = false;
                return;
            }

            // In radio selection mode - scroll down
            if (radio_selection_mode_) {
                RadioSelectionMoveDown();
                return;
            }
            
            // In video selection mode - scroll down
            if (video_selection_mode_) {
                VideoSelectionMoveDown();
                return;
            }
            
            // In playlist selection mode - scroll down
            if (playlist_selection_mode_) {
                PlaylistMoveDown();
                return;
            }
            
            // All modes (including radio): adjust volume
            {
                auto codec = GetAudioCodec();
                auto volume = codec->output_volume() - 10;
                if (volume < 0) volume = 0;
                codec->SetOutputVolume(volume);
                if (!minitv_mode_) ShowVolumePopup(volume);
            }
        });

        volume_down_button_.OnLongPress([this]() {
            power_save_timer_->WakeUp();
            // *** In radio mode - PREVIOUS STATION ***
            if (radio_mode_) {
                RadioPlayer_Previous();
                const char* name = RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                GetDisplay()->ShowNotification(std::string("<< ") + name);
                return;
            }
            // Long press = gradual volume decrease
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 5;
            if (volume < 0) volume = 0;
            codec->SetOutputVolume(volume);
            if (!minitv_mode_) ShowVolumePopup(volume);
        });

        volume_down_button_.OnLongPressRepeat([this]() {
            // *** In radio mode - keep switching previous station ***
            if (radio_mode_) {
                RadioPlayer_Previous();
                const char* name = RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                GetDisplay()->ShowNotification(std::string("<< ") + name);
                vTaskDelay(pdMS_TO_TICKS(300));  // Slow repeat
                return;
            }
            // Continue decreasing volume slowly
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 5;
            if (volume < 0) volume = 0;
            codec->SetOutputVolume(volume);
            if (!minitv_mode_) ShowVolumePopup(volume);
        });

        volume_down_button_.OnDoubleClick([this]() {
            power_save_timer_->WakeUp();

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            // COMBO: Vol+ held + double Vol- = enter walkie-talkie mode
            if (volume_up_pressed_ && !walkie_mode_) {
                volume_combo_triggered_ = true;
                EnterWalkieMode();
                return;
            }
#endif

            // In music mode: double-click = Previous track
            if (music_mode_ && mp3_player_) {
                mp3_player_->Previous();
                return;
            }
            // Double-click Volume Down = Turn on LED
            led_state_t* led = get_led_state();
            if (led->mode == LED_MODE_OFF || led->brightness == 0) {
                // Turn on with default settings
                if (led->mode == LED_MODE_OFF) ninja_led_set_mode(LED_MODE_SOLID);
                if (led->brightness == 0) ninja_led_set_brightness(50);
                // Set default color if off
                if (led->r == 0 && led->g == 0 && led->b == 0) {
                    ninja_led_set_color(255, 20, 147);  // Hot pink
                }
                ESP_LOGI(TAG, "LED turned ON");
            } else {
                // Turn off
                ninja_led_set_mode(LED_MODE_OFF);
                ESP_LOGI(TAG, "LED turned OFF");
            }
        });
    }

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
    // ===== Walkie-Talkie UI =====
    void CreateWalkiePanel() {
        if (walkie_panel_) return;

        lvgl_port_lock(0);
        auto screen = lv_screen_active();

        walkie_panel_ = lv_obj_create(screen);
        lv_obj_set_size(walkie_panel_, 240, 240);
        lv_obj_align(walkie_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(walkie_panel_, lv_color_hex(0x0a0a1a), 0);
        lv_obj_set_style_bg_grad_color(walkie_panel_, lv_color_hex(0x0a1a30), 0);
        lv_obj_set_style_bg_grad_dir(walkie_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(walkie_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(walkie_panel_, 0, 0);
        lv_obj_set_style_radius(walkie_panel_, 0, 0);
        lv_obj_set_style_pad_all(walkie_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(walkie_panel_, LV_SCROLLBAR_MODE_OFF);

        // Title icon + text (larger styling)
        lv_obj_t* title = lv_label_create(walkie_panel_);
        lv_obj_set_style_text_font(title, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0x2ecc71), 0);
        lv_obj_set_style_text_letter_space(title, 2, 0);
        lv_label_set_text(title, LV_SYMBOL_CALL " B\xe1\xbb\x99 \xc4\x91\xc3\xa0m");
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 8);

        // Status label (Sẵn sàng / Đang nói / Đang nghe)
        walkie_status_label_ = lv_label_create(walkie_panel_);
        lv_obj_set_style_text_font(walkie_status_label_, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(walkie_status_label_, lv_color_hex(0xcccccc), 0);
        lv_obj_set_style_text_letter_space(walkie_status_label_, 1, 0);
        lv_label_set_text(walkie_status_label_, "S\xe1\xba\xb5n s\xc3\xa0ng");
        lv_obj_align(walkie_status_label_, LV_ALIGN_TOP_MID, 0, 32);

        // Audio waveform bars (wider, taller, more prominent)
        const uint32_t bar_colors[] = {0x2ecc71, 0x27ae60, 0x3498db, 0x2980b9};
        int total_width = WALKIE_BAR_COUNT * 14;
        int start_x = -total_width / 2 + 7;
        for (int i = 0; i < WALKIE_BAR_COUNT; i++) {
            walkie_bars_[i] = lv_obj_create(walkie_panel_);
            lv_obj_set_size(walkie_bars_[i], 10, 6);
            lv_obj_set_style_bg_color(walkie_bars_[i], lv_color_hex(bar_colors[i % 4]), 0);
            lv_obj_set_style_bg_opa(walkie_bars_[i], LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(walkie_bars_[i], 0, 0);
            lv_obj_set_style_radius(walkie_bars_[i], 4, 0);
            lv_obj_set_style_pad_all(walkie_bars_[i], 0, 0);
            lv_obj_set_scrollbar_mode(walkie_bars_[i], LV_SCROLLBAR_MODE_OFF);
            lv_obj_set_style_shadow_color(walkie_bars_[i], lv_color_hex(bar_colors[i % 4]), 0);
            lv_obj_set_style_shadow_width(walkie_bars_[i], 6, 0);
            lv_obj_set_style_shadow_spread(walkie_bars_[i], 1, 0);
            lv_obj_set_style_shadow_opa(walkie_bars_[i], LV_OPA_50, 0);
            lv_obj_align(walkie_bars_[i], LV_ALIGN_CENTER, start_x + i * 14, 30);
            walkie_bar_heights_[i] = 6;
        }

        // Hint at bottom
        walkie_hint_label_ = lv_label_create(walkie_panel_);
        lv_obj_set_style_text_font(walkie_hint_label_, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(walkie_hint_label_, lv_color_hex(0x556688), 0);
        lv_label_set_text(walkie_hint_label_, "Gi\xe1\xbb\xaf BOOT \xc4\x91\xe1\xbb\x83 n\xc3\xb3i | 2x tho\xc3\xa1t");
        lv_obj_align(walkie_hint_label_, LV_ALIGN_BOTTOM_MID, 0, -10);

        lvgl_port_unlock();

        // Animation timer (50ms for smooth waveform)
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            self->UpdateWalkieBars();
        };
        timer_args.arg = this;
        timer_args.name = "walkie_anim";
        esp_timer_create(&timer_args, &walkie_anim_timer_);
    }

    void UpdateWalkieBars() {
        if (!walkie_panel_) return;

        // Prevent power save sleep while in walkie mode
        power_save_timer_->WakeUp();

        float energy = ninja_led_get_audio_energy();
        bool active = walkie_call_active_;

        lvgl_port_lock(0);
        for (int i = 0; i < WALKIE_BAR_COUNT; i++) {
            if (!walkie_bars_[i]) continue;

            int target_height;
            if (active && energy > 0.01f) {
                // Active speaking: bars react to audio (taller effect)
                int base = (int)(12 + energy * 130);
                int variation = (int)((NextRandom() % 40) - 20);
                float pos_factor = 1.0f - 0.35f * abs(i - WALKIE_BAR_COUNT / 2) / (float)(WALKIE_BAR_COUNT / 2);
                target_height = (int)((base + variation) * pos_factor);
                if (target_height < 6) target_height = 6;
                if (target_height > 130) target_height = 130;
            } else if (active) {
                // Active but low/no audio
                target_height = 6 + (NextRandom() % 18);
            } else {
                // Idle: gentle breathing effect
                int breath = 6 + (NextRandom() % 10);
                target_height = breath;
            }

            // Smooth interpolation
            walkie_bar_heights_[i] = (walkie_bar_heights_[i] * 2 + target_height) / 3;

            lv_obj_set_height(walkie_bars_[i], walkie_bar_heights_[i]);
            int total_width = WALKIE_BAR_COUNT * 14;
            int start_x = -total_width / 2 + 7;
            lv_obj_align(walkie_bars_[i], LV_ALIGN_CENTER, start_x + i * 14, 30);
        }
        lvgl_port_unlock();
    }

    void ShowWalkiePanel() {
        if (!walkie_panel_) CreateWalkiePanel();
        if (!walkie_panel_) return;

        lvgl_port_lock(0);
        lv_obj_remove_flag(walkie_panel_, LV_OBJ_FLAG_HIDDEN);
        if (music_panel_) lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();

        // Start animation
        if (walkie_anim_timer_) {
            esp_timer_start_periodic(walkie_anim_timer_, 80000);  // 80ms
        }
    }

    void HideWalkiePanel() {
        if (walkie_anim_timer_) esp_timer_stop(walkie_anim_timer_);

        if (walkie_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(walkie_panel_, LV_OBJ_FLAG_HIDDEN);
            lvgl_port_unlock();
        }
    }

    void SetWalkieStatus(const char* status, uint32_t color) {
        if (!walkie_status_label_) return;
        lvgl_port_lock(0);
        lv_label_set_text(walkie_status_label_, status);
        lv_obj_set_style_text_color(walkie_status_label_, lv_color_hex(color), 0);
        lvgl_port_unlock();
    }

    void EnterWalkieMode() {
        if (walkie_mode_) return;

        // Exit other modes if active
        if (music_mode_) StopMusicMode();
        if (radio_mode_) StopRadio();

        walkie_mode_ = true;
        walkie_call_active_ = false;

        auto& svc = FriendService::GetInstance();

        // Auto-enable Friend Connect if not enabled
        if (!svc.IsEnabled()) {
            svc.SetEnabled(true);
        }

        // Ensure audio codec is set for walkie-talkie
        svc.SetAudioCodecForWalkie(GetAudioCodec());

        // Auto start pairing if not paired
        if (!svc.IsPaired() && !svc.IsPairing()) {
            svc.StartPairing(120);
        }

        auto display = GetDisplay();
        display->SetStatus("\xf0\x9f\x93\xbb B\u1ed9 \u0111\u00e0m s\u1eb5n s\u00e0ng");
        display->SetEmotion("phone");
        display->ShowNotification("Ch\u1ebf \u0111\u1ed9 b\u1ed9 \u0111\u00e0m ON");
        ShowWalkiePanel();
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
        ESP_LOGI(TAG, "Entered walkie-talkie mode");
    }

    void ExitWalkieMode() {
        if (!walkie_mode_) return;

        auto& svc = FriendService::GetInstance();

        // Stop call if active
        if (walkie_call_active_) {
            svc.StopWalkieTalkie();
            walkie_call_active_ = false;
        }

        walkie_mode_ = false;

        HideWalkiePanel();

        auto display = GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->ShowNotification("Tắt bộ đàm");
        ESP_LOGI(TAG, "Exited walkie-talkie mode");
    }
#endif

    void StartMusicMode(bool from_llm = false, bool show_playlist_first = false) {
        if (music_mode_) return;
        if (!sd_card_mounted_) {
            GetDisplay()->ShowNotification("SD card not found!");
            ESP_LOGW(TAG, "Cannot enter music mode - SD card not mounted");
            return;
        }
        if (minitv_mode_) StopVideoMode();
        music_mode_ = true;
        {
            // Only stop AI chat if NOT called from LLM tool (to avoid conflict)
            if (!from_llm) {
                auto& app = Application::GetInstance();
                if (app.GetDeviceState() == kDeviceStateListening || 
                    app.GetDeviceState() == kDeviceStateSpeaking) {
                    ESP_LOGI(TAG, "Stopping AI chat before starting music...");
                    app.ToggleChatState();
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
            }
            
            if (!mp3_player_) {
                mp3_player_ = new Mp3Player(GetAudioCodec());
                g_sd_player = mp3_player_;
                
                // Register with robot control for dance music
                set_music_player_ptr(mp3_player_);
            }
            // Always set callbacks (override webserver callbacks if player was created there)
            mp3_player_->OnTrackChanged([this](const std::string& track) {
                size_t pos = track.find_last_of("/");
                std::string name = (pos != std::string::npos) ? track.substr(pos + 1) : track;
                GetDisplay()->ShowNotification(name);
                // Note: track path saved to NVS in StopMusicMode()
                // Cannot write NVS here - callback runs on PSRAM-stack player task
            });
            mp3_player_->OnPlaybackFinished([this]() {
                ESP_LOGI(TAG, "[CB-MUSIC] OnPlaybackFinished fired! music_mode_=%d, mp3_player_=%p",
                         (int)music_mode_, (void*)mp3_player_);
                if (music_mode_) {
                    auto mode = mp3_player_->GetRepeatMode();
                    int idx = mp3_player_->GetCurrentIndex();
                    int total = mp3_player_->GetPlaylistSize();
                    ESP_LOGI(TAG, "[CB-MUSIC] repeat_mode=%d, current_index=%d/%d, track=%s",
                             (int)mode, idx, total, mp3_player_->GetCurrentTrack().c_str());
                    if (mode == Mp3RepeatMode::REPEAT_ONE) {
                        ESP_LOGI(TAG, "[CB-MUSIC] REPEAT_ONE: replaying track %d", idx);
                        mp3_player_->PlayAt(idx);
                    } else if (mode == Mp3RepeatMode::REPEAT_ALL) {
                        ESP_LOGI(TAG, "[CB-MUSIC] REPEAT_ALL: calling Next()");
                        mp3_player_->Next();
                    } else {
                        // OFF mode: advance but stop at end
                        if (idx + 1 < total) {
                            ESP_LOGI(TAG, "[CB-MUSIC] OFF: advancing to next (%d/%d)", idx + 1, total);
                            mp3_player_->Next();
                        } else {
                            ESP_LOGI(TAG, "[CB-MUSIC] OFF: playlist finished, stopping");
                        }
                    }
                } else {
                    ESP_LOGW(TAG, "[CB-MUSIC] music_mode_ is FALSE — callback skipped!");
                }
            });
            mp3_player_->OnError([this](const std::string& error) {
                ESP_LOGE(TAG, "Music error: %s", error.c_str());
                if (error == "Too many failures") {
                    music_mode_ = false;
                    GetDisplay()->ShowNotification("Music Error");
                }
            });

            ESP_LOGI(TAG, "Scanning for MP3 files...");
            int count = mp3_player_->ScanDirectory(SDCARD_MOUNT_POINT);
            if (count > 0) {
                GetDisplay()->ShowNotification("Music: " + std::to_string(count) + " files");
                // Show playlist selection if requested (from app menu)
                if (show_playlist_first) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                    ShowPlaylistSelection();
                }
                // Don't auto-play if called from LLM (delayed playback handled separately)
                else if (!from_llm) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                    // Resume from last saved track path if available
                    int resume_index = -1;
                    nvs_handle_t nvs;
                    if (nvs_open("sd_music", NVS_READONLY, &nvs) == ESP_OK) {
                        size_t len = 0;
                        if (nvs_get_str(nvs, "last_path", NULL, &len) == ESP_OK && len > 0 && len < 512) {
                            char* buf = (char*)malloc(len);
                            if (buf && nvs_get_str(nvs, "last_path", buf, &len) == ESP_OK) {
                                std::string saved_path(buf);
                                // Find this path in the current playlist
                                for (int i = 0; i < count; i++) {
                                    if (mp3_player_->GetPlaylistEntry(i) == saved_path) {
                                        resume_index = i;
                                        break;
                                    }
                                }
                                ESP_LOGI(TAG, "Saved track path: %s → index %d", buf, resume_index);
                            }
                            free(buf);
                        }
                        nvs_close(nvs);
                    }
                    if (resume_index >= 0) {
                        ESP_LOGI(TAG, "Resuming SD music at track %d", resume_index);
                        mp3_player_->PlayAt(resume_index);
                    } else {
                        mp3_player_->PlayAt(0);
                    }
                }
            } else {
                GetDisplay()->ShowNotification("No MP3 files");
                ESP_LOGW(TAG, "No MP3 files found in %s", SDCARD_MOUNT_POINT);
                music_mode_ = false;
            }
        }
    }

    void StopMusicMode() {
        if (!music_mode_) return;
        music_mode_ = false;
        if (mp3_player_) {
            // Save current track path to NVS before stopping
            // (safe here - runs on internal RAM stack, not PSRAM player task)
            const std::string& track = mp3_player_->GetCurrentTrack();
            if (!track.empty()) {
                nvs_handle_t nvs;
                if (nvs_open("sd_music", NVS_READWRITE, &nvs) == ESP_OK) {
                    nvs_set_str(nvs, "last_path", track.c_str());
                    nvs_commit(nvs);
                    nvs_close(nvs);
                    ESP_LOGI(TAG, "Saved last track: %s", track.c_str());
                }
            }
            mp3_player_->Stop();
            // Restore webserver-style callbacks (no music_mode_ gate)
            // so repeat mode works from web UI after exiting music mode
            mp3_player_->OnTrackChanged([this](const std::string& track) {
                size_t pos = track.find_last_of("/");
                std::string name = (pos != std::string::npos) ? track.substr(pos + 1) : track;
                GetDisplay()->ShowNotification(name);
            });
            mp3_player_->OnPlaybackFinished([this]() {
                ESP_LOGI(TAG, "[CB-WEB] OnPlaybackFinished fired! mp3_player_=%p", (void*)mp3_player_);
                if (mp3_player_) {
                    auto mode = mp3_player_->GetRepeatMode();
                    int idx = mp3_player_->GetCurrentIndex();
                    int total = mp3_player_->GetPlaylistSize();
                    ESP_LOGI(TAG, "[CB-WEB] repeat_mode=%d, current_index=%d/%d", (int)mode, idx, total);
                    if (mode == Mp3RepeatMode::REPEAT_ONE) {
                        ESP_LOGI(TAG, "[CB-WEB] REPEAT_ONE: replaying track %d", idx);
                        mp3_player_->PlayAt(mp3_player_->GetCurrentIndex());
                    } else if (mode == Mp3RepeatMode::REPEAT_ALL) {
                        ESP_LOGI(TAG, "[CB-WEB] REPEAT_ALL: calling Next()");
                        mp3_player_->Next();
                    } else {
                        if (idx + 1 < total) {
                            ESP_LOGI(TAG, "[CB-WEB] OFF: advancing to next (%d/%d)", idx + 1, total);
                            mp3_player_->Next();
                        } else {
                            ESP_LOGI(TAG, "[CB-WEB] OFF: playlist finished, stopping");
                        }
                    }
                } else {
                    ESP_LOGW(TAG, "[CB-WEB] mp3_player_ is NULL!");
                }
            });
        }
        GetDisplay()->ShowNotification("Music OFF");
    }

    void ToggleMusicMode() {
        if (music_mode_) {
            StopMusicMode();
        } else {
            StartMusicMode();
        }
    }

    void InitializeSt7789Display() {
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS;
        io_config.dc_gpio_num = DISPLAY_DC;
        io_config.spi_mode = 3;
        io_config.pclk_hz = 80 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io_));

        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RES;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io_, &panel_config, &panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel_, DISPLAY_SWAP_XY));
        ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y));
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, true));

        display_ = new SpiLcdDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, 
            DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeMusicTools() {
        auto& mcp_server = McpServer::GetInstance();
        mcp_server.AddTool(
            "self.music.control",
            "Nhạc SD card. action: play/stop/next/previous/pause/resume.",
            PropertyList({
                Property("action", kPropertyTypeString),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                std::string action = properties["action"].value<std::string>();
                ESP_LOGI(TAG, "Music tool action: %s", action.c_str());
                
                if (action == "play") {
                    if (music_mode_) {
                        return std::string("Đang phát nhạc rồi");
                    }
                    // Called from LLM - delay music start until after LLM finishes speaking
                    StartMusicMode(true);  // from_llm = true
                    if (music_mode_) {
                        int count = mp3_player_ ? mp3_player_->GetPlaylistSize() : 0;
                        // Delay actual playback to avoid conflict with LLM speaking
                        xTaskCreateWithCaps([](void* arg) {
                            auto* player = static_cast<Mp3Player*>(arg);
                            // Wait for LLM to finish speaking
                            vTaskDelay(pdMS_TO_TICKS(3000));
                            if (player) {
                                player->Next();
                            }
                            vTaskDeleteWithCaps(NULL);
                        }, "music_delay", 2048, mp3_player_, 2, nullptr, MALLOC_CAP_SPIRAM);
                        return std::string("Đã bật nhạc, tìm thấy " + std::to_string(count) + " bài hát. Nhạc sẽ bắt đầu sau vài giây.");
                    } else {
                        return std::string("Không thể phát nhạc. Kiểm tra thẻ nhớ SD");
                    }
                } else if (action == "stop") {
                    StopMusicMode();
                    return std::string("Đã tắt nhạc");
                } else if (action == "next") {
                    if (!music_mode_ || !mp3_player_) {
                        return std::string("Chưa bật nhạc");
                    }
                    mp3_player_->Next();
                    return std::string("Đã chuyển bài tiếp theo");
                } else if (action == "previous") {
                    if (!music_mode_ || !mp3_player_) {
                        return std::string("Chưa bật nhạc");
                    }
                    mp3_player_->Previous();
                    return std::string("Đã chuyển bài trước");
                } else if (action == "pause") {
                    if (!music_mode_ || !mp3_player_) {
                        return std::string("Chưa bật nhạc");
                    }
                    mp3_player_->Pause();
                    return std::string("Đã tạm dừng nhạc");
                } else if (action == "resume") {
                    if (!music_mode_ || !mp3_player_) {
                        return std::string("Chưa bật nhạc");
                    }
                    mp3_player_->Resume();
                    return std::string("Đã tiếp tục phát nhạc");
                } else {
                    return std::string("Hành động không hợp lệ: " + action);
                }
            }
        );
        
        // MCP tool for YouTube/online music streaming
        mcp_server.AddTool(
            "self.music.stream",
            "Phát nhạc online. song: tên bài, artist: ca sĩ.",
            PropertyList({
                Property("song", kPropertyTypeString),
                Property("artist", kPropertyTypeString),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                std::string song, artist;
                try { song = properties["song"].value<std::string>(); } catch(...) {}
                try { artist = properties["artist"].value<std::string>(); } catch(...) {}
                
                if (song.empty()) {
                    return std::string("Vui lòng nhập tên bài hát");
                }
                
                ESP_LOGI(TAG, "MCP stream music: song='%s' artist='%s'", song.c_str(), artist.c_str());
                
                // Stop any current streaming first
                int prev_state = StreamPlayer_GetState();
                ESP_LOGI(TAG, "MCP stream: prev state=%d, stopping...", prev_state);
                StreamPlayer_Stop();
                
                // Check free heap before creating task
                ESP_LOGI(TAG, "MCP stream: free heap=%lu, free PSRAM=%lu",
                         (unsigned long)esp_get_free_heap_size(),
                         (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
                
                // Start streaming in background using PSRAM stack (internal SRAM too low for xTaskCreate)
                // Free previous task resources if any
                static StackType_t* s_stream_start_stack = nullptr;
                static StaticTask_t* s_stream_start_tcb = nullptr;
                if (s_stream_start_stack) { heap_caps_free(s_stream_start_stack); s_stream_start_stack = nullptr; }
                if (s_stream_start_tcb) { heap_caps_free(s_stream_start_tcb); s_stream_start_tcb = nullptr; }
                
                const size_t STREAM_START_STACK = 8192;
                s_stream_start_stack = (StackType_t*)heap_caps_malloc(STREAM_START_STACK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                s_stream_start_tcb = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                
                if (!s_stream_start_stack || !s_stream_start_tcb) {
                    ESP_LOGE(TAG, "MCP stream: FAILED to alloc PSRAM stack/TCB");
                    if (s_stream_start_stack) { heap_caps_free(s_stream_start_stack); s_stream_start_stack = nullptr; }
                    if (s_stream_start_tcb) { heap_caps_free(s_stream_start_tcb); s_stream_start_tcb = nullptr; }
                    return std::string("Lỗi: không đủ bộ nhớ phát nhạc");
                }
                
                auto* params = new std::pair<std::string, std::string>(song, artist);
                TaskHandle_t task = xTaskCreateStaticPinnedToCore([](void* arg) {
                    auto* p = static_cast<std::pair<std::string, std::string>*>(arg);
                    std::string s = p->first;
                    std::string a = p->second;
                    delete p;
                    
                    // Minimal delay - let LLM finish current sentence
                    vTaskDelay(pdMS_TO_TICKS(500));
                    
                    ESP_LOGI("StreamStart", "Background task: calling SearchAndPlay('%s','%s')", s.c_str(), a.c_str());
                    int ret = StreamPlayer_SearchAndPlay(s.c_str(), a.c_str());
                    ESP_LOGI("StreamStart", "Background task: SearchAndPlay returned %d, state=%d", ret, StreamPlayer_GetState());
                    vTaskDelete(NULL);
                }, "stream_start", STREAM_START_STACK, params, 3, s_stream_start_stack, s_stream_start_tcb, 1);
                
                if (!task) {
                    ESP_LOGE(TAG, "MCP stream: FAILED to create stream_start task!");
                    delete params;
                    heap_caps_free(s_stream_start_stack); s_stream_start_stack = nullptr;
                    heap_caps_free(s_stream_start_tcb); s_stream_start_tcb = nullptr;
                    return std::string("Lỗi: không tạo được task phát nhạc");
                }
                ESP_LOGI(TAG, "MCP stream: task created OK (PSRAM stack, core 1)");
                
                return std::string("OK, đang phát: " + song);
            }
        );
        
        // MCP tool for stopping streaming
        mcp_server.AddTool(
            "self.music.stream.stop",
            "Dừng nhạc online.",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                (void)properties;
                int state = StreamPlayer_GetState();
                if (state == 0) {  // STOPPED
                    return std::string("Không có nhạc đang phát");
                }
                StreamPlayer_Stop();
                return std::string("Đã dừng phát nhạc");
            }
        );
        
        // MCP tool for radio control
        mcp_server.AddTool(
            "self.radio.control",
            "Radio internet. action: play/stop/next/previous/list. station: số đài 0-11.",
            PropertyList({
                Property("action", kPropertyTypeString),
                Property("station", kPropertyTypeInteger),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                std::string action;
                try { action = properties["action"].value<std::string>(); } catch(...) {}
                
                if (action == "play") {
                    int station = 0;
                    try { station = properties["station"].value<int>(); } catch(...) {}
                    if (station < 0 || station >= RadioPlayer_GetStationCount()) station = 0;
                    StartRadio(station);
                    const char* name = RadioPlayer_GetStationName(station);
                    return std::string("Đang phát radio: ") + name;
                } else if (action == "stop") {
                    StopRadio();
                    return std::string("Đã tắt radio");
                } else if (action == "next") {
                    if (!radio_mode_) {
                        StartRadio(0);
                        return std::string("Đã bật radio: ") + RadioPlayer_GetStationName(0);
                    }
                    RadioPlayer_Next();
                    return std::string("Đài tiếp: ") + RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                } else if (action == "previous") {
                    if (!radio_mode_) return std::string("Radio chưa bật");
                    RadioPlayer_Previous();
                    return std::string("Đài trước: ") + RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                } else if (action == "list") {
                    std::string list = "Danh sách đài:\n";
                    for (int i = 0; i < RadioPlayer_GetStationCount(); i++) {
                        list += std::to_string(i) + ": " + RadioPlayer_GetStationName(i) + "\n";
                    }
                    return list;
                } else {
                    return std::string("Hành động không hợp lệ: " + action);
                }
            }
        );
    }

    void InitializeSdCard() {
#ifdef SDCARD_SPI_CS
        ESP_LOGI(TAG, "Initializing SD card...");
        
        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = SDCARD_SPI_HOST;
        
        spi_bus_config_t bus_cfg = {
            .mosi_io_num = SDCARD_SPI_MOSI,
            .miso_io_num = SDCARD_SPI_MISO,
            .sclk_io_num = SDCARD_SPI_SCLK,
            .quadwp_io_num = -1,
            .quadhd_io_num = -1,
            .max_transfer_sz = 4000,
        };
        esp_err_t ret = spi_bus_initialize((spi_host_device_t)SDCARD_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to initialize SPI bus for SD card: %s", esp_err_to_name(ret));
            return;
        }

        sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
        slot_config.gpio_cs = SDCARD_SPI_CS;
        slot_config.host_id = (spi_host_device_t)SDCARD_SPI_HOST;

        esp_vfs_fat_sdmmc_mount_config_t mount_config = {
            .format_if_mount_failed = false,
            .max_files = 10,
            .allocation_unit_size = 0,
            .disk_status_check_enable = true,
        };
        sdmmc_card_t* card;
        ret = esp_vfs_fat_sdspi_mount(SDCARD_MOUNT_POINT, &host, &slot_config, &mount_config, &card);
        if (ret == ESP_OK) {
            sdmmc_card_print_info(stdout, card);
            ESP_LOGI(TAG, "SD card mounted at %s", SDCARD_MOUNT_POINT);
            sd_card_mounted_ = true;
            g_sd_mounted = true;
        } else {
            ESP_LOGW(TAG, "Failed to mount SD card: %s", esp_err_to_name(ret));
            sd_card_mounted_ = false;
            g_sd_mounted = false;
        }
#else
        ESP_LOGI(TAG, "SD card disabled");
        sd_card_mounted_ = false;
#endif
    }

public:
    XINGZHI_CUBE_1_54TFT_WIFI() :
        boot_button_(BOOT_BUTTON_GPIO),
        volume_up_button_(VOLUME_UP_BUTTON_GPIO),
        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        InitializePowerManager();
        InitializePowerSaveTimer();
        InitializeSpi();
        InitializeButtons();
        InitializeSt7789Display();
        InitializeSdCard();
        InitializeMusicTools();
        InitializeRobotControl();
        RegisterWifiEventHandler();
        SetupNetworkCallback();
        GetBacklight()->RestoreBrightness();
        // Create music display overlay and start periodic update timer
        CreateMusicDisplay();
        StartMusicDisplayTimer();
    }

    void InitializeRobotControl() {
        ESP_LOGI(TAG, "Initializing robot control...");
        
        // Initialize servos
        robot_control_init();
        robot_initialized_ = true;
        
        // Start robot control task
        xTaskCreateWithCaps([](void* arg) {
            robot_control_task(arg);
        }, "robot_task", 8192, nullptr, 5, nullptr, MALLOC_CAP_SPIRAM);
        
        // Register MCP tools for LLM control
        register_robot_mcp_tools();
        
        ESP_LOGI(TAG, "Robot control initialized");
    }

    void StartRobotWebserver() {
        if (!robot_initialized_) {
            ESP_LOGW(TAG, "Robot not initialized, skipping webserver");
            return;
        }
        if (robot_webserver_) {
            ESP_LOGW(TAG, "Robot webserver already running");
            return;
        }
        robot_webserver_ = webserver_start();
        if (robot_webserver_) {
            ESP_LOGI(TAG, "Robot webserver started on port 80");
            // Initialize stream player for music streaming
            StreamPlayer_Init(GetAudioCodec());
            // Initialize radio player
            RadioPlayer_Init(GetAudioCodec());
            // Initialize SD player for web UI access
            if (sd_card_mounted_ && !mp3_player_) {
                mp3_player_ = new Mp3Player(GetAudioCodec());
                g_sd_player = mp3_player_;
                set_music_player_ptr(mp3_player_);
                mp3_player_->OnTrackChanged([this](const std::string& track) {
                    size_t pos = track.find_last_of("/");
                    std::string name = (pos != std::string::npos) ? track.substr(pos + 1) : track;
                    GetDisplay()->ShowNotification(name);
                    // Note: track index saved to NVS in StopMusicMode()
                    // Cannot write NVS here - callback runs on PSRAM-stack player task
                });
                mp3_player_->OnPlaybackFinished([this]() {
                    // Auto-play next respecting repeat mode
                    ESP_LOGI(TAG, "[CB-INIT] OnPlaybackFinished fired! mp3_player_=%p", (void*)mp3_player_);
                    if (mp3_player_) {
                        auto mode = mp3_player_->GetRepeatMode();
                        int idx = mp3_player_->GetCurrentIndex();
                        int total = mp3_player_->GetPlaylistSize();
                        ESP_LOGI(TAG, "[CB-INIT] repeat_mode=%d, current_index=%d/%d", (int)mode, idx, total);
                        if (mode == Mp3RepeatMode::REPEAT_ONE) {
                            ESP_LOGI(TAG, "[CB-INIT] REPEAT_ONE: replaying track %d", idx);
                            mp3_player_->PlayAt(mp3_player_->GetCurrentIndex());
                        } else if (mode == Mp3RepeatMode::REPEAT_ALL) {
                            ESP_LOGI(TAG, "[CB-INIT] REPEAT_ALL: calling Next()");
                            mp3_player_->Next();
                        } else {
                            // OFF mode: advance but stop at end
                            if (idx + 1 < total) {
                                ESP_LOGI(TAG, "[CB-INIT] OFF: advancing to next (%d/%d)", idx + 1, total);
                                mp3_player_->Next();
                            } else {
                                ESP_LOGI(TAG, "[CB-INIT] OFF: playlist finished, stopping");
                            }
                        }
                    } else {
                        ESP_LOGW(TAG, "[CB-INIT] mp3_player_ is NULL!");
                    }
                });
                mp3_player_->OnError([this](const std::string& error) {
                    ESP_LOGE(TAG, "SD Music error: %s", error.c_str());
                });
                // Pre-scan playlist
                mp3_player_->ScanDirectory(SDCARD_MOUNT_POINT);
                ESP_LOGI(TAG, "SD player ready: %d files", mp3_player_->GetPlaylistSize());
            }
        }

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
        // ESP-NOW already inited in InitializeFriendConnect() on WiFi start.
        // Just register HTTP routes if webserver is up.
        if (robot_webserver_) {
            RegisterFriendConnectRoutes(robot_webserver_);
            ESP_LOGI(TAG, "Friend Connect routes registered — access at http://<IP>/friend");
        }
#endif
    }

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
    // Called as soon as the WiFi driver starts (STA or AP mode).
    // Initializes ESP-NOW so walkie-talkie works even without internet.
    void InitializeFriendConnect() {
        auto& friend_svc = FriendService::GetInstance();
        friend_svc.Initialize();

        // Always set codec, even if Initialize() returned early (disabled state).
        // When enabled later via EnterWalkieMode(), the codec will already be in place.
        friend_svc.SetAudioCodecForWalkie(GetAudioCodec());

        friend_svc.SetOnEmojiCallback([this](const std::string& emotion) {
            GetDisplay()->SetEmotion(emotion.c_str());
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        });

        friend_svc.SetOnTextCallback([this](const std::string& text) {
            GetDisplay()->ShowNotification(text);
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        });

        friend_svc.SetOnPairCallback([this](bool success, const std::string& name) {
            if (success) {
                GetDisplay()->ShowNotification("Đã kết bạn: " + name);
                Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
            }
        });
        friend_svc.SetOnUnpairCallback([this]() {
            GetDisplay()->ShowNotification("Bạn bè đã hủy kết bạn");
        });

        friend_svc.SetOnStatusCallback([this](bool online) {
            GetDisplay()->ShowNotification(online ? "Bạn bè online!" : "Bạn bè offline");
        });

        friend_svc.SetOnWalkieCallback([this](bool active) {
            if (!active && walkie_mode_ && !walkie_call_active_) {
                GetDisplay()->SetStatus("\xf0\x9f\x93\xbb B\u1ed9 \u0111\u00e0m s\u1eb5n s\u00e0ng");
                GetDisplay()->SetEmotion("phone");
            }
        });

        friend_svc.SetOnActionCallback([](uint8_t action_id, int steps, int speed, int direction, int amount) {
            struct ActionArgs { uint8_t id; int steps; int speed; int dir; };
            ActionArgs* a = new ActionArgs{action_id, steps, speed, direction};
            xTaskCreateWithCaps([](void* p) {
                ActionArgs* args = (ActionArgs*)p;
                switch (args->id) {
                    case 2:  // WALK
                        ninja_set_walk();
                        ninja_walk();
                        vTaskDelay(pdMS_TO_TICKS(args->steps * args->speed));
                        ninja_walk_stop();
                        break;
                    case 3:  // TURN/ROLL
                        ninja_set_roll();
                        ninja_roll();
                        vTaskDelay(pdMS_TO_TICKS(args->steps * args->speed));
                        ninja_roll_stop();
                        break;
                    case 15: // HANDS_UP
                        ninja_left_arm_up();
                        ninja_right_arm_up();
                        vTaskDelay(pdMS_TO_TICKS(1000));
                        ninja_left_arm_down();
                        ninja_right_arm_down();
                        break;
                    case 16: // HANDS_DOWN
                        ninja_left_arm_down();
                        ninja_right_arm_down();
                        break;
                    case 17: // HAND_WAVE
                        for (int i = 0; i < 2; i++) {
                            ninja_left_arm_up();
                            vTaskDelay(pdMS_TO_TICKS(400));
                            ninja_left_arm_down();
                            vTaskDelay(pdMS_TO_TICKS(300));
                        }
                        break;
                    case 19: { // MOVE_FWD
                        int dur = args->steps > 0 ? args->steps : 1000;
                        record_action(ACTION_MOVE_FWD, dur, 0, 0);
                        break;
                    }
                    case 20: { // MOVE_BWD
                        int dur = args->steps > 0 ? args->steps : 1000;
                        record_action(ACTION_MOVE_BWD, dur, 0, 0);
                        break;
                    }
                    case 21: { // TURN_LEFT
                        int spd = args->speed > 0 ? args->speed : 600;
                        record_action(ACTION_TURN_LEFT, spd, 0, 0);
                        break;
                    }
                    case 22: { // TURN_RIGHT
                        int spd = args->speed > 0 ? args->speed : 600;
                        record_action(ACTION_TURN_RIGHT, spd, 0, 0);
                        break;
                    }
                    case 23: { // SPIN
                        int spd = args->speed != 0 ? args->speed : 60;
                        int dur = args->steps > 0 ? args->steps : 1500;
                        record_action(ACTION_SPIN_TIMED, spd, dur, 0);
                        break;
                    }
                    default:
                        break;
                }
                go_home();
                delete args;
                vTaskDeleteWithCaps(nullptr);
            }, "friend_action", 3072, a, 3, nullptr, MALLOC_CAP_SPIRAM);
        });

        ESP_LOGI(TAG, "Friend Connect (ESP-NOW) initialized — walkie-talkie ready (offline capable)");
    }
#endif

    static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                                   int32_t event_id, void* event_data) {
        auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
        if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
            ESP_LOGI(TAG, "WiFi connected, starting robot webserver...");
            self->StartRobotWebserver();
        } else if (event_base == WIFI_EVENT &&
                   (event_id == WIFI_EVENT_STA_START || event_id == WIFI_EVENT_AP_START)) {
            // WiFi driver is up — initialize ESP-NOW for offline walkie-talkie
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            ESP_LOGI(TAG, "WiFi driver started, initializing Friend Connect (ESP-NOW)...");
            self->InitializeFriendConnect();
#endif
        }
    }

    void RegisterWifiEventHandler() {
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, this);
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, &wifi_event_handler, this);
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_START, &wifi_event_handler, this);
    }

    void SetupNetworkCallback() {
        // Get the existing callback if any
        auto parent_callback = network_event_callback_;
        
        // Set our callback that wraps the parent
        SetNetworkEventCallback([this, parent_callback](NetworkEvent event, const std::string& data) {
            // Call parent callback if it exists
            if (parent_callback) {
                parent_callback(event, data);
            }
            
            // Start webserver when network connected
            if (event == NetworkEvent::Connected) {
                ESP_LOGI(TAG, "Network callback: Connected event received, starting webserver...");
                StartRobotWebserver();
            }
        });
        
        // Also create a delayed task to ensure webserver starts even if callback missed
        // NOTE: Must use internal SRAM stack — webserver init does NVS/SPI flash reads
        xTaskCreate([](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            // Wait up to 30 seconds for WiFi to get IP, polling every 2s
            for (int i = 0; i < 15; i++) {
                vTaskDelay(pdMS_TO_TICKS(2000));
                if (self->robot_webserver_) {
                    ESP_LOGI(TAG, "Webserver already started by event callback");
                    vTaskDelete(NULL);
                    return;
                }
                // Check if WiFi station has an IP address
                esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                if (netif) {
                    esp_netif_ip_info_t ip_info;
                    if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
                        ESP_LOGI(TAG, "Delayed check: WiFi has IP, starting webserver...");
                        self->StartRobotWebserver();
                        vTaskDelete(NULL);
                        return;
                    }
                }
            }
            ESP_LOGW(TAG, "Delayed webserver check: WiFi not connected after 30s, giving up");
            vTaskDelete(NULL);
        }, "web_start", 4096, this, 1, nullptr);
    }

    virtual AudioCodec* GetAudioCodec() override {
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
        return &audio_codec;
    }

    virtual bool IsMusicPlaying() override {
        // Check SD card player
        if (mp3_player_ && mp3_player_->GetState() != Mp3PlayerState::STOPPED) return true;
        // Check streaming player  
        int stream_state = StreamPlayer_GetState();
        if (stream_state == 2 || stream_state == 3) return true;  // BUFFERING or PLAYING
        // Check radio player
        int radio_state = RadioPlayer_GetState();
        if (radio_state >= 1 && radio_state <= 3) return true;  // CONNECTING, BUFFERING, PLAYING
        return false;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
    
    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        static bool last_discharging = false;
        charging = power_manager_->IsCharging();
        discharging = power_manager_->IsDischarging();
        if (discharging != last_discharging) {
            power_save_timer_->SetEnabled(discharging);
            last_discharging = discharging;
        }
        level = power_manager_->GetBatteryLevel();
        return true;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
        }
        WifiBoard::SetPowerSaveLevel(level);
    }

    virtual void OnDeviceIdle() override {
        // Restore Friend Connect display after AI interaction resets it to Standby
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
        auto& svc = FriendService::GetInstance();
        if (!svc.IsEnabled()) return;
        auto display = GetDisplay();
        if (!display) return;
        if (svc.IsPairing()) {
            display->SetStatus("Đang tìm bạn...");
            display->SetEmotion("search");
        } else if (svc.IsPaired()) {
            if (svc.IsWalkieTalkieActive()) {
                display->SetStatus("📻đang gọi");
                display->SetEmotion("phone");
            } else if (svc.IsWalkieRxActive()) {
                std::string name = svc.GetFriendName();
                display->SetStatus(("📻" + name + " đang nói").c_str());
                display->SetEmotion("phone");
            } else if (walkie_mode_) {
                display->SetStatus("📻 Bộ đàm sẵn sàng");
                display->SetEmotion("phone");
            }
        } else if (walkie_mode_) {
            // Still in walkie mode but not yet paired (pairing in progress)
            display->SetEmotion("phone");
        }
#endif
    }

    virtual bool IsWalkieActive() override {
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
        auto& svc = FriendService::GetInstance();
        return walkie_mode_ || svc.IsWalkieTalkieActive() || svc.IsWalkieRxActive();
#else
        return false;
#endif
    }
};

// C wrapper functions for Mp3Player (used by robot_control.c)
extern "C" {
    bool Mp3Player_Play(void* player, const char* path) {
        auto* mp3_player = static_cast<Mp3Player*>(player);
        return mp3_player->Play(std::string(path));
    }
    
    int Mp3Player_GetState(void* player) {
        auto* mp3_player = static_cast<Mp3Player*>(player);
        return static_cast<int>(mp3_player->GetState());
    }
    
    void Mp3Player_Stop(void* player) {
        auto* mp3_player = static_cast<Mp3Player*>(player);
        mp3_player->Stop();
    }
}

// ====== SD Player C interface for webserver ======

extern "C" {

void SdPlayer_Init(void) {
    // Called from board constructor after SD init
    // g_sd_player set by board code
}

int SdPlayer_Play(const char* filepath) {
    if (!g_sd_player) return 0;
    
    // Abort any ongoing TTS before playing music
    auto& app = Application::GetInstance();
    auto state = app.GetDeviceState();
    if (state == kDeviceStateSpeaking) {
        app.AbortSpeaking(kAbortReasonNone);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    // Also stop streaming if active
    StreamPlayer_Stop();
    
    return g_sd_player->Play(std::string(filepath)) ? 1 : 0;
}

void SdPlayer_Stop(void) {
    if (g_sd_player) g_sd_player->Stop();
}

void SdPlayer_Pause(void) {
    if (g_sd_player) g_sd_player->Pause();
}

void SdPlayer_Resume(void) {
    if (g_sd_player) g_sd_player->Resume();
}

void SdPlayer_Next(void) {
    if (!g_sd_player) return;
    // Abort TTS
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() == kDeviceStateSpeaking) {
        app.AbortSpeaking(kAbortReasonNone);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    StreamPlayer_Stop();
    g_sd_player->Next();
}

void SdPlayer_Previous(void) {
    if (!g_sd_player) return;
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() == kDeviceStateSpeaking) {
        app.AbortSpeaking(kAbortReasonNone);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    StreamPlayer_Stop();
    g_sd_player->Previous();
}

int SdPlayer_GetState(void) {
    if (!g_sd_player) return 0;
    return static_cast<int>(g_sd_player->GetState());
}

const char* SdPlayer_GetCurrentTrack(void) {
    if (!g_sd_player) return "";
    static std::string s_track;
    s_track = g_sd_player->GetCurrentTrack();
    return s_track.c_str();
}

int SdPlayer_GetCurrentIndex(void) {
    if (!g_sd_player) return -1;
    return g_sd_player->GetCurrentIndex();
}

int SdPlayer_GetPlaylistSize(void) {
    if (!g_sd_player) return 0;
    return g_sd_player->GetPlaylistSize();
}

int SdPlayer_ListDir(const char* path, sd_file_entry_t* out_entries, int max_entries) {
    if (!g_sd_mounted || !out_entries || max_entries <= 0) return 0;
    
    DIR* dir = opendir(path);
    if (!dir) return 0;
    
    int count = 0;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr && count < max_entries) {
        if (entry->d_name[0] == '.') continue;
        
        char full_path[512];
        snprintf(full_path, sizeof(full_path), "%s/%s", path, entry->d_name);
        
        struct stat st;
        if (stat(full_path, &st) != 0) continue;
        
        strncpy(out_entries[count].name, entry->d_name, sizeof(out_entries[count].name) - 1);
        out_entries[count].name[sizeof(out_entries[count].name) - 1] = '\0';
        strncpy(out_entries[count].path, full_path, sizeof(out_entries[count].path) - 1);
        out_entries[count].path[sizeof(out_entries[count].path) - 1] = '\0';
        out_entries[count].is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
        out_entries[count].size = (long)st.st_size;
        count++;
    }
    closedir(dir);
    return count;
}

int SdPlayer_IsSdMounted(void) {
    return g_sd_mounted ? 1 : 0;
}

const char* SdPlayer_GetPlaylistEntry(int index) {
    if (!g_sd_player || index < 0 || index >= g_sd_player->GetPlaylistSize()) return NULL;
    if (!g_playlist_cache) return NULL;
    if (index >= (int)g_playlist_cache->size()) return NULL;
    return (*g_playlist_cache)[index].c_str();
}

int SdPlayer_ScanAndBuildPlaylist(const char* path) {
    if (!g_sd_player || !g_sd_mounted) return 0;
    int count = g_sd_player->ScanDirectory(std::string(path));
    return count;
}

int SdPlayer_IsAnyMusicPlaying(void) {
    // Check SD player
    if (g_sd_player && g_sd_player->GetState() != Mp3PlayerState::STOPPED) return 1;
    // Check stream player
    int stream_state = StreamPlayer_GetState();
    if (stream_state == 2 || stream_state == 3) return 1;  // BUFFERING or PLAYING
    // Check radio player
    int radio_state = RadioPlayer_GetState();
    if (radio_state >= 1 && radio_state <= 3) return 1;
    return 0;
}

void SdPlayer_SetRepeatMode(int mode) {
    if (g_sd_player) {
        g_sd_player->SetRepeatMode(static_cast<Mp3RepeatMode>(mode));
        ESP_LOGI(TAG, "SetRepeatMode: %d → actual: %d", mode, (int)g_sd_player->GetRepeatMode());
    } else {
        ESP_LOGW(TAG, "SetRepeatMode: g_sd_player is NULL!");
    }
}

int SdPlayer_GetRepeatMode(void) {
    if (g_sd_player) {
        return static_cast<int>(g_sd_player->GetRepeatMode());
    }
    return 0;
}

// ====== Chat AI Integration ======
#define MAX_CHAT_MESSAGES 20
#define MAX_MESSAGE_LENGTH 512

struct ChatMessage {
    char role[16];        // "user" or "assistant"
    char content[MAX_MESSAGE_LENGTH];
    int64_t timestamp;
};

static ChatMessage s_chat_history[MAX_CHAT_MESSAGES];
static int s_chat_count = 0;
static int s_chat_write_idx = 0;
static char s_last_ai_response[MAX_MESSAGE_LENGTH] = {0};
static char s_chat_history_json[8192] = {0};  // Large buffer for JSON array
static SemaphoreHandle_t s_chat_mutex = NULL;

static void init_chat_storage() {
    if (!s_chat_mutex) {
        s_chat_mutex = xSemaphoreCreateMutex();
    }
}

void add_chat_message(const char* role, const char* content) {
    init_chat_storage();
    if (xSemaphoreTake(s_chat_mutex, portMAX_DELAY)) {
        ChatMessage* msg = &s_chat_history[s_chat_write_idx];
        strncpy(msg->role, role, sizeof(msg->role) - 1);
        msg->role[sizeof(msg->role) - 1] = '\0';
        strncpy(msg->content, content, sizeof(msg->content) - 1);
        msg->content[sizeof(msg->content) - 1] = '\0';
        msg->timestamp = esp_timer_get_time() / 1000000;  // seconds
        
        s_chat_write_idx = (s_chat_write_idx + 1) % MAX_CHAT_MESSAGES;
        if (s_chat_count < MAX_CHAT_MESSAGES) {
            s_chat_count++;
        }
        
        xSemaphoreGive(s_chat_mutex);
        ESP_LOGI(TAG, "Chat message added: [%s] %s", role, content);
    }
}

void set_robot_emoji(const char* emotion) {
    if (!emotion || strlen(emotion) == 0) return;
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    if (display) {
        auto& app = Application::GetInstance();
        std::string emo(emotion);
        app.Schedule([display, emo]() {
            display->SetEmotion(emo.c_str());
            ESP_LOGI(TAG, "Emoji set: %s", emo.c_str());
        });
    }
}

// Forward declaration for play dead trigger (defined in webserver.c)
extern "C" void trigger_play_dead(void);

void send_text_to_ai(const char* text) {
    if (!text || strlen(text) == 0) {
        ESP_LOGW(TAG, "send_text_to_ai: empty text");
        return;
    }
    
    // ===== LOCAL KEYWORD DETECTION: Shoot → Play Dead =====
    // Check for shoot/kill target words BEFORE sending to server
    // This gives instant response without network latency
    {
        std::string lower_text(text);
        for (auto& c : lower_text) c = tolower(c);
        
        // Vietnamese & English shoot keywords
        const char* shoot_keywords[] = {
            "bắn", "ban", "pằng", "pang", "bang",
            "shoot", "shot", "fire",
            "giả chết", "gia chet", "play dead",
            "chết đi", "chet di", "ngã xuống", "nga xuong",
            "súng nè", "sung ne", "bằng bằng", "bang bang",
            "die", "kill",
            NULL
        };
        
        for (int i = 0; shoot_keywords[i] != NULL; i++) {
            if (lower_text.find(shoot_keywords[i]) != std::string::npos) {
                ESP_LOGI(TAG, "🔫 SHOOT detected! keyword='%s' in '%s' → Play Dead!", shoot_keywords[i], text);
                
                // Add to chat history
                add_chat_message("user", text);
                add_chat_message("assistant", "Aaah! 😱💥 *nghiêng phải*");
                
                // Show on display
                auto& board = Board::GetInstance();
                auto display = board.GetDisplay();
                auto& app = Application::GetInstance();
                app.PlaySound(Lang::Sounds::OGG_EXCLAMATION);
                app.Schedule([display]() {
                    display->SetChatMessage("assistant", "Aaah! 😱💥");
                });
                
                // Trigger play dead animation immediately
                trigger_play_dead();
                return;  // Don't send to server
            }
        }
    }
    // ===== END LOCAL KEYWORD DETECTION =====
    
    // Add user message to history
    add_chat_message("user", text);
    
    // Get display and show user message on robot screen
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& app = Application::GetInstance();
    
    // Play popup sound to acknowledge message received
    app.PlaySound(Lang::Sounds::OGG_POPUP);
    
    // Display user message on robot screen
    app.Schedule([display, user_msg = std::string(text)]() {
        display->SetChatMessage("user", user_msg.c_str());
        ESP_LOGI(TAG, "Displayed user message on robot: %s", user_msg.c_str());
    });
    
    // Try to send text to AI server using wake word trick
    // Server will treat text as STT result and process with LLM
    std::string text_str(text);
    if (app.SendChatText(text_str)) {
        ESP_LOGI(TAG, "Text sent to AI server via wake word trick, waiting for TTS response...");
        // Server response will be handled by OnIncomingJson callback in application.cc
        // which will update display with TTS text, play audio, and save to chat history
        return;
    }
    
    // Fall back to demo mode if server is not connected
    ESP_LOGW(TAG, "Server not connected, using demo mode response");
    
    // Generate demo response after 1.5 seconds
    app.Schedule([display, user_msg = std::string(text)]() {
        vTaskDelay(pdMS_TO_TICKS(1500));
        
        // Convert to lowercase for matching
        std::string lower_msg = user_msg;
        for (auto& c : lower_msg) {
            c = tolower(c);
        }
        
        // Generate demo response based on user input (with length limit)
        std::string ai_response;
        
        // Date/Time related
        if (lower_msg.find("ngày") != std::string::npos || lower_msg.find("date") != std::string::npos ||
            lower_msg.find("hôm nay") != std::string::npos || lower_msg.find("nay") != std::string::npos) {
            // Get current date
            time_t now;
            struct tm timeinfo;
            time(&now);
            localtime_r(&now, &timeinfo);
            char date_str[64];
            strftime(date_str, sizeof(date_str), "%d/%m/%Y", &timeinfo);
            ai_response = std::string("Hôm nay là ") + date_str;
        } else if (lower_msg.find("giờ") != std::string::npos || lower_msg.find("time") != std::string::npos ||
                   lower_msg.find("mấy giờ") != std::string::npos) {
            // Get current time
            time_t now;
            struct tm timeinfo;
            time(&now);
            localtime_r(&now, &timeinfo);
            char time_str[32];
            strftime(time_str, sizeof(time_str), "%H:%M:%S", &timeinfo);
            ai_response = std::string("Bây giờ là ") + time_str;
        }
        // Greetings
        else if (lower_msg.find("hi") != std::string::npos || lower_msg.find("hello") != std::string::npos || 
                 lower_msg.find("xin chào") != std::string::npos || lower_msg.find("chào") != std::string::npos) {
            ai_response = "Xin chào! Tôi có thể giúp gì?";
        } 
        // Name
        else if (lower_msg.find("name") != std::string::npos || lower_msg.find("tên") != std::string::npos) {
            ai_response = "Tôi là Xiaozhi Robot!";
        } 
        // Help
        else if (lower_msg.find("help") != std::string::npos || lower_msg.find("giúp") != std::string::npos) {
            ai_response = "Tôi có thể: trả lời ngày giờ, trò chuyện...";
        } 
        // Dance
        else if (lower_msg.find("dance") != std::string::npos || lower_msg.find("nhảy") != std::string::npos) {
            ai_response = "OK! Để tôi nhảy cho bạn xem!";
        }
        // Weather
        else if (lower_msg.find("thời tiết") != std::string::npos || lower_msg.find("weather") != std::string::npos) {
            ai_response = "Tính năng thời tiết cần server AI.";
        }
        // Default - Note: Demo mode, connect to AI server for full features
        else {
            // Keep response short to avoid buffer issues
            if (user_msg.length() > 30) {
                ai_response = "Demo: Kết nối server AI để trò chuyện!";
            } else {
                ai_response = "Demo: \"" + user_msg + "\" - Kết nối server để AI trả lời!";
            }
        }
        
        // Ensure response is not too long (max 100 chars for safety)
        if (ai_response.length() > 100) {
            ai_response = ai_response.substr(0, 97) + "...";
        }
        
        ESP_LOGI(TAG, "Demo AI response: %s", ai_response.c_str());
        
        // Play notification sound
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
        
        // Display AI response on robot screen
        display->SetChatMessage("assistant", ai_response.c_str());
        
        // Add to chat history
        add_chat_message("assistant", ai_response.c_str());
        
        // Update last response for web UI
        strncpy(s_last_ai_response, ai_response.c_str(), sizeof(s_last_ai_response) - 1);
        s_last_ai_response[sizeof(s_last_ai_response) - 1] = '\0';
        
        ESP_LOGI(TAG, "Demo AI response displayed successfully");
    });
}

const char* get_chat_history_json(void) {
    init_chat_storage();
    if (xSemaphoreTake(s_chat_mutex, pdMS_TO_TICKS(100))) {
        s_chat_history_json[0] = '\0';
        strcat(s_chat_history_json, "[");
        
        int start_idx = (s_chat_count < MAX_CHAT_MESSAGES) ? 0 : s_chat_write_idx;
        for (int i = 0; i < s_chat_count; i++) {
            int idx = (start_idx + i) % MAX_CHAT_MESSAGES;
            ChatMessage* msg = &s_chat_history[idx];
            
            if (i > 0) strcat(s_chat_history_json, ",");
            
            char entry[1536];
            // Escape quotes in content
            char escaped_content[MAX_MESSAGE_LENGTH * 2];
            const char* src = msg->content;
            char* dst = escaped_content;
            while (*src && (dst - escaped_content) < (int)sizeof(escaped_content) - 2) {
                if (*src == '"' || *src == '\\') {
                    *dst++ = '\\';
                }
                *dst++ = *src++;
            }
            *dst = '\0';
            
            snprintf(entry, sizeof(entry), "{\"role\":\"%s\",\"content\":\"%s\",\"timestamp\":%lld}",
                     msg->role, escaped_content, msg->timestamp);
            strcat(s_chat_history_json, entry);
        }
        strcat(s_chat_history_json, "]");
        
        xSemaphoreGive(s_chat_mutex);
    } else {
        strcpy(s_chat_history_json, "[]");
    }
    return s_chat_history_json;
}

const char* get_last_ai_response(void) {
    return s_last_ai_response;
}

// ====== Volume control C interface for IR remote ======
int Board_GetVolume(void) {
    if (!g_board_instance) return -1;
    auto codec = g_board_instance->GetAudioCodec();
    if (!codec) return -1;
    return codec->output_volume();
}

void Board_SetVolume(int volume) {
    if (!g_board_instance) return;
    auto codec = g_board_instance->GetAudioCodec();
    if (!codec) return;
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    codec->SetOutputVolume(volume);
}

// ====== Mic Recorder C interface for webserver ======
static FILE* g_rec_file = nullptr;
static volatile bool g_rec_active = false;
static volatile uint32_t g_rec_samples = 0;
static SemaphoreHandle_t g_rec_mutex = nullptr;

static void mic_rec_init_mutex(void) {
    if (!g_rec_mutex) {
        g_rec_mutex = xSemaphoreCreateMutex();
    }
}

// Write WAV header (16-bit mono PCM)
static void wav_write_header(FILE* f, uint32_t sample_rate, uint32_t data_size) {
    uint32_t chunk_size = 36 + data_size;
    uint16_t audio_format = 1; // PCM
    uint16_t num_channels = 1;
    uint32_t byte_rate = sample_rate * num_channels * 2;
    uint16_t block_align = num_channels * 2;
    uint16_t bits_per_sample = 16;
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f);
    fwrite(&chunk_size, 4, 1, f);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);
    uint32_t fmt_size = 16;
    fwrite(&fmt_size, 4, 1, f);
    fwrite(&audio_format, 2, 1, f);
    fwrite(&num_channels, 2, 1, f);
    fwrite(&sample_rate, 4, 1, f);
    fwrite(&byte_rate, 4, 1, f);
    fwrite(&block_align, 2, 1, f);
    fwrite(&bits_per_sample, 2, 1, f);
    fwrite("data", 1, 4, f);
    fwrite(&data_size, 4, 1, f);
}

int MicRecorder_Start(const char* filepath) {
    ESP_LOGI(TAG, "MicRecorder_Start: enter, filepath=%s", filepath ? filepath : "NULL");
    mic_rec_init_mutex();

    if (g_rec_active) {
        ESP_LOGE(TAG, "MicRecorder_Start: FAIL - already recording");
        return 0;
    }
    if (!g_board_instance) {
        ESP_LOGE(TAG, "MicRecorder_Start: FAIL - g_board_instance is NULL");
        return 0;
    }
    if (!g_sd_mounted) {
        ESP_LOGE(TAG, "MicRecorder_Start: FAIL - g_sd_mounted is false");
        return 0;
    }

    // Create Recordings directory if needed
    struct stat st;
    if (stat("/sdcard/Recordings", &st) != 0) {
        int mkret = mkdir("/sdcard/Recordings", 0775);
        ESP_LOGI(TAG, "MicRecorder_Start: mkdir /sdcard/Recordings ret=%d errno=%d", mkret, errno);
    }

    if (xSemaphoreTake(g_rec_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "MicRecorder_Start: FAIL - mutex timeout");
        return 0;
    }

    ESP_LOGI(TAG, "MicRecorder_Start: opening file %s", filepath);
    g_rec_file = fopen(filepath, "wb");
    if (!g_rec_file) {
        xSemaphoreGive(g_rec_mutex);
        ESP_LOGE(TAG, "MicRecorder_Start: FAIL - cannot open %s, errno=%d", filepath, errno);
        return 0;
    }

    // Write placeholder WAV header (will update at stop)
    wav_write_header(g_rec_file, AUDIO_INPUT_SAMPLE_RATE, 0);
    g_rec_samples = 0;
    g_rec_active = true;

    auto codec = g_board_instance->GetAudioCodec();
    ESP_LOGI(TAG, "MicRecorder_Start: codec=%p", (void*)codec);
    if (codec) {
        codec->SetInputTap([](const int16_t* samples, int count) {
            if (!g_rec_active || !g_rec_file) return;
            fwrite(samples, sizeof(int16_t), count, g_rec_file);
            g_rec_samples += count;
        });
        ESP_LOGI(TAG, "MicRecorder_Start: SetInputTap OK");
    } else {
        ESP_LOGE(TAG, "MicRecorder_Start: WARNING - codec is NULL, no audio will be captured!");
    }

    xSemaphoreGive(g_rec_mutex);
    ESP_LOGI(TAG, "MicRecorder_Start: SUCCESS → %s", filepath);
    return 1;
}

int MicRecorder_Stop(void) {
    mic_rec_init_mutex();
    if (!g_rec_active) return 0;

    if (xSemaphoreTake(g_rec_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) return 0;

    g_rec_active = false;

    // Clear input tap
    if (g_board_instance) {
        auto codec = g_board_instance->GetAudioCodec();
        if (codec) {
            codec->ClearInputTap();
        }
    }

    if (g_rec_file) {
        // Update WAV header with actual data size
        uint32_t data_size = g_rec_samples * sizeof(int16_t);
        wav_write_header(g_rec_file, AUDIO_INPUT_SAMPLE_RATE, data_size);
        fflush(g_rec_file);
        fclose(g_rec_file);
        g_rec_file = nullptr;
    }

    uint32_t duration_ms = (g_rec_samples * 1000) / AUDIO_INPUT_SAMPLE_RATE;
    xSemaphoreGive(g_rec_mutex);
    ESP_LOGI(TAG, "MicRecorder: stopped, %lu samples (%.1fs)", (unsigned long)g_rec_samples, duration_ms / 1000.0f);
    return 1;
}

int MicRecorder_IsRecording(void) {
    return g_rec_active ? 1 : 0;
}

uint32_t MicRecorder_GetDurationMs(void) {
    if (g_rec_samples == 0) return 0;
    return (g_rec_samples * 1000) / AUDIO_INPUT_SAMPLE_RATE;
}

} // extern "C"

DECLARE_BOARD(XINGZHI_CUBE_1_54TFT_WIFI);

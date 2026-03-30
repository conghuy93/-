/**
 * qrcode_display.c - QR Code display for LVGL (ESP-IDF)
 *
 * Minimal QR encoder (Version 1-6, ECC-L) + LVGL canvas rendering.
 * Suitable for short URLs like "http://192.168.x.x"
 */

#include "qrcode_display.h"
#include <lvgl.h>
#include <esp_lvgl_port.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <string.h>
#include <stdlib.h>

#define TAG "QR_DISPLAY"

// ============================================================
// Minimal QR Code encoder (byte mode, ECC-L, versions 1-6)
// Based on public domain algorithms
// ============================================================

#define QR_MAX_VERSION 6
#define QR_MAX_MODULES (4 * QR_MAX_VERSION + 17)  // 41 for v6

// Version info: data codewords capacity at ECC-L (byte mode)
// v1=17, v2=32, v3=53, v4=78, v5=106, v6=134 data bytes total
// Byte mode overhead: 4 bits mode + 8/16 bits count + data + 4 bits terminator
static const uint8_t qr_data_capacity[] = {0, 19, 34, 55, 80, 108, 136}; // total data codewords
static const uint8_t qr_ec_codewords[]  = {0,  7, 10, 15, 20,  26,  36}; // EC codewords (ECC-L)
static const uint8_t qr_num_blocks[]    = {0,  1,  1,  1,  1,   1,   2}; // number of EC blocks

typedef struct {
    uint8_t modules[QR_MAX_MODULES][QR_MAX_MODULES]; // 0=white, 1=black
    uint8_t func_mask[QR_MAX_MODULES][QR_MAX_MODULES]; // 1=function pattern (don't mask)
    int size; // modules per side
    int version;
} QrCode;

// GF(256) tables for Reed-Solomon
static uint8_t gf_exp[256];
static uint8_t gf_log[256];
static bool gf_initialized = false;

static void gf_init(void) {
    if (gf_initialized) return;
    int x = 1;
    for (int i = 0; i < 255; i++) {
        gf_exp[i] = (uint8_t)x;
        gf_log[x] = (uint8_t)i;
        x <<= 1;
        if (x & 0x100) x ^= 0x11D;
    }
    gf_exp[255] = gf_exp[0];
    gf_initialized = true;
}

static uint8_t gf_mul(uint8_t a, uint8_t b) {
    if (a == 0 || b == 0) return 0;
    return gf_exp[(gf_log[a] + gf_log[b]) % 255];
}

// Compute Reed-Solomon ECC
static void rs_encode(const uint8_t* data, int data_len, uint8_t* ecc, int ecc_len) {
    gf_init();
    
    // Build generator polynomial
    uint8_t gen[64]; // max ECC len we need
    memset(gen, 0, sizeof(gen));
    gen[0] = 1;
    for (int i = 0; i < ecc_len; i++) {
        // Multiply by (x - alpha^i)
        for (int j = ecc_len; j >= 1; j--) {
            gen[j] = gen[j - 1] ^ gf_mul(gen[j], gf_exp[i]);
        }
        gen[0] = gf_mul(gen[0], gf_exp[i]);
    }
    
    memset(ecc, 0, ecc_len);
    for (int i = 0; i < data_len; i++) {
        uint8_t coef = data[i] ^ ecc[0];
        memmove(ecc, ecc + 1, ecc_len - 1);
        ecc[ecc_len - 1] = 0;
        for (int j = 0; j < ecc_len; j++) {
            ecc[j] ^= gf_mul(gen[j], coef);
        }
    }
}

static void qr_set_module(QrCode* qr, int x, int y, bool black, bool is_func) {
    if (x >= 0 && x < qr->size && y >= 0 && y < qr->size) {
        qr->modules[y][x] = black ? 1 : 0;
        if (is_func) qr->func_mask[y][x] = 1;
    }
}

static void qr_draw_finder(QrCode* qr, int cx, int cy) {
    for (int dy = -4; dy <= 4; dy++) {
        for (int dx = -4; dx <= 4; dx++) {
            int x = cx + dx, y = cy + dy;
            if (x < 0 || x >= qr->size || y < 0 || y >= qr->size) continue;
            int dist = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
            bool black = (dist != 2 && dist != 4);
            qr_set_module(qr, x, y, black, true);
        }
    }
}

static void qr_draw_alignment(QrCode* qr, int cx, int cy) {
    for (int dy = -2; dy <= 2; dy++) {
        for (int dx = -2; dx <= 2; dx++) {
            bool black = (abs(dx) == 2 || abs(dy) == 2 || (dx == 0 && dy == 0));
            qr_set_module(qr, cx + dx, cy + dy, black, true);
        }
    }
}

// Alignment pattern positions for each version
static const int alignment_pos[][1] = {
    {0},    // v0 unused
    {0},    // v1: none
    {18},   // v2
    {22},   // v3
    {26},   // v4
    {30},   // v5
    {34},   // v6
};

static void qr_draw_function_patterns(QrCode* qr) {
    int sz = qr->size;
    
    // Finder patterns
    qr_draw_finder(qr, 3, 3);
    qr_draw_finder(qr, sz - 4, 3);
    qr_draw_finder(qr, 3, sz - 4);
    
    // Timing patterns
    for (int i = 8; i < sz - 8; i++) {
        qr_set_module(qr, i, 6, (i % 2 == 0), true);
        qr_set_module(qr, 6, i, (i % 2 == 0), true);
    }
    
    // Dark module
    qr_set_module(qr, 8, sz - 8, true, true);
    
    // Alignment pattern (v2+)
    if (qr->version >= 2) {
        int pos = alignment_pos[qr->version][0];
        // Only draw if not overlapping finder patterns
        // For v2-6, there's exactly one alignment pattern
        qr_draw_alignment(qr, pos, pos);
    }
    
    // Reserve format info areas (will be written later)
    for (int i = 0; i < 8; i++) {
        qr_set_module(qr, 8, i, false, true);
        qr_set_module(qr, 8, sz - 1 - i, false, true);
        qr_set_module(qr, i, 8, false, true);
        qr_set_module(qr, sz - 1 - i, 8, false, true);
    }
    qr_set_module(qr, 8, 8, false, true);
}

// Place data bits in zigzag pattern
static void qr_place_data(QrCode* qr, const uint8_t* data, int data_bits) {
    int bit_idx = 0;
    int sz = qr->size;
    
    for (int right = sz - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5; // Skip timing column
        for (int vert = 0; vert < sz; vert++) {
            for (int j = 0; j < 2; j++) {
                int x = right - j;
                bool upward = ((right + 1) / 2 % 2 == 0);
                int y = upward ? vert : (sz - 1 - vert);
                
                if (qr->func_mask[y][x]) continue;
                
                bool black = false;
                if (bit_idx < data_bits) {
                    int byte_idx = bit_idx / 8;
                    int bit_pos = 7 - (bit_idx % 8);
                    black = (data[byte_idx] >> bit_pos) & 1;
                }
                qr->modules[y][x] = black ? 1 : 0;
                bit_idx++;
            }
        }
    }
}

// Apply mask pattern and compute penalty
static int qr_apply_mask(QrCode* qr, int mask_id, uint8_t backup[][QR_MAX_MODULES]) {
    int sz = qr->size;
    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            if (qr->func_mask[y][x]) continue;
            bool flip = false;
            switch (mask_id) {
                case 0: flip = ((x + y) % 2 == 0); break;
                case 1: flip = (y % 2 == 0); break;
                case 2: flip = (x % 3 == 0); break;
                case 3: flip = ((x + y) % 3 == 0); break;
                case 4: flip = ((x / 3 + y / 2) % 2 == 0); break;
                case 5: flip = ((x * y) % 2 + (x * y) % 3 == 0); break;
                case 6: flip = (((x * y) % 2 + (x * y) % 3) % 2 == 0); break;
                case 7: flip = (((x + y) % 2 + (x * y) % 3) % 2 == 0); break;
            }
            if (flip) qr->modules[y][x] ^= 1;
        }
    }
    
    // Simple penalty: count runs
    int penalty = 0;
    for (int y = 0; y < sz; y++) {
        int run = 1;
        for (int x = 1; x < sz; x++) {
            if (qr->modules[y][x] == qr->modules[y][x-1]) {
                run++;
                if (run == 5) penalty += 3;
                else if (run > 5) penalty += 1;
            } else {
                run = 1;
            }
        }
    }
    for (int x = 0; x < sz; x++) {
        int run = 1;
        for (int y = 1; y < sz; y++) {
            if (qr->modules[y][x] == qr->modules[y-1][x]) {
                run++;
                if (run == 5) penalty += 3;
                else if (run > 5) penalty += 1;
            } else {
                run = 1;
            }
        }
    }
    return penalty;
}

// Write format info bits (ECC level L = 01, mask pattern)
static void qr_write_format(QrCode* qr, int mask_id) {
    // Format info for ECC-L
    // ECC level L = 01, mask = mask_id => 5-bit format data
    int data = (0x01 << 3) | mask_id; // ecc_level=01 for L
    
    // BCH(15,5) error correction for format info
    int rem = data;
    for (int i = 0; i < 10; i++) {
        rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    }
    int bits = (data << 10) | rem;
    bits ^= 0x5412; // XOR mask
    
    int sz = qr->size;
    // Write around top-left finder
    for (int i = 0; i < 6; i++)
        qr->modules[8][i] = (bits >> (14 - i)) & 1;
    qr->modules[8][7] = (bits >> 8) & 1;
    qr->modules[8][8] = (bits >> 7) & 1;
    qr->modules[7][8] = (bits >> 6) & 1;
    for (int i = 0; i < 6; i++)
        qr->modules[5 - i][8] = (bits >> (5 - i)) & 1;
    
    // Write around other two finders
    for (int i = 0; i < 8; i++)
        qr->modules[sz - 1 - i][8] = (bits >> i) & 1;
    for (int i = 0; i < 7; i++)
        qr->modules[8][sz - 7 + i] = (bits >> (14 - 8 - i)) & 1;  // bits 6..0
    // Correction: re-place properly
    qr->modules[8][sz - 8] = (bits >> 7) & 1;
    for (int i = 0; i < 7; i++)
        qr->modules[8][sz - 7 + i] = (bits >> (6 - i)) & 1;
}

// Encode text as QR code (byte mode, ECC-L)
static bool qr_encode(QrCode* qr, const char* text) {
    int text_len = strlen(text);
    
    // Determine minimum version
    int version = 0;
    for (int v = 1; v <= QR_MAX_VERSION; v++) {
        int data_cap = qr_data_capacity[v] - qr_ec_codewords[v];
        // Byte mode: 4 bits mode indicator + 8 bits count (v1-9) + 8*len data bits + 4 bits terminator
        int needed_bytes = (4 + 8 + 8 * text_len + 4 + 7) / 8;
        if (needed_bytes <= data_cap) {
            version = v;
            break;
        }
    }
    if (version == 0) {
        ESP_LOGE(TAG, "Text too long for QR v1-6: %d bytes", text_len);
        return false;
    }
    
    qr->version = version;
    qr->size = 4 * version + 17;
    memset(qr->modules, 0, sizeof(qr->modules));
    memset(qr->func_mask, 0, sizeof(qr->func_mask));
    
    // Build data bitstream
    int total_codewords = qr_data_capacity[version];
    int ec_codewords = qr_ec_codewords[version];
    int data_codewords = total_codewords - ec_codewords;
    
    // Heap-allocate buffers to avoid stack overflow in small tasks
    uint8_t* data_buf = (uint8_t*)calloc(256, 1);
    uint8_t* final_data = (uint8_t*)calloc(256, 1);
    uint8_t (*backup)[QR_MAX_MODULES] = (uint8_t(*)[QR_MAX_MODULES])malloc(QR_MAX_MODULES * QR_MAX_MODULES);
    if (!data_buf || !final_data || !backup) {
        free(data_buf); free(final_data); free(backup);
        ESP_LOGE(TAG, "Failed to allocate QR work buffers");
        return false;
    }
    
    // Bit writer
    int bit_pos = 0;
    #define WRITE_BITS(val, count) do { \
        for (int _i = (count) - 1; _i >= 0; _i--) { \
            data_buf[bit_pos / 8] |= (((val) >> _i) & 1) << (7 - (bit_pos % 8)); \
            bit_pos++; \
        } \
    } while(0)
    
    // Mode indicator: 0100 = byte mode
    WRITE_BITS(0x4, 4);
    // Character count (8 bits for v1-9)
    WRITE_BITS(text_len, 8);
    // Data
    for (int i = 0; i < text_len; i++) {
        WRITE_BITS((uint8_t)text[i], 8);
    }
    // Terminator (up to 4 zero bits)
    int remaining = data_codewords * 8 - bit_pos;
    if (remaining > 4) remaining = 4;
    WRITE_BITS(0, remaining);
    
    // Pad to byte boundary
    if (bit_pos % 8 != 0) {
        WRITE_BITS(0, 8 - (bit_pos % 8));
    }
    
    // Pad with 0xEC, 0x11
    int byte_pos = bit_pos / 8;
    while (byte_pos < data_codewords) {
        data_buf[byte_pos++] = 0xEC;
        if (byte_pos < data_codewords) data_buf[byte_pos++] = 0x11;
    }
    
    #undef WRITE_BITS
    
    // Compute ECC
    int num_blocks = qr_num_blocks[version];
    
    if (num_blocks == 1) {
        memcpy(final_data, data_buf, data_codewords);
        rs_encode(data_buf, data_codewords, final_data + data_codewords, ec_codewords);
    } else {
        // For v6 with 2 blocks: interleave
        int short_block_len = data_codewords / num_blocks;
        int long_blocks = data_codewords % num_blocks;
        int short_blocks = num_blocks - long_blocks;
        int ec_per_block = ec_codewords / num_blocks;
        
        uint8_t block_data[2][128];
        uint8_t block_ec[2][64];
        int block_len[2];
        int offset = 0;
        
        for (int b = 0; b < num_blocks; b++) {
            block_len[b] = short_block_len + (b >= short_blocks ? 1 : 0);
            memcpy(block_data[b], data_buf + offset, block_len[b]);
            rs_encode(block_data[b], block_len[b], block_ec[b], ec_per_block);
            offset += block_len[b];
        }
        
        // Interleave data
        int idx = 0;
        int max_data_len = short_block_len + (long_blocks > 0 ? 1 : 0);
        for (int i = 0; i < max_data_len; i++) {
            for (int b = 0; b < num_blocks; b++) {
                if (i < block_len[b]) {
                    final_data[idx++] = block_data[b][i];
                }
            }
        }
        // Interleave EC
        for (int i = 0; i < ec_per_block; i++) {
            for (int b = 0; b < num_blocks; b++) {
                final_data[idx++] = block_ec[b][i];
            }
        }
    }
    
    // Draw function patterns
    qr_draw_function_patterns(qr);
    
    // Place data
    qr_place_data(qr, final_data, total_codewords * 8);
    
    // Try all 8 masks, pick best
    memcpy(backup, qr->modules, QR_MAX_MODULES * QR_MAX_MODULES);
    
    int best_mask = 0;
    int best_penalty = 0x7FFFFFFF;
    for (int m = 0; m < 8; m++) {
        memcpy(qr->modules, backup, QR_MAX_MODULES * QR_MAX_MODULES);
        int p = qr_apply_mask(qr, m, NULL);
        if (p < best_penalty) {
            best_penalty = p;
            best_mask = m;
        }
    }
    
    // Apply best mask
    memcpy(qr->modules, backup, QR_MAX_MODULES * QR_MAX_MODULES);
    qr_apply_mask(qr, best_mask, NULL);
    
    // Write format info
    qr_write_format(qr, best_mask);
    
    free(data_buf);
    free(final_data);
    free(backup);
    return true;
}

// ============================================================
// LVGL Display
// ============================================================

static lv_obj_t* qr_panel = NULL;
static esp_timer_handle_t qr_timer = NULL;

static void canvas_delete_cb(lv_event_t* e) {
    void* buf = lv_event_get_user_data(e);
    if (buf) heap_caps_free(buf);
}

static void qr_timer_cb(void* arg) {
    qrcode_display_hide();
}

void qrcode_display_hide(void) {
    if (!qr_panel) return;
    lvgl_port_lock(0);
    lv_obj_del(qr_panel);
    qr_panel = NULL;
    lvgl_port_unlock();
    
    if (qr_timer) {
        esp_timer_stop(qr_timer);
        esp_timer_delete(qr_timer);
        qr_timer = NULL;
    }
    ESP_LOGI(TAG, "QR code hidden");
}

void qrcode_display_show(const char* url, int duration_ms) {
    if (!url || strlen(url) == 0) return;
    
    // Hide previous if any
    if (qr_panel) {
        qrcode_display_hide();
    }
    
    // Encode QR
    QrCode* qr = (QrCode*)calloc(1, sizeof(QrCode));
    if (!qr) {
        ESP_LOGE(TAG, "Failed to allocate QR code");
        return;
    }
    
    if (!qr_encode(qr, url)) {
        free(qr);
        return;
    }
    
    ESP_LOGI(TAG, "QR encoded: v%d, %dx%d modules, url=%s", qr->version, qr->size, qr->size, url);
    
    int qr_size = qr->size;
    // Calculate module pixel size for 240x240 display
    // Reserve space for title text (~30px top) and URL text (~25px bottom)
    int available = 240 - 55;  // ~185 pixels for QR
    int module_px = available / qr_size;
    if (module_px < 2) module_px = 2;
    int qr_px = module_px * qr_size;
    
    lvgl_port_lock(0);
    
    lv_obj_t* screen = lv_screen_active();
    
    // Create overlay panel
    qr_panel = lv_obj_create(screen);
    lv_obj_set_size(qr_panel, 240, 240);
    lv_obj_set_pos(qr_panel, 0, 0);
    lv_obj_set_style_bg_color(qr_panel, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(qr_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(qr_panel, 0, 0);
    lv_obj_set_style_radius(qr_panel, 0, 0);
    lv_obj_set_style_pad_all(qr_panel, 0, 0);
    lv_obj_clear_flag(qr_panel, LV_OBJ_FLAG_SCROLLABLE);
    
    // Title label
    lv_obj_t* title = lv_label_create(qr_panel);
    lv_label_set_text(title, LV_SYMBOL_WIFI " Web Control");
    lv_obj_set_style_text_color(title, lv_color_black(), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_14, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 4);
    
    // Draw QR code using individual LVGL objects (small rectangles)
    // Use a container for the QR modules
    lv_obj_t* qr_container = lv_obj_create(qr_panel);
    lv_obj_set_size(qr_container, qr_px + 8, qr_px + 8); // 4px quiet zone
    lv_obj_align(qr_container, LV_ALIGN_CENTER, 0, -5);
    lv_obj_set_style_bg_color(qr_container, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(qr_container, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(qr_container, 0, 0);
    lv_obj_set_style_radius(qr_container, 0, 0);
    lv_obj_set_style_pad_all(qr_container, 4, 0);
    lv_obj_clear_flag(qr_container, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(qr_container, LV_LAYOUT_NONE);
    
    // Use a canvas to draw the QR code efficiently
    // Canvas buffer: RGB565, qr_px x qr_px
    int canvas_w = qr_px;
    int canvas_h = qr_px;
    size_t buf_size = LV_CANVAS_BUF_SIZE(canvas_w, canvas_h, 16, LV_DRAW_BUF_STRIDE_ALIGN);
    void* canvas_buf = heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!canvas_buf) {
        canvas_buf = heap_caps_malloc(buf_size, MALLOC_CAP_8BIT);
    }
    
    if (canvas_buf) {
        lv_obj_t* canvas = lv_canvas_create(qr_container);
        lv_canvas_set_buffer(canvas, canvas_buf, canvas_w, canvas_h, LV_COLOR_FORMAT_RGB565);
        lv_canvas_fill_bg(canvas, lv_color_white(), LV_OPA_COVER);
        lv_obj_align(canvas, LV_ALIGN_CENTER, 0, 0);
        
        // Draw modules
        for (int y = 0; y < qr_size; y++) {
            for (int x = 0; x < qr_size; x++) {
                if (qr->modules[y][x]) {
                    // Fill black rectangle
                    for (int dy = 0; dy < module_px; dy++) {
                        for (int dx = 0; dx < module_px; dx++) {
                            lv_canvas_set_px(canvas, x * module_px + dx, y * module_px + dy,
                                           lv_color_black(), LV_OPA_COVER);
                        }
                    }
                }
            }
        }
        
        // Store buffer pointer for cleanup - use user_data
        lv_obj_add_event_cb(canvas, canvas_delete_cb, LV_EVENT_DELETE, canvas_buf);
    } else {
        ESP_LOGW(TAG, "Canvas alloc failed, drawing with objects");
        // Fallback: draw with rectangles (more memory for objects but no big buffer)
        for (int y = 0; y < qr_size; y++) {
            for (int x = 0; x < qr_size; x++) {
                if (qr->modules[y][x]) {
                    lv_obj_t* px = lv_obj_create(qr_container);
                    lv_obj_set_size(px, module_px, module_px);
                    lv_obj_set_pos(px, x * module_px, y * module_px);
                    lv_obj_set_style_bg_color(px, lv_color_black(), 0);
                    lv_obj_set_style_bg_opa(px, LV_OPA_COVER, 0);
                    lv_obj_set_style_border_width(px, 0, 0);
                    lv_obj_set_style_radius(px, 0, 0);
                    lv_obj_set_style_pad_all(px, 0, 0);
                }
            }
        }
    }
    
    // URL label at bottom
    lv_obj_t* url_label = lv_label_create(qr_panel);
    lv_label_set_text(url_label, url);
    lv_obj_set_style_text_color(url_label, lv_color_make(0x33, 0x33, 0x33), 0);
    lv_obj_set_style_text_font(url_label, &lv_font_montserrat_14, 0);
    lv_obj_set_width(url_label, 230);
    lv_obj_set_style_text_align(url_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(url_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_align(url_label, LV_ALIGN_BOTTOM_MID, 0, -4);
    
    lvgl_port_unlock();
    
    free(qr);
    
    ESP_LOGI(TAG, "QR code displayed: %s (module=%dpx, total=%dpx)", url, module_px, qr_px);
    
    // Setup auto-dismiss timer
    if (duration_ms > 0) {
        esp_timer_create_args_t timer_args = {
            .callback = qr_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "qr_dismiss",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&timer_args, &qr_timer) == ESP_OK) {
            esp_timer_start_once(qr_timer, (uint64_t)duration_ms * 1000);
        }
    }
}

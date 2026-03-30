/*
 * HX1838 IR Receiver Implementation
 * Uses ESP32 RMT peripheral to decode NEC protocol
 */

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/rmt_rx.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "ir_remote.h"

static const char *TAG = "ir_remote";

// RMT configuration
#define RMT_CLK_RES_HZ      1000000  // 1MHz resolution, 1 tick = 1us
#define RMT_MEM_BLOCK_SYMBOLS 64
#define RMT_IR_RESOLUTION_HZ 1000000

// NEC protocol configuration
#define NEC_LEADING_CODE_DURATION_0  9000
#define NEC_LEADING_CODE_DURATION_1  4500
#define NEC_PAYLOAD_ZERO_DURATION_0  560
#define NEC_PAYLOAD_ZERO_DURATION_1  560
#define NEC_PAYLOAD_ONE_DURATION_0   560
#define NEC_PAYLOAD_ONE_DURATION_1   1690
#define NEC_REPEAT_CODE_DURATION_0   9000
#define NEC_REPEAT_CODE_DURATION_1   2250

// Margin for timing checks - wider tolerance for cheap remotes
#define NEC_DECODE_MARGIN 400

// Debounce: minimum ms between same command
#define IR_DEBOUNCE_MS 150

// IR receiver state
static rmt_channel_handle_t rx_channel = NULL;
static rmt_symbol_word_t raw_symbols[64];
static QueueHandle_t receive_queue = NULL;
static ir_callback_t user_callback = NULL;
static uint8_t last_address = 0;
static uint8_t last_command = 0;
static uint32_t last_cmd_time = 0;  // For debounce
static bool is_active = false;

// IR log buffer (circular buffer for last commands)
#define IR_LOG_SIZE 20
typedef struct {
    uint8_t address;
    uint8_t command;
    uint32_t timestamp;
} ir_log_entry_t;

static ir_log_entry_t ir_log_buffer[IR_LOG_SIZE];
static int ir_log_index = 0;
static int ir_log_count = 0;

// NEC IR frame structure
typedef struct {
    uint8_t address;
    uint8_t address_inv;
    uint8_t command;
    uint8_t command_inv;
} nec_frame_t;

// Check if RMT symbol matches NEC timing
static inline bool nec_check_in_range(uint32_t signal_duration, uint32_t spec_duration) {
    return (signal_duration < (spec_duration + NEC_DECODE_MARGIN)) &&
           (signal_duration > (spec_duration - NEC_DECODE_MARGIN));
}

// Check if this is a NEC repeat code (9ms + 2.25ms)
static bool nec_is_repeat_code(rmt_symbol_word_t *symbols, size_t symbol_num) {
    if (symbol_num < 2) return false;
    return nec_check_in_range(symbols[0].duration0, NEC_REPEAT_CODE_DURATION_0) &&
           nec_check_in_range(symbols[0].duration1, NEC_REPEAT_CODE_DURATION_1);
}

// Parse RMT symbols to NEC frame
static bool nec_parse_frame(rmt_symbol_word_t *symbols, size_t symbol_num, nec_frame_t *result) {
    if (symbol_num < 34) {  // NEC frame needs at least 34 symbols (header + 32 bits + end)
        return false;
    }

    // Check leading code (9ms high + 4.5ms low)
    if (!nec_check_in_range(symbols[0].duration0, NEC_LEADING_CODE_DURATION_0) ||
        !nec_check_in_range(symbols[0].duration1, NEC_LEADING_CODE_DURATION_1)) {
        return false;
    }

    // Decode 32 bits
    uint32_t addr = 0;
    uint32_t cmd = 0;
    
    for (int i = 0; i < 16; i++) {
        if (nec_check_in_range(symbols[i + 1].duration1, NEC_PAYLOAD_ONE_DURATION_1)) {
            addr |= (1 << i);
        }
    }
    
    for (int i = 0; i < 16; i++) {
        if (nec_check_in_range(symbols[i + 17].duration1, NEC_PAYLOAD_ONE_DURATION_1)) {
            cmd |= (1 << i);
        }
    }

    result->address = addr & 0xFF;
    result->address_inv = (addr >> 8) & 0xFF;
    result->command = cmd & 0xFF;
    result->command_inv = (cmd >> 8) & 0xFF;

    return true;
}

// RMT receive done callback
static bool rmt_rx_done_callback(rmt_channel_handle_t channel, const rmt_rx_done_event_data_t *edata, void *user_data) {
    BaseType_t high_task_wakeup = pdFALSE;
    QueueHandle_t receive_queue = (QueueHandle_t)user_data;
    
    // Send the received symbol count to the queue
    xQueueSendFromISR(receive_queue, edata, &high_task_wakeup);
    
    return high_task_wakeup == pdTRUE;
}

// IR receiver task
static void ir_receiver_task(void *arg) {
    rmt_rx_done_event_data_t rx_data;
    nec_frame_t nec_frame;
    uint32_t last_log_time = 0;
    uint32_t tick_count = 0;
    
    ESP_LOGI(TAG, "✅ IR receiver task started - waiting for signals on GPIO %d", IR_RX_GPIO);
    ESP_LOGI(TAG, "📡 Heartbeat will be logged every 30 seconds...");
    
    // Start RMT receiver
    rmt_receive_config_t receive_config = {
        .signal_range_min_ns = 1250,     // Filter out short glitches
        .signal_range_max_ns = 12000000, // Max pulse width
    };
    
    while (1) {
        tick_count++;
        
        // Start receiving
        ESP_ERROR_CHECK(rmt_receive(rx_channel, raw_symbols, sizeof(raw_symbols), &receive_config));
        
        // Periodic heartbeat log (every 60 seconds)
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        if (now - last_log_time > 60000) {
            ESP_LOGI(TAG, "📡 IR receiver ALIVE (tick=%lu)", tick_count);
            last_log_time = now;
        }
        
        // Wait for RMT RX done signal
        if (xQueueReceive(receive_queue, &rx_data, portMAX_DELAY) == pdPASS) {
            is_active = true;
            now = xTaskGetTickCount() * portTICK_PERIOD_MS;
            
            // Try full NEC frame parse first
            if (nec_parse_frame(rx_data.received_symbols, rx_data.num_symbols, &nec_frame)) {
                // Debounce: skip if same command within IR_DEBOUNCE_MS
                if (nec_frame.command == last_command && 
                    nec_frame.address == last_address &&
                    (now - last_cmd_time) < IR_DEBOUNCE_MS) {
                    ESP_LOGD(TAG, "Debounce: skip duplicate 0x%02X (%lums)", nec_frame.command, now - last_cmd_time);
                    is_active = false;
                    continue;
                }
                
                ESP_LOGI(TAG, "✅ NEC decoded: Addr=0x%02X Cmd=0x%02X", nec_frame.address, nec_frame.command);
                
                last_address = nec_frame.address;
                last_command = nec_frame.command;
                last_cmd_time = now;
                
                // Add to log buffer
                ir_log_buffer[ir_log_index].address = nec_frame.address;
                ir_log_buffer[ir_log_index].command = nec_frame.command;
                ir_log_buffer[ir_log_index].timestamp = now;
                ir_log_index = (ir_log_index + 1) % IR_LOG_SIZE;
                if (ir_log_count < IR_LOG_SIZE) ir_log_count++;
                
                // Call user callback
                if (user_callback) {
                    user_callback(nec_frame.address, nec_frame.command);
                }
            } else if (nec_is_repeat_code(rx_data.received_symbols, rx_data.num_symbols)) {
                // NEC repeat code - resend last command if within 300ms
                if (last_command != 0 && (now - last_cmd_time) < 300) {
                    ESP_LOGD(TAG, "🔁 NEC repeat: Addr=0x%02X Cmd=0x%02X", last_address, last_command);
                    last_cmd_time = now;
                    // Only repeat for movement commands (continuous actions)
                    if (last_command == 0x18 || last_command == 0x52 || 
                        last_command == 0x08 || last_command == 0x5A) {
                        if (user_callback) {
                            user_callback(last_address, last_command);
                        }
                    }
                }
            }
            // Silently ignore other invalid frames (noise)
            
            is_active = false;
        }
    }
}

// Initialize IR receiver
void ir_remote_init(void) {
    ESP_LOGI(TAG, "🔧 ========================================");
    ESP_LOGI(TAG, "🔧 Initializing HX1838 IR Receiver");
    ESP_LOGI(TAG, "🔧 GPIO Pin: %d", IR_RX_GPIO);
    ESP_LOGI(TAG, "🔧 Protocol: NEC");
    ESP_LOGI(TAG, "🔧 ========================================");
    
    // Create receive queue (depth 4 to buffer signals during processing)
    receive_queue = xQueueCreate(4, sizeof(rmt_rx_done_event_data_t));
    if (!receive_queue) {
        ESP_LOGE(TAG, "❌ Failed to create receive queue");
        return;
    }
    ESP_LOGI(TAG, "✅ Receive queue created (depth=4)");
    
    // Configure RMT RX channel
    rmt_rx_channel_config_t rx_channel_cfg = {
        .gpio_num = IR_RX_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RMT_IR_RESOLUTION_HZ,
        .mem_block_symbols = RMT_MEM_BLOCK_SYMBOLS,
    };
    
    ESP_ERROR_CHECK(rmt_new_rx_channel(&rx_channel_cfg, &rx_channel));
    ESP_LOGI(TAG, "✅ RMT RX channel created");
    
    // Register RX done callback
    rmt_rx_event_callbacks_t cbs = {
        .on_recv_done = rmt_rx_done_callback,
    };
    ESP_ERROR_CHECK(rmt_rx_register_event_callbacks(rx_channel, &cbs, receive_queue));
    ESP_LOGI(TAG, "✅ RX callback registered");
    
    // Enable RMT RX channel
    ESP_ERROR_CHECK(rmt_enable(rx_channel));
    ESP_LOGI(TAG, "✅ RMT RX channel enabled");
    
    // Create IR receiver task (priority 10 = high, so IR is responsive)
    xTaskCreate(ir_receiver_task, "ir_rx_task", 4096, NULL, 10, NULL);
    ESP_LOGI(TAG, "✅ IR receiver task created (priority=10)");
    
    ESP_LOGI(TAG, "🎉 IR receiver initialized successfully!");
    ESP_LOGI(TAG, "📡 Point your IR remote at the HX1838 sensor and press buttons");
}

// Set callback function
void ir_remote_set_callback(ir_callback_t callback) {
    user_callback = callback;
    if (callback) {
        ESP_LOGI(TAG, "✅ IR callback function registered");
    } else {
        ESP_LOGI(TAG, "⚠️ IR callback function cleared");
    }
}

// Get last received command
uint8_t ir_remote_get_last_command(void) {
    return last_command;
}

// Get last received address
uint8_t ir_remote_get_last_address(void) {
    return last_address;
}

// Check if IR is receiving
bool ir_remote_is_active(void) {
    return is_active;
}

// Get IR log count
int ir_remote_get_log_count(void) {
    return ir_log_count;
}

// Get IR log entry by index (0 = oldest, count-1 = newest)
void ir_remote_get_log_entry(int index, uint8_t *address, uint8_t *command, uint32_t *timestamp) {
    if (index < 0 || index >= ir_log_count) return;
    
    int actual_index;
    if (ir_log_count < IR_LOG_SIZE) {
        actual_index = index;
    } else {
        actual_index = (ir_log_index + index) % IR_LOG_SIZE;
    }
    
    if (address) *address = ir_log_buffer[actual_index].address;
    if (command) *command = ir_log_buffer[actual_index].command;
    if (timestamp) *timestamp = ir_log_buffer[actual_index].timestamp;
}

// Clear IR log
void ir_remote_clear_log(void) {
    int old_count = ir_log_count;
    ir_log_index = 0;
    ir_log_count = 0;
    ESP_LOGI(TAG, "🗑️ IR log cleared (%d entries removed)", old_count);
}

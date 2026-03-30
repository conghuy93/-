/*
 * Robot MCP Controller - LLM Tools for Robot Control
 * Provides voice/LLM control of the 4-servo robot
 */

#ifndef ROBOT_MCP_CONTROLLER_H
#define ROBOT_MCP_CONTROLLER_H

#include "robot_control.h"
#include "mcp_server.h"
#include "webserver.h"
#include "qrcode_display.h"
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>
#include <string>
#include <cmath>

#define TAG_MCP "robot_mcp"

// Forward declaration for play dead trigger (webserver.c has task handle protection)
extern "C" void trigger_play_dead(void);

// MCP movement task parameter structure
typedef struct {
    int speed;
    int turn;
    int duration;
    bool is_roll; // true=roll, false=walk
} move_task_params_t;

// Spin task parameter structure
typedef struct {
    int speed;      // -100 to 100 (negative = left, positive = right)
    int duration;   // ms
} spin_task_params_t;

// Spin circle task parameter structure
typedef struct {
    int speed;      // -100 to 100 (negative = left spin, positive = right spin)
    int duration;   // ms for RF spin phase
} spin_circle_task_params_t;

// Dance task parameter structure
typedef struct {
    int duration;
} dance_task_params_t;

// Steps task parameter structure
typedef struct {
    int steps;        // number of walk cycles (1 cycle = 5 servo phases = 1 "bước")
    int speed;        // j_y value: -100(lùi)~100(tiến), default 70
    int turn;         // j_x value: -100~100, default 0
} steps_task_params_t;

// Background walk/roll task (non-blocking)
static void move_task_func(void* pvParameters) {
    move_task_params_t* params = (move_task_params_t*)pvParameters;
    
    // CRITICAL: Clear manual_mode so robot_control_task processes joystick values
    // (tilt/dance/servo_direct_write set manual_mode=true and never clear it)
    set_manual_mode(false);
    
    if (params->is_roll) {
        ninja_set_roll();
    } else {
        ninja_set_walk();
    }
    
    control_state_t* state = get_control_state();
    state->j_y = params->speed;
    state->j_x = params->turn;
    
    vTaskDelay(pdMS_TO_TICKS(params->duration));
    
    state->j_x = 0;
    state->j_y = 0;
    
    ESP_LOGI(TAG_MCP, "Move task done: %s speed=%d turn=%d dur=%dms",
             params->is_roll ? "roll" : "walk", params->speed, params->turn, params->duration);
    
    free(params);
    vTaskDelete(NULL);
}

// Steps task: run exactly N walk cycles using test_mode_active mechanism
// Each cycle = 5 servo phases (tilt-right → RF-fwd → tilt-left → LF-fwd → stop)
// This maps "đi 5 bước" → 5 complete walking cycles
static void steps_task_func(void* pvParameters) {
    steps_task_params_t* params = (steps_task_params_t*)pvParameters;
    int steps = params->steps;
    int speed = params->speed;
    int turn  = params->turn;
    free(params);

    if (steps <= 0 || steps > 50) steps = 1;
    if (speed == 0) speed = 70;

    ESP_LOGI(TAG_MCP, "[STEPS] Starting %d cycle(s), speed=%d turn=%d", steps, speed, turn);

    set_manual_mode(false);
    ninja_set_walk();

    control_state_t* state = get_control_state();

    // Activate test-mode counter: robot_control.c will decrement on each
    // completed cycle and clear test_mode_active when done.
    state->test_mode_active      = true;
    state->test_cycles_remaining = steps;
    state->j_y = (int8_t)speed;
    state->j_x = (int8_t)turn;

    // Wait until the walk logic clears test_mode_active (timeout: 3 s/cycle)
    const int timeout_ms = steps * 3000 + 1000;
    int waited = 0;
    while (state->test_mode_active && waited < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(50));
        waited += 50;
    }

    // Safety: make sure joystick returns to neutral and mode cleared
    state->j_x = 0;
    state->j_y = 0;
    state->test_mode_active = false;

    if (waited >= timeout_ms) {
        ESP_LOGW(TAG_MCP, "[STEPS] Timeout after %d ms, stopping", waited);
    } else {
        ESP_LOGI(TAG_MCP, "[STEPS] %d cycle(s) completed in %d ms", steps, waited);
    }

    vTaskDelete(NULL);
}

// Turn task: same logic as web UI TurnLeft/TurnRight buttons
// In WALK mode: tilt -> foot rotation -> neutral -> go_home
// In ROLL mode: joystick turn
static void turn_task_func(void* pvParameters) {
    spin_task_params_t* params = (spin_task_params_t*)pvParameters;
    int direction = params->speed;  // positive=right, negative=left
    int speed_ms = params->duration; // duration used as speed_ms for turn
    free(params);
    
    robot_mode_t mode = get_robot_mode();
    calibration_t* cal = get_calibration();
    control_state_t* state = get_control_state();
    
    ESP_LOGI(TAG_MCP, "Turn task started: dir=%s speed_ms=%d mode=%s",
             direction > 0 ? "right" : "left", speed_ms,
             mode == MODE_WALK ? "walk" : "roll");
    
    if (mode == MODE_WALK) {
        if (direction < 0) {
            // Turn LEFT (same as WEB_TASK_TURN_LEFT)
            ninja_tilt_left();
            vTaskDelay(pdMS_TO_TICKS(speed_ms));
            
            int lf_angle = cal->lf_neutral + cal->lffwrs;
            servo_direct_write(SERVO_CH_LEFT_FOOT, lf_angle);
            vTaskDelay(pdMS_TO_TICKS(speed_ms));
            servo_direct_write(SERVO_CH_LEFT_FOOT, cal->lf_neutral);
            
            state->manual_mode = false;
            go_home();
        } else {
            // Turn RIGHT (same as WEB_TASK_TURN_RIGHT)
            ninja_tilt_right();
            vTaskDelay(pdMS_TO_TICKS(speed_ms));
            
            int rf_angle = cal->rf_neutral - cal->rffwrs;
            servo_direct_write(SERVO_CH_RIGHT_FOOT, rf_angle);
            vTaskDelay(pdMS_TO_TICKS(speed_ms));
            servo_direct_write(SERVO_CH_RIGHT_FOOT, cal->rf_neutral);
            
            state->manual_mode = false;
            go_home();
        }
    } else {
        // ROLL mode: use joystick
        state->manual_mode = false;
        if (direction < 0) {
            state->j_x = -75;
            state->j_y = -64;
        } else {
            state->j_x = 51;
            state->j_y = -81;
        }
        vTaskDelay(pdMS_TO_TICKS(speed_ms));
        state->j_x = 0;
        state->j_y = 0;
    }
    
    ESP_LOGI(TAG_MCP, "Turn task done");
    vTaskDelete(NULL);
}

// Spin circle task: tilt right -> spin RF for duration -> stop -> home
static void spin_circle_task_func(void* pvParameters) {
    spin_circle_task_params_t* params = (spin_circle_task_params_t*)pvParameters;
    int speed = params->speed;
    int duration = params->duration;
    free(params);
    
    ESP_LOGI(TAG_MCP, "Spin circle task started: speed=%d dur=%dms", speed, duration);
    
    // Step 1: Tilt to the direction
    if (speed > 0) {
        ninja_tilt_right();
    } else {
        ninja_tilt_left();
    }
    vTaskDelay(pdMS_TO_TICKS(500));
    
    // Step 2: Spin RF (right foot forward) for duration with specified speed
    ninja_spin_in_place(speed);
    vTaskDelay(pdMS_TO_TICKS(duration));
    
    // Step 3: Stop spinning
    ninja_spin_in_place(0);
    vTaskDelay(pdMS_TO_TICKS(300));
    
    // Step 4: Return home
    set_manual_mode(false);
    go_home();
    
    ESP_LOGI(TAG_MCP, "Spin circle task done");
    vTaskDelete(NULL);
}

// Dance task function (runs in separate FreeRTOS task to avoid blocking LLM)
static void dance_task_func(void* pvParameters) {
    dance_task_params_t* params = (dance_task_params_t*)pvParameters;
    int duration = params->duration;
    free(params);
    
    ESP_LOGI(TAG_MCP, "Dance task started: %dms", duration);
    
    // Start playing "em" song
    bool music_started = ninja_play_music("em");
    if (!music_started) {
        ESP_LOGW(TAG_MCP, "Failed to start music, dancing without it");
    }
    
    ninja_set_walk();
    
    int elapsed = 0;
    while (elapsed < duration) {
        ninja_tilt_left();
        vTaskDelay(pdMS_TO_TICKS(500));
        elapsed += 500;
        
        if (elapsed >= duration) break;
        
        ninja_tilt_right();
        vTaskDelay(pdMS_TO_TICKS(500));
        elapsed += 500;
        
        if (elapsed >= duration) break;
        
        control_state_t* state = get_control_state();
        state->j_y = 60;
        state->j_x = 50;
        vTaskDelay(pdMS_TO_TICKS(800));
        state->j_x = -50;
        vTaskDelay(pdMS_TO_TICKS(800));
        state->j_x = 0;
        state->j_y = 0;
        elapsed += 1600;
    }
    
    // Wait for music to finish (max 30 more seconds)
    if (music_started) {
        ESP_LOGI(TAG_MCP, "Dance complete, waiting for music to finish...");
        int music_wait = 0;
        while (ninja_is_music_playing() && music_wait < 30000) {
            vTaskDelay(pdMS_TO_TICKS(500));
            music_wait += 500;
        }
        ninja_stop_music();
    }
    
    // CRITICAL: Clear manual_mode before go_home so robot_control_task resumes
    set_manual_mode(false);
    go_home();
    ESP_LOGI(TAG_MCP, "Dance task finished");
    
    vTaskDelete(NULL);
}

// Helper function to register robot MCP tools
static void register_robot_mcp_tools() {
    auto& mcp_server = McpServer::GetInstance();
    
    // === SMART MOVE: Auto-detect current mode ===
    mcp_server.AddTool(
        "self.robot.move",
        "Di chuyển robot. speed: -100(lùi)~100(tiến), mặc định 70. turn: -100(trái)~100(phải). duration: ms, mặc định 1500.",
        PropertyList({
            Property("speed", kPropertyTypeInteger),
            Property("turn", kPropertyTypeInteger),
            Property("duration", kPropertyTypeInteger),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            int speed = 70;
            int turn = 0;
            int duration = 1500;
            
            try { speed = properties["speed"].value<int>(); } catch(...) {}
            try { turn = properties["turn"].value<int>(); } catch(...) {}
            try { duration = properties["duration"].value<int>(); } catch(...) {}
            
            if (speed < -100) speed = -100;
            if (speed > 100) speed = 100;
            if (turn < -100) turn = -100;
            if (turn > 100) turn = 100;
            if (duration < 100) duration = 100;
            if (duration > 10000) duration = 10000;
            
            // Auto-detect current mode
            robot_mode_t mode = get_robot_mode();
            bool is_roll = (mode == MODE_ROLL);
            
            move_task_params_t* params = (move_task_params_t*)malloc(sizeof(move_task_params_t));
            if (!params) return std::string("Lỗi bộ nhớ");
            params->speed = speed;
            params->turn = turn;
            params->duration = duration;
            params->is_roll = is_roll;
            
            xTaskCreateWithCaps(move_task_func, "move_task", 4096, params, 5, NULL, MALLOC_CAP_SPIRAM);
            
            const char* mode_str = is_roll ? "lăn" : "đi bộ";
            ESP_LOGI(TAG_MCP, "Move [%s]: speed=%d turn=%d dur=%dms", mode_str, speed, turn, duration);
            return std::string("Robot đang " + std::string(mode_str) + 
                   " speed=" + std::to_string(speed) + 
                   " turn=" + std::to_string(turn) + 
                   " trong " + std::to_string(duration) + "ms");
        }
    );
    
    // Walk command - FORCES walk mode
    mcp_server.AddTool(
        "self.robot.walk",
        "Ép walk rồi di chuyển. speed: -100~100, turn: -100~100, duration: ms.",
        PropertyList({
            Property("speed", kPropertyTypeInteger),
            Property("turn", kPropertyTypeInteger),
            Property("duration", kPropertyTypeInteger),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            int speed = 70;
            int turn = 0;
            int duration = 2000;
            
            try { speed = properties["speed"].value<int>(); } catch(...) {}
            try { turn = properties["turn"].value<int>(); } catch(...) {}
            try { duration = properties["duration"].value<int>(); } catch(...) {}
            
            if (speed < -100) speed = -100;
            if (speed > 100) speed = 100;
            if (turn < -100) turn = -100;
            if (turn > 100) turn = 100;
            if (duration < 100) duration = 100;
            if (duration > 10000) duration = 10000;
            
            move_task_params_t* params = (move_task_params_t*)malloc(sizeof(move_task_params_t));
            if (!params) return std::string("Lỗi bộ nhớ");
            params->speed = speed;
            params->turn = turn;
            params->duration = duration;
            params->is_roll = false;
            
            xTaskCreateWithCaps(move_task_func, "walk_task", 4096, params, 5, NULL, MALLOC_CAP_SPIRAM);
            
            ESP_LOGI(TAG_MCP, "Walk: speed=%d turn=%d duration=%dms (non-blocking)", speed, turn, duration);
            return std::string("Robot đang đi tốc độ " + std::to_string(speed) + " trong " + std::to_string(duration) + "ms");
        }
    );
    
    // Roll command
    mcp_server.AddTool(
        "self.robot.roll",
        "Ép roll rồi di chuyển. speed: -100~100, turn: -100~100, duration: ms.",
        PropertyList({
            Property("speed", kPropertyTypeInteger),
            Property("turn", kPropertyTypeInteger),
            Property("duration", kPropertyTypeInteger),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            int speed = 50;
            int turn = 0;
            int duration = 2000;
            
            try { speed = properties["speed"].value<int>(); } catch(...) {}
            try { turn = properties["turn"].value<int>(); } catch(...) {}
            try { duration = properties["duration"].value<int>(); } catch(...) {}
            
            if (speed < -100) speed = -100;
            if (speed > 100) speed = 100;
            if (turn < -100) turn = -100;
            if (turn > 100) turn = 100;
            if (duration < 100) duration = 100;
            if (duration > 10000) duration = 10000;
            
            move_task_params_t* params = (move_task_params_t*)malloc(sizeof(move_task_params_t));
            if (!params) return std::string("Lỗi bộ nhớ");
            params->speed = speed;
            params->turn = turn;
            params->duration = duration;
            params->is_roll = true;
            
            xTaskCreateWithCaps(move_task_func, "roll_task", 4096, params, 5, NULL, MALLOC_CAP_SPIRAM);
            
            ESP_LOGI(TAG_MCP, "Roll: speed=%d turn=%d duration=%dms (non-blocking)", speed, turn, duration);
            return std::string("Robot đang lăn tốc độ " + std::to_string(speed) + " trong " + std::to_string(duration) + "ms");
        }
    );
    
    // Home command
    mcp_server.AddTool(
        "self.robot.home",
        "Về vị trí đứng thẳng ban đầu.",
        PropertyList(),
        [](const PropertyList& properties) -> ReturnValue {
            (void)properties;
            set_manual_mode(false);
            go_home();
            ESP_LOGI(TAG_MCP, "Robot returned home");
            return std::string("Robot đã về vị trí ban đầu");
        }
    );
    
    // Tilt command (NGHIÊNG - chỉ nghiêng thân, KHÔNG quay)
    mcp_server.AddTool(
        "self.robot.tilt",
        "Nghiêng thân trái/phải (không quay). direction: left/right.",
        PropertyList({
            Property("direction", kPropertyTypeString),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            std::string direction = "left";
            try { direction = properties["direction"].value<std::string>(); } catch(...) {}
            
            if (direction == "left") {
                ninja_tilt_left();
                ESP_LOGI(TAG_MCP, "Tilted left");
            } else {
                ninja_tilt_right();
                ESP_LOGI(TAG_MCP, "Tilted right");
            }
            
            // Hold tilt for 1 second then clear manual_mode so subsequent MCP commands work
            vTaskDelay(pdMS_TO_TICKS(1000));
            set_manual_mode(false);
            
            return std::string(direction == "left" ? "Robot đã nghiêng trái" : "Robot đã nghiêng phải");
        }
    );
    
    // Spin/Turn command (QUAY - giống nút TurnLeft/TurnRight trên web UI)
    mcp_server.AddTool(
        "self.robot.spin",
        "Quay thân robot. direction: left/right. speed_ms: 100-1500 (mặc định 500).",
        PropertyList({
            Property("direction", kPropertyTypeString),
            Property("speed_ms", kPropertyTypeInteger),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            std::string direction = "right";
            int speed_ms = 500;
            
            try { direction = properties["direction"].value<std::string>(); } catch(...) {}
            try { speed_ms = properties["speed_ms"].value<int>(); } catch(...) {}
            
            if (speed_ms < 100) speed_ms = 100;
            if (speed_ms > 1500) speed_ms = 1500;
            
            spin_task_params_t* params = (spin_task_params_t*)malloc(sizeof(spin_task_params_t));
            if (!params) return std::string("Lỗi bộ nhớ");
            params->speed = (direction == "left") ? -1 : 1;  // direction indicator
            params->duration = speed_ms;
            
            xTaskCreateWithCaps(turn_task_func, "turn_task", 4096, params, 5, NULL, MALLOC_CAP_SPIRAM);
            
            ESP_LOGI(TAG_MCP, "Turn: dir=%s speed_ms=%d", direction.c_str(), speed_ms);
            return std::string("Robot đang quay " + direction + " (speed_ms=" + std::to_string(speed_ms) + ")");
        }
    );
    
    // Spin circle command (QUAY VÒNG TRÒN)
    mcp_server.AddTool(
        "self.robot.spin_circle",
        "Quay tại chỗ. speed: -100(trái)~100(phải). duration: ms (500-10000).",
        PropertyList({
            Property("speed", kPropertyTypeInteger),
            Property("duration", kPropertyTypeInteger),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            // Get default values from web UI settings
            int default_speed = 80;
            int default_duration = 2000;
            get_spin_timed_config(&default_speed, &default_duration);
            
            int speed = default_speed;
            int duration = default_duration;
            
            try { speed = properties["speed"].value<int>(); } catch(...) {}
            try { duration = properties["duration"].value<int>(); } catch(...) {}
            
            // Clamp speed to -100~100 (matching web UI /spin endpoint)
            if (speed < -100) speed = -100;
            if (speed > 100) speed = 100;
            
            if (duration < 500) duration = 500;
            if (duration > 10000) duration = 10000;
            
            spin_circle_task_params_t* params = (spin_circle_task_params_t*)malloc(sizeof(spin_circle_task_params_t));
            if (!params) return std::string("Lỗi bộ nhớ");
            params->speed = speed;
            params->duration = duration;
            
            xTaskCreateWithCaps(spin_circle_task_func, "spin_circle", 4096, params, 5, NULL, MALLOC_CAP_SPIRAM);
            
            std::string direction = (speed < 0) ? "trái" : (speed > 0) ? "phải" : "dừng";
            ESP_LOGI(TAG_MCP, "Spin circle: speed=%d dur=%dms", speed, duration);
            return std::string("Robot đang quay " + direction + " (tốc độ=" + std::to_string(speed) + ") trong " + std::to_string(duration) + "ms");
        }
    );
    
    // Mode command
    mcp_server.AddTool(
        "self.robot.mode",
        "Chuyển chế độ. mode: walk/roll.",
        PropertyList({
            Property("mode", kPropertyTypeString),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            std::string mode = "walk";
            try { mode = properties["mode"].value<std::string>(); } catch(...) {}
            
            if (mode == "roll") {
                ninja_set_roll();
                ESP_LOGI(TAG_MCP, "Mode: roll");
                return std::string("Robot chuyển sang chế độ lăn");
            } else {
                ninja_set_walk();
                ESP_LOGI(TAG_MCP, "Mode: walk");
                return std::string("Robot chuyển sang chế độ đi bộ");
            }
        }
    );
    
    // Play recorded action
    mcp_server.AddTool(
        "self.robot.play",
        "Phát động tác đã ghi. slot: 0-2.",
        PropertyList({
            Property("slot", kPropertyTypeInteger),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            int slot = 0;
            try { slot = properties["slot"].value<int>(); } catch(...) {}
            
            if (slot < 0) slot = 0;
            if (slot > 2) slot = 2;
            
            action_slot_t* actions = get_action_slot(slot);
            if (actions && actions->count > 0) {
                play_action(slot);
                ESP_LOGI(TAG_MCP, "Playing action slot %d (%d actions)", slot + 1, actions->count);
                return std::string("Đã phát " + std::to_string(actions->count) + " động tác từ slot " + std::to_string(slot + 1));
            } else {
                ESP_LOGW(TAG_MCP, "Action slot %d is empty", slot + 1);
                return std::string("Slot " + std::to_string(slot + 1) + " trống");
            }
        }
    );
    
    // Dance command
    mcp_server.AddTool(
        "self.robot.dance",
        "Nhảy múa kèm nhạc. duration: ms (mặc định 5000).",
        PropertyList({
            Property("duration", kPropertyTypeInteger),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            int duration = 5000;
            try { duration = properties["duration"].value<int>(); } catch(...) {}
            
            if (duration < 1000) duration = 1000;
            if (duration > 30000) duration = 30000;
            
            // Allocate params for the task
            dance_task_params_t* params = (dance_task_params_t*)malloc(sizeof(dance_task_params_t));
            if (!params) {
                return std::string("Lỗi: không đủ bộ nhớ");
            }
            params->duration = duration;
            
            // Create background task so LLM doesn't block
            BaseType_t ret = xTaskCreateWithCaps(dance_task_func, "dance_task", 4096, params, 5, NULL, MALLOC_CAP_SPIRAM);
            if (ret != pdPASS) {
                free(params);
                return std::string("Lỗi: không tạo được task nhảy");
            }
            
            ESP_LOGI(TAG_MCP, "Dance task created for %dms (non-blocking)", duration);
            return std::string("Robot đang nhảy " + std::to_string(duration) + "ms với nhạc 'em'. Tôi sẵn sàng nhận lệnh tiếp.");
        }
    );
    
    // Status command
    mcp_server.AddTool(
        "self.robot.status",
        "Lấy trạng thái robot.",
        PropertyList(),
        [](const PropertyList& properties) -> ReturnValue {
            (void)properties;
            
            robot_mode_t mode = get_robot_mode();
            const char* mode_str = (mode == MODE_WALK) ? "walk (đi bộ)" : "roll (lăn bánh)";
            
            std::string status = "Chế độ hiện tại: ";
            status += mode_str;
            status += ". Servo: 4 (LL,LF,RL,RF).";
            
            int total_actions = 0;
            for (int i = 0; i < 3; i++) {
                action_slot_t* slot = get_action_slot(i);
                if (slot) {
                    status += " Slot" + std::to_string(i+1) + ":" + std::to_string(slot->count);
                    total_actions += slot->count;
                }
            }
            
            return status;
        }
    );
    
    // LED color control
    mcp_server.AddTool(
        "self.robot.led.color",
        "Đặt màu LED. r,g,b: 0-255.",
        PropertyList({
            Property("r", kPropertyTypeInteger),
            Property("g", kPropertyTypeInteger),
            Property("b", kPropertyTypeInteger),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            int r = 255, g = 255, b = 255;
            
            try { r = properties["r"].value<int>(); } catch(...) {}
            try { g = properties["g"].value<int>(); } catch(...) {}
            try { b = properties["b"].value<int>(); } catch(...) {}
            
            if (r < 0) r = 0;
            if (r > 255) r = 255;
            if (g < 0) g = 0;
            if (g > 255) g = 255;
            if (b < 0) b = 0;
            if (b > 255) b = 255;
            
            ninja_led_set_color(r, g, b);
            ESP_LOGI(TAG_MCP, "LED color: R=%d G=%d B=%d", r, g, b);
            return std::string("Đã đặt LED màu RGB(" + std::to_string(r) + "," + std::to_string(g) + "," + std::to_string(b) + ")");
        }
    );
    
    // LED brightness control
    mcp_server.AddTool(
        "self.robot.led.brightness",
        "Độ sáng LED. brightness: 0-100.",
        PropertyList({
            Property("brightness", kPropertyTypeInteger),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            int brightness = 50;
            
            try { brightness = properties["brightness"].value<int>(); } catch(...) {}
            
            if (brightness < 0) brightness = 0;
            if (brightness > 100) brightness = 100;
            
            ninja_led_set_brightness(brightness);
            ESP_LOGI(TAG_MCP, "LED brightness: %d%%", brightness);
            return std::string("Đã đặt độ sáng LED " + std::to_string(brightness) + "%");
        }
    );
    
    // LED mode control
    mcp_server.AddTool(
        "self.robot.led.mode",
        "Hiệu ứng LED. mode: off/solid/rainbow/breathing/chase/blink/strobe/fade/comet/sparkle/theater/music.",
        PropertyList({
            Property("mode", kPropertyTypeString),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            std::string mode_str = "solid";
            try { mode_str = properties["mode"].value<std::string>(); } catch(...) {}
            
            led_mode_t mode = LED_MODE_SOLID;
            if (mode_str == "off") mode = LED_MODE_OFF;
            else if (mode_str == "solid") mode = LED_MODE_SOLID;
            else if (mode_str == "rainbow") mode = LED_MODE_RAINBOW;
            else if (mode_str == "breathing") mode = LED_MODE_BREATHING;
            else if (mode_str == "chase") mode = LED_MODE_CHASE;
            else if (mode_str == "blink") mode = LED_MODE_BLINK;
            else if (mode_str == "strobe") mode = LED_MODE_STROBE;
            else if (mode_str == "fade") mode = LED_MODE_FADE;
            else if (mode_str == "comet") mode = LED_MODE_COMET;
            else if (mode_str == "sparkle") mode = LED_MODE_SPARKLE;
            else if (mode_str == "theater") mode = LED_MODE_THEATER_CHASE;
            else if (mode_str == "music") mode = LED_MODE_MUSIC_REACTIVE;
            
            ninja_led_set_mode(mode);
            ESP_LOGI(TAG_MCP, "LED mode: %s", mode_str.c_str());
            return std::string("Đã đặt LED chế độ " + mode_str);
        }
    );
    
    // LED off
    mcp_server.AddTool(
        "self.robot.led.off",
        "Tắt LED.",
        PropertyList(),
        [](const PropertyList& properties) -> ReturnValue {
            (void)properties;
            ninja_led_off();
            ESP_LOGI(TAG_MCP, "LED off");
            return std::string("Đã tắt LED");
        }
    );
    
    // ==================== ALARM SCHEDULING ====================
    
    // Set alarm or schedule
    mcp_server.AddTool(
        "self.alarm.set",
        "Đặt báo thức. type: alarm/schedule. hour: 0-23. minute: 0-59. repeat: once/daily/weekday/weekend.",
        PropertyList({
            Property("type", kPropertyTypeString),
            Property("hour", kPropertyTypeInteger),
            Property("minute", kPropertyTypeInteger),
            Property("repeat", kPropertyTypeString, std::string("once")),
            Property("message", kPropertyTypeString, std::string("")),
            Property("music", kPropertyTypeString, std::string("")),
            Property("music_name", kPropertyTypeString, std::string(""))
        }),
        [](const PropertyList& properties) -> ReturnValue {
            std::string type = "schedule";
            int hour = 0;
            int minute = 0;
            std::string repeat = "once";
            std::string message = "";
            std::string music = "";
            std::string music_name = "";
            
            try { type = properties["type"].value<std::string>(); } catch(...) {}
            try { hour = properties["hour"].value<int>(); } catch(...) {}
            try { minute = properties["minute"].value<int>(); } catch(...) {}
            try { repeat = properties["repeat"].value<std::string>(); } catch(...) {}
            try { message = properties["message"].value<std::string>(); } catch(...) {}
            try { music = properties["music"].value<std::string>(); } catch(...) {}
            try { music_name = properties["music_name"].value<std::string>(); } catch(...) {}
            
            if (type != "alarm" && type != "schedule") {
                return std::string("Lỗi: type phải là 'alarm' hoặc 'schedule'");
            }
            
            int result = alarm_add_from_mcp(
                type.c_str(),
                hour,
                minute,
                repeat.c_str(),
                message.empty() ? nullptr : message.c_str(),
                music.empty() ? nullptr : music.c_str(),
                music_name.empty() ? nullptr : music_name.c_str()
            );
            
            if (result >= 0) {
                ESP_LOGI(TAG_MCP, "Alarm set: %s %02d:%02d %s", type.c_str(), hour, minute, repeat.c_str());
                char buf[128];
                snprintf(buf, sizeof(buf), "Đã đặt %s lúc %02d:%02d (%s)",
                         type == "alarm" ? "báo thức" : "lịch nhắc",
                         hour, minute, repeat.c_str());
                return std::string(buf);
            } else if (result == -2) {
                return std::string("Lỗi: giờ/phút không hợp lệ (0-23, 0-59)");
            } else if (result == -3) {
                return std::string("Lỗi: hệ thống bận");
            } else if (result == -4) {
                return std::string("Lỗi: đã đầy (tối đa 10 báo thức)");
            } else {
                return std::string("Lỗi: không thể đặt báo thức");
            }
        }
    );
    
    // Steps command — "đi N bước" maps to exactly N walk cycles (5 servo phases each)
    mcp_server.AddTool(
        "self.robot.steps",
        "Đi chính xác N bước. steps: 1-20. speed: -100~100 (mặc định 70). turn: -100~100.",
        PropertyList({
            Property("steps", kPropertyTypeInteger),
            Property("speed", kPropertyTypeInteger),
            Property("turn",  kPropertyTypeInteger),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            int steps = 1;
            int speed = 70;
            int turn  = 0;

            try { steps = properties["steps"].value<int>(); } catch(...) {}
            try { speed = properties["speed"].value<int>(); } catch(...) {}
            try { turn  = properties["turn"].value<int>();  } catch(...) {}

            if (steps < 1)  steps = 1;
            if (steps > 20) steps = 20;
            if (speed < -100) speed = -100;
            if (speed > 100)  speed = 100;
            if (turn < -100) turn = -100;
            if (turn > 100)  turn = 100;

            steps_task_params_t* params = (steps_task_params_t*)malloc(sizeof(steps_task_params_t));
            if (!params) return std::string("Lỗi bộ nhớ");
            params->steps = steps;
            params->speed = speed;
            params->turn  = turn;

            xTaskCreateWithCaps(steps_task_func, "steps_task", 4096, params, 5, NULL, MALLOC_CAP_SPIRAM);

            ESP_LOGI(TAG_MCP, "Steps: %d bước speed=%d turn=%d", steps, speed, turn);
            const char* dir_str = (speed >= 0) ? "tiến" : "lùi";
            return std::string("Robot đang ") + dir_str + " " + std::to_string(steps) + " bước (" + std::to_string(steps) + " chu trình 5-phase)";
        }
    );

    // Play dead command
    mcp_server.AddTool(
        "self.robot.play_dead",
        "Giả chết rồi về home.",
        PropertyList(),
        [](const PropertyList& properties) -> ReturnValue {
            (void)properties;
            
            // Use shared trigger_play_dead() from webserver.c
            // This prevents multiple play_dead tasks from running simultaneously
            trigger_play_dead();
            
            ESP_LOGI(TAG_MCP, "Play Dead triggered via MCP");
            return std::string("Robot đang giả chết! 😱 Shock → Lùi 2 bước → Lảo đảo lùi → Nghiêng phải → RL↓35° → Giữ 2s → Home 😶");
        }
    );

    // === QR Code / Control Page tools ===
    mcp_server.AddTool(
        "self.screen.show_qr",
        "Hiện mã QR trang điều khiển trên màn hình. duration: giây hiển thị (mặc định 30, 0=không tự tắt).",
        PropertyList({
            Property("duration", kPropertyTypeInteger),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            int duration_sec = 30;
            try { duration_sec = properties["duration"].value<int>(); } catch(...) {}
            if (duration_sec < 0) duration_sec = 0;
            if (duration_sec > 300) duration_sec = 300;

            // Get current IP
            esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            if (!netif) return std::string("Lỗi: Chưa kết nối WiFi");
            esp_netif_ip_info_t ip_info;
            if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK || ip_info.ip.addr == 0)
                return std::string("Lỗi: Chưa có địa chỉ IP");

            char url[64];
            snprintf(url, sizeof(url), "http://" IPSTR, IP2STR(&ip_info.ip));
            qrcode_display_show(url, duration_sec * 1000);

            ESP_LOGI(TAG_MCP, "QR code shown: %s, duration=%ds", url, duration_sec);
            return std::string("Đã hiện mã QR: ") + url + " (" + std::to_string(duration_sec) + "s)";
        }
    );

    mcp_server.AddTool(
        "self.screen.hide_qr",
        "Ẩn mã QR đang hiển thị trên màn hình.",
        PropertyList(),
        [](const PropertyList& properties) -> ReturnValue {
            (void)properties;
            qrcode_display_hide();
            ESP_LOGI(TAG_MCP, "QR code hidden via MCP");
            return std::string("Đã ẩn mã QR");
        }
    );

    ESP_LOGI(TAG_MCP, "Robot MCP tools registered (19 tools: 14 robot + 1 alarm + 1 play_dead + 1 home + 2 qr)");
}

#endif // ROBOT_MCP_CONTROLLER_H

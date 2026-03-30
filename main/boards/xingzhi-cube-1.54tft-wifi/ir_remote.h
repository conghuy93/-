/*
 * HX1838 IR Receiver for Robot Control
 * GPIO 21 - IR Receiver Data Pin
 * Protocol: NEC
 */

#ifndef IR_REMOTE_H
#define IR_REMOTE_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// GPIO pin for IR receiver
#define IR_RX_GPIO          21

// NEC IR protocol timing (in microseconds)
#define NEC_HEADER_HIGH_US  9000
#define NEC_HEADER_LOW_US   4500
#define NEC_BIT_ONE_US      1680
#define NEC_BIT_ZERO_US     560
#define NEC_BIT_MARGIN_US   200

// Common IR remote control codes (NEC protocol)
// These are typical codes from cheap IR remotes, adjust based on your remote
typedef enum {
    IR_CMD_UNKNOWN = 0x00,
    
    // Arrow keys for movement
    IR_CMD_UP       = 0x18,      // Forward
    IR_CMD_DOWN     = 0x52,      // Backward
    IR_CMD_LEFT     = 0x08,      // Turn left
    IR_CMD_RIGHT    = 0x5A,      // Turn right
    IR_CMD_OK       = 0x1C,      // Stop
    
    // Number keys for actions
    IR_CMD_0        = 0x19,
    IR_CMD_1        = 0x45,
    IR_CMD_2        = 0x46,
    IR_CMD_3        = 0x47,
    IR_CMD_4        = 0x44,
    IR_CMD_5        = 0x40,
    IR_CMD_6        = 0x43,
    IR_CMD_7        = 0x07,
    IR_CMD_8        = 0x15,
    IR_CMD_9        = 0x09,
    
    // Function keys
    IR_CMD_STAR     = 0x16,      // Mode switch
    IR_CMD_HASH     = 0x0D,      // Home position
    
    // Additional keys (if available)
    IR_CMD_POWER    = 0x45,
    IR_CMD_MUTE     = 0x47,
    IR_CMD_PLAY     = 0x43,
    IR_CMD_PAUSE    = 0x44,
    IR_CMD_PREV     = 0x40,
    IR_CMD_NEXT     = 0x09,
    IR_CMD_VOL_UP   = 0x46,
    IR_CMD_VOL_DOWN = 0x15,
    IR_CMD_EQ       = 0x07,
    IR_CMD_REPT     = 0x19,
    
} ir_command_t;

// IR receiver callback function type
typedef void (*ir_callback_t)(uint8_t address, uint8_t command);

// Initialize IR receiver on GPIO 21
void ir_remote_init(void);

// Set callback function for IR commands
void ir_remote_set_callback(ir_callback_t callback);

// Get last received command
uint8_t ir_remote_get_last_command(void);

// Get last received address
uint8_t ir_remote_get_last_address(void);

// Check if IR is receiving (for debugging)
bool ir_remote_is_active(void);

// Get IR log functions
int ir_remote_get_log_count(void);
void ir_remote_get_log_entry(int index, uint8_t *address, uint8_t *command, uint32_t *timestamp);
void ir_remote_clear_log(void);

#ifdef __cplusplus
}
#endif

#endif // IR_REMOTE_H

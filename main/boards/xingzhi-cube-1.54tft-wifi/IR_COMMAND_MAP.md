# IR Remote Control - Command Mapping

## 📡 HX1838 IR Receiver Configuration
- **GPIO Pin**: 21
- **Protocol**: NEC
- **Refresh Rate**: Real-time polling (500ms web UI update)

---

## 🎮 Remote Control Button Mapping

### 🕹️ Movement Controls

| Button | Code (Hex) | Code (Dec) | Action | Description |
|--------|------------|------------|--------|-------------|
| ↑ UP | 0x18 | 24 | **Robot tiến** | Move forward at full speed |
| ↓ DOWN | 0x52 | 82 | **Robot lùi** | Move backward at full speed |
| ← LEFT | 0x08 | 8 | **Rẽ trái** | Turn left at full speed |
| → RIGHT | 0x5A | 90 | **Rẽ phải** | Turn right at full speed |

### 🔄 Mode & Transform

| Button | Code (Hex) | Code (Dec) | Action | Description |
|--------|------------|------------|--------|-------------|
| OK | 0x1C | 28 | **Biến hình** | Toggle between Walk ↔️ Roll modes |
| ⭐ STAR | 0x16 | 22 | **Đánh thức** | Play activation sound + LED strobe |

### 🎵 Music & Audio Controls

| Button | Code (Hex) | Code (Dec) | Action | Description |
|--------|------------|------------|--------|-------------|
| # HASH | 0x0D | 13 | **Bật nhạc SD** | Play music from SD card (`/sdcard/music/`) |
| 0 | 0x19 | 25 | **Bật radio** | Start playing radio (station 0) |
| 7 | 0x07 | 7 | **Bài trước** | Previous song (SD playlist) |
| 8 | 0x15 | 21 | **Dừng nhạc** | Stop all music (SD + Radio) + Stop movement |
| 9 | 0x09 | 9 | **Bài sau** | Next song (SD playlist) |

### 💡 LED Controls

| Button | Code (Hex) | Code (Dec) | Action | Description |
|--------|------------|------------|--------|-------------|
| 1 | 0x45 | 69 | **Đổi màu LED** | Cycle through LED modes & colors |

**LED Mode Cycling Order:**
1. 🔴 Solid Red
2. 🌈 Rainbow
3. 💚 Breathing Green
4. 🔵 Chase Blue
5. 💛 Blink Yellow
6. ⚪ Strobe White
7. 💜 Fade Magenta
8. 🔷 Comet Cyan
9. ✨ Sparkle (random)
10. 🎭 Theater Chase
11. 🎵 Music Reactive

### 🔢 Reserved Keys

| Button | Code (Hex) | Code (Dec) | Status |
|--------|------------|------------|--------|
| 2 | 0x46 | 70 | Not assigned |
| 3 | 0x47 | 71 | Not assigned |
| 4 | 0x44 | 68 | Not assigned |
| 5 | 0x40 | 64 | Not assigned |
| 6 | 0x43 | 67 | Not assigned |

---

## 📝 Implementation Details

### Movement Control
- **Joystick emulation**: IR commands set `control_state.j_x` and `control_state.j_y`
- **Full speed**: Movement commands use ±100 values
- **Auto-stop**: Pressing button 8 stops all movement and music

### Mode System
- **Walk Mode**: Standard walking gait
- **Roll Mode**: Rolling movement
- **Toggle**: OK button switches between modes

### Music Playback
- **SD Card Priority**: HASH key searches `/sdcard/music/` first, then `/sdcard/`
- **Radio**: Starts with station 0 from pre-configured list
- **Previous/Next**: Navigate through SD playlist
- **Stop All**: Button 8 stops both SD and Radio players

### LED Effects
- **Mode Cycling**: Button 1 cycles through 11 different LED effects
- **Auto-color**: Each mode has a pre-assigned color
- **Wake Animation**: STAR button triggers strobe effect

### Audio Feedback
- **Wake Sound**: Plays `ASSET_ACTIVATION_OGG` when STAR pressed
- **Error Alert**: Plays `ASSET_ERR_PIN_OGG` if SD card not found

---

## 🔧 Technical Notes

### Serial Monitor Output Examples
```
I (12345) robot_ctrl: 🎮 IR Command: addr=0x00 cmd=0x18
I (12346) robot_ctrl: ⬆️ IR: Move Forward
```

```
I (23456) robot_ctrl: 🎮 IR Command: addr=0x00 cmd=0x45
I (23457) robot_ctrl: 💡 IR: Change LED Mode
I (23458) robot_ctrl: LED: Rainbow
```

### Web UI
- Access IR Remote tab (Tab 8) to see real-time log
- Status panel shows:
  - 🔌 GPIO: 21
  - 📻 Protocol: NEC
  - 📊 Count: Number of commands received
  - 🟢/🔴 Status indicator

### Error Handling
- Unknown commands are logged but ignored
- SD card errors play error sound
- Missing radio stations log warning

---

## 🛠️ Customization

To change command codes, edit `ir_remote.h`:
```c
typedef enum {
    IR_CMD_UP = 0x18,
    IR_CMD_DOWN = 0x52,
    // ... etc
} ir_command_t;
```

To modify actions, edit `robot_control.c` function `ir_command_handler()`.

---

**Last Updated**: 2026-02-21  
**Version**: 1.0  
**Compatible with**: ESP32-S3, HX1838 IR Receiver

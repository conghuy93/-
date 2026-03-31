# Tường trình: Khắc phục SRAM nội thấp và lỗi no-input sau wake word

**Ngày:** 31/03/2026  
**Board:** xingzhi-cube-1.54tft-wifi (ESP32-S3)  
**ESP-IDF:** v5.5.2

---

## 1. Triệu chứng

- Log hiển thị `minimal sram: 451` — SRAM nội còn lại cực kỳ thấp (chỉ 451 bytes)
- Lỗi `EspUdp: Send failed: ret=-1, errno=12` (errno 12 = ENOMEM — không đủ bộ nhớ để gửi UDP)
- Sau khi thiết bị nhận wake word và hoàn thành lượt hội thoại đầu tiên, thiết bị **không nhận được audio input** nữa (trạng thái dừng ở `speaking -> listening` không chuyển tiếp)
- Crash với assert: `esp_task_stack_is_sane_cache_disabled()` trong `cache_utils.c:127`

---

## 2. Nguyên nhân gốc rễ

### 2.1 Nhiều task FreeRTOS dùng stack từ SRAM nội

ESP32-S3 có SRAM nội giới hạn (~512KB tổng, chia sẻ với heap, stack, .bss, .data). Nhiều `xTaskCreate()` mặc định cấp phát stack từ SRAM nội:

| Task | File | Stack (bytes) |
|------|------|--------------|
| `robot_task` | `xingzhi-cube-1.54tft-wifi.cc` | 8192 |
| `web_start` | `xingzhi-cube-1.54tft-wifi.cc` | 4096 |
| `friend_action` | `xingzhi-cube-1.54tft-wifi.cc` | 3072 |
| `music_delay` | `xingzhi-cube-1.54tft-wifi.cc` | 2048 |
| `minitv_next` | `minitv_player.cc` | 4096 |
| `friend_hb` (×3 lần gọi) | `friend_service.cc` | 2048 |
| `friend_auto` (×2 lần gọi) | `friend_service.cc` | 2048 |
| `friend_act` (×2 lần gọi) | `friend_service.cc` | 2048 |
| `audio_detection` | `afe_wake_word.cc` | 6144 (sai, upstream là 4096) |

**Tổng:** ~31KB SRAM nội bị chiếm bởi các task stack không cần thiết phải ở SRAM nội.

### 2.2 Lỗi no-input là hậu quả của SRAM cạn

Khi SRAM nội còn 451 bytes, các cấp phát nhỏ tiếp theo (socket buffer, ringbuffer nội bộ AFE, v.v.) thất bại → audio pipeline bị phá vỡ → thiết bị không nhận được audio input sau lượt đầu tiên.

### 2.3 Crash `esp_task_stack_is_sane_cache_disabled()`

Sau khi di chuyển task `web_start` sang PSRAM stack, task này gọi `StartRobotWebserver()` → `alarm_init()` → `nvs_get_blob()` → `esp_flash_read()`. Khi SPI flash đọc dữ liệu, ESP-IDF **tắt cache** để đảm bảo tính nhất quán. Vì stack của task đang nằm trong PSRAM (truy cập qua cache), khi cache bị tắt, stack trở nên không thể truy cập → assertion fail ngay lập tức.

**Quy tắc quan trọng của ESP-IDF:**  
> Bất kỳ task nào có thể thực hiện thao tác NVS/SPI flash trong call stack của nó **KHÔNG ĐƯỢC** dùng PSRAM stack.

---

## 3. Giải pháp

### 3.1 Chuyển các task an toàn sang PSRAM stack

Dùng `xTaskCreateWithCaps(..., MALLOC_CAP_SPIRAM)` thay cho `xTaskCreate()` với các task **không làm NVS/SPI flash**:

```c
// Trước:
xTaskCreate(MyTask, "my_task", 4096, arg, 3, &handle);

// Sau:
xTaskCreateWithCaps(MyTask, "my_task", 4096, arg, 3, &handle, MALLOC_CAP_SPIRAM);
```

Các task được di chuyển sang PSRAM:

| Task | File | Stack | Lý do an toàn |
|------|------|-------|---------------|
| `robot_task` | `xingzhi-cube-1.54tft-wifi.cc` | 8192 | Chỉ điều khiển servo/joystick, không NVS |
| `friend_action` | `xingzhi-cube-1.54tft-wifi.cc` | 3072 | Chỉ gọi servo function, không NVS |
| `music_delay` | `xingzhi-cube-1.54tft-wifi.cc` | 2048 | Chỉ delay rồi gọi Mp3Player::Next() |
| `minitv_next` | `minitv_player.cc` | 4096 | Quản lý playlist trong RAM |
| `friend_hb` | `friend_service.cc` | 2048 | Chỉ gửi ESP-NOW heartbeat |
| `friend_auto` | `friend_service.cc` | 2048 | Chỉ gửi ESP-NOW message |
| `friend_act` | `friend_service.cc` | 2048 | Chỉ gửi ESP-NOW action |

### 3.2 Giữ `web_start` ở SRAM nội

Task `web_start` gọi `StartRobotWebserver()` → `alarm_init()` → NVS reads → SPI flash. Phải giữ ở SRAM nội:

```c
// Giữ nguyên xTaskCreate (KHÔNG dùng WithCaps):
xTaskCreate([](void* arg) {
    // ... StartRobotWebserver() → NVS reads → SPI flash
}, "web_start", 4096, this, 1, nullptr);
```

### 3.3 Sửa `audio_detection` task size

Task `audio_detection` trong `afe_wake_word.cc` bị cấu hình sai là 6144 bytes thay vì 4096 như upstream:

```c
// Trước:
xTaskCreate(AudioDetectionTask, "audio_detection", 6144, ...);

// Sau (đúng theo upstream):
xTaskCreate(AudioDetectionTask, "audio_detection", 4096, ...);
```

### 3.4 Dùng `vTaskDeleteWithCaps` cho PSRAM tasks

Các task được tạo bằng `xTaskCreateWithCaps` phải dùng `vTaskDeleteWithCaps` để giải phóng PSRAM stack đúng cách:

```c
// Self-delete trong task body:
vTaskDeleteWithCaps(nullptr);  // thay vì vTaskDelete(nullptr)

// Delete từ ngoài:
vTaskDeleteWithCaps(task_handle);  // thay vì vTaskDelete(task_handle)
```

---

## 4. Kết quả

| Chỉ số | Trước | Sau |
|--------|-------|-----|
| Minimal SRAM | 451 bytes | ~24,000+ bytes |
| `EspUdp ENOMEM` | Xảy ra thường xuyên | Không còn |
| Audio input sau wake | Bị mất sau lượt đầu | Hoạt động bình thường |
| Crash `cache_disabled` | Xảy ra (web_start) | Đã sửa |

**PSRAM stack tiết kiệm được:** ~23KB SRAM nội (web_start giữ nguyên nên -4KB so với tổng 27KB)

---

## 5. Nguyên tắc áp dụng cho tương lai

1. **Mọi task mới đều nên dùng PSRAM stack** (`xTaskCreateWithCaps(..., MALLOC_CAP_SPIRAM)`) trừ khi:
   - Task gọi NVS (`nvs_get_*`, `nvs_set_*`)
   - Task gọi SPI flash trực tiếp (`esp_flash_read`, `esp_partition_read`)
   - Task gọi `webserver_start` hoặc tương đương khởi tạo có NVS
   - Task xử lý interrupt hoặc cần latency cực thấp

2. **Luôn dùng `vTaskDeleteWithCaps`** khi xóa task được tạo bằng `xTaskCreateWithCaps`.

3. **Stack size của task** nên khớp với upstream reference — kiểm tra lại nếu thấy giá trị bất thường.

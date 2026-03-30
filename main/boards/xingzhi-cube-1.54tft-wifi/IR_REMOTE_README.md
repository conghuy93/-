# Hướng Dẫn Điều Khiển Robot Bằng IR Remote (HX1838)

## Tổng Quan
Code mẫu đã được thêm vào để điều khiển robot bằng remote IR (HX1838 IR receiver) thông qua GPIO 21.

## Hardware

### Kết Nối
- **IR Receiver HX1838**:
  - VCC → 3.3V hoặc 5V
  - GND → GND
  - DATA → GPIO 21 (ESP32-S3)

### Thông Số
- Giao thức: NEC IR Protocol
- GPIO: 21 (có thể thay đổi trong `ir_remote.h`)
- Khoảng cách hoạt động: ~8m (tùy remote)

## Files Đã Thêm

1. **ir_remote.h** - Header file với các định nghĩa lệnh IR
2. **ir_remote.c** - Implementation sử dụng RMT peripheral của ESP-IDF
3. **robot_control.c** - Đã tích hợp IR receiver và callback handler

## Lệnh Điều Khiển

### Di Chuyển Cơ Bản
- **UP (↑)**: Di chuyển tiến
- **DOWN (↓)**: Di chuyển lùi
- **LEFT (←)**: Rẽ trái
- **RIGHT (→)**: Rẽ phải
- **OK**: Dừng lại

### Chế Độ
- **1**: Chế độ Walk (đi bộ)
- **2**: Chế độ Roll (lăn)
- **STAR (*)**: Chuyển đổi giữa Walk và Roll

### Kiểm Tra
- **3**: Test left foot (chân trái)
- **4**: Test right foot (chân phải)
- **5**: Test both feet (cả hai chân)
- **6**: Stop test (dừng test)

### Động Tác
- **7**: Left leg rhythm (nhịp chân trái)
- **8**: Right leg rhythm (nhịp chân phải)
- **9**: Combo dance 1
- **0**: Combo dance 2
- **HASH (#)**: Home position (về vị trí ban đầu)

## Tùy Chỉnh Mã IR

Mỗi remote IR có mã riêng. Để tùy chỉnh:

1. Mở file `ir_remote.h`
2. Tìm enum `ir_command_t`
3. Thay đổi các giá trị hex (ví dụ: `IR_CMD_UP = 0x18`) theo remote của bạn

### Cách Tìm Mã IR Của Remote

Trong log ESP32 (qua UART), bạn sẽ thấy:
```
I (12345) ir_remote: NEC: addr=0x00 cmd=0x18
```

- `addr`: địa chỉ remote (thường cố định)
- `cmd`: mã lệnh nút bấm (thay đổi tùy nút)

## Ví Dụ Sử Dụng

### Khởi Tạo
IR receiver tự động được khởi tạo trong `robot_control_init()`:
```c
ir_remote_init();
ir_remote_set_callback(ir_command_handler);
```

### Thêm Lệnh Mới
Trong `robot_control.c`, tìm function `ir_command_handler()` và thêm case mới:

```c
case IR_CMD_POWER:  // Ví dụ thêm nút POWER
    ESP_LOGI(TAG, "IR: Power Button");
    // Thêm code xử lý ở đây
    break;
```

## Debugging

### Kiểm Tra Tín Hiệu IR
1. Mở serial monitor: `idf.py monitor`
2. Bấm nút trên remote
3. Xem log: `I (xxx) ir_remote: NEC: addr=0xXX cmd=0xXX`

### Lỗi Thường Gặp

**Không nhận được tín hiệu**:
- Kiểm tra kết nối GPIO 21
- Kiểm tra nguồn cấp cho IR receiver
- Thử bấm remote gần hơn (< 2m đầu tiên)

**Nhận sai mã**:
- Update lại mã trong `ir_remote.h` theo log
- Một số remote gửi repeat code, có thể bỏ qua

**RMT error**:
- ESP32 có số lượng RMT channel giới hạn
- Kiểm tra xem có peripheral nào khác dùng RMT không

## Build Project

```bash
# Clean và rebuild
idf.py fullclean
idf.py build

# Flash lên board
idf.py flash monitor
```

## Lưu Ý

1. **RMT Peripheral**: IR receiver dùng RMT (Remote Control Peripheral) của ESP32
2. **Task Priority**: IR receiver task chạy với priority 5
3. **Memory**: Callback handler chạy trong FreeRTOS task context
4. **Response Time**: Thời gian phản hồi < 50ms

## Tích Hợp Với Web UI

Để thêm điều khiển IR vào web UI, edit `webserver.c`:

```c
// Thêm REST endpoint
static esp_err_t ir_control_handler(httpd_req_t *req) {
    // Lấy lệnh từ web → gọi hàm robot tương ứng
}
```

## Tham Khảo

- **NEC Protocol**: https://techdocs.altium.com/display/FPGA/NEC+Infrared+Transmission+Protocol
- **ESP-IDF RMT**: https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-reference/peripherals/rmt.html
- **HX1838 Datasheet**: Tìm trên Google "HX1838 datasheet"

## License
Mã nguồn này dựa trên ESP-IDF examples và được phát hành theo MIT License.

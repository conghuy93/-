# Stream Music Player — Hướng dẫn tối ưu hóa cho AI

> **Dành cho:** AI assistant được yêu cầu tối ưu/sửa lỗi module stream nhạc.  
> **File chính:** `main/boards/xingzhi-cube-1.54tft-wifi/stream_player.cc` và `stream_player.h`  
> **Platform:** ESP32-S3 (FreeRTOS, ESP-IDF 5.x)

---

## 1. Kiến trúc tổng quan

```
[Music Server HTTP]
        │
        ▼
 ┌─────────────────────────────────────────────────────────────────┐
 │  download_task  (Core 0, Priority 4, INTERNAL SRAM stack 8KB)  │
 │  DownloadLoop():                                                │
 │   esp_http_client_read() ──→ RingWrite() ──→ ring_buffer[]     │
 └──────────────────────────────────┬──────────────────────────────┘
                                    │ Lock-free SPSC ring buffer
                                    │ 256KB PSRAM, atomic<size_t>
 ┌──────────────────────────────────▼──────────────────────────────┐
 │  stream_task (decode)   (Core 1, Priority 6, PSRAM stack 32KB) │
 │  StreamAndDecode():                                             │
 │   RingRead() → minimp3 → stereo-to-mono → esp_ae_rate_cvt      │
 │            → output_buffer → AudioCodec::OutputData() (I2S)    │
 └─────────────────────────────────────────────────────────────────┘
```

### Luồng dữ liệu

1. `SearchAndPlay(song_name)` → `FetchSongInfo()` (HTTP GET `/stream_pcm?song=…`) → parse JSON lấy `audio_url`, `lyric_url`  
2. `FetchLyrics()` (HTTP GET lyric URL) → parse LRC format  
3. Tạo 2 task:  
   - **download_task**: tải MP3 từ HTTP → ghi vào ring buffer  
   - **stream_task (decode)**: đọc ring buffer → giải mã MP3 → resample → I2S  

---

## 2. Các hằng số quan trọng

| Hằng số | Giá trị | Ý nghĩa |
|---|---|---|
| `RING_BUFFER_SIZE` | 256 × 1024 = 262144 byte | **Phải là lũy thừa của 2** (dùng bitmask modulo) |
| `RING_BUFFER_MASK` | `RING_BUFFER_SIZE - 1` | Bitmask thay thế `% RING_BUFFER_SIZE` |
| `MIN_BUFFER_BEFORE_PLAY` | 64 × 1024 = 65536 byte | Pre-buffer trước khi giải mã |
| `INPUT_BUF_SIZE` | 8 × 1024 = 8192 byte | Buffer cục bộ trong decode loop |
| Download task stack | 8192 byte | **INTERNAL SRAM** — KHÔNG được dùng PSRAM |
| Decode task stack | 32768 byte | PSRAM (minimp3 + resampler cần ~20KB) |
| Download task priority | 4 | Thấp hơn decode |
| Decode task priority | 6 | Cao hơn download |
| Output threshold | `target_sr * 7 / 100` | ~70ms audio mỗi lần flush I2S |

---

## 3. Quy tắc cốt lõi — KHÔNG ĐƯỢC VI PHẠM

### ❌ RULE 1: Download task PHẢI dùng INTERNAL SRAM stack

```cpp
// ✅ ĐÚNG
xTaskCreatePinnedToCore(DownloadTask, "stream_dl", 8192, this, 4, &download_task_, 0);

// ❌ SAI — gây WiFi MMU cache error trên Core 0
StackType_t* stack = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM); // KHÔNG làm thế này
xTaskCreateStaticPinnedToCore(DownloadTask, "stream_dl", 8192, this, 4, stack, tcb, 0);
```

**Lý do:** Core 0 là core của WiFi stack. PSRAM trên ESP32-S3 có cache MMU riêng. Khi WiFi interrupt xảy ra trên Core 0 và stack nằm trong PSRAM (bên ngoài cache), sẽ gây crash hoặc data corruption không deterministic.

### ❌ RULE 2: Ring buffer PHẢI là lũy thừa của 2

```cpp
// ✅ ĐÚNG — dùng bitmask
ring_write_pos_.store((w + to_write) & RING_BUFFER_MASK, std::memory_order_release);

// ❌ SAI — dùng modulo thông thường sẽ chậm và sai nếu size không phải power of 2
ring_write_pos_ = (w + to_write) % RING_BUFFER_SIZE;
```

### ❌ RULE 3: Tasks phải set atomic exit flag TRƯỚC khi gọi `vTaskDelete`

```cpp
// ✅ ĐÚNG — tránh race condition với Stop()
player->download_task_exited_.store(true, std::memory_order_release); // TRƯỚC
vTaskDelete(nullptr);                                                  // SAU

// ❌ SAI — Stop() có thể check flag trước khi nó được set
vTaskDelete(nullptr);
player->download_task_exited_.store(true);
```

**Lý do:** `Stop()` đợi flag này với timeout. Nếu task bị xóa trước khi set flag, `Stop()` sẽ timeout rồi gọi `vTaskDelete(handle)` trên một task đã bị xóa → undefined behavior.

### ❌ RULE 4: KHÔNG dùng mutex trong Ring Buffer ops

Ring buffer dùng **SPSC lock-free** (Single Producer Single Consumer). Chỉ có 1 writer (download task) và 1 reader (decode task). Việc thêm mutex sẽ phá vỡ tính lock-free và có thể gây deadlock.

```cpp
// ✅ ĐÚNG — lock-free SPSC
size_t w = ring_write_pos_.load(std::memory_order_relaxed);   // producer relaxed
size_t r = ring_read_pos_.load(std::memory_order_acquire);    // acquire để đọc consumer

// ❌ SAI
xSemaphoreTake(ring_mutex_, portMAX_DELAY);
RingWrite(...);
xSemaphoreGive(ring_mutex_);
```

---

## 4. Cơ chế dừng (Stop) an toàn

`Stop()` thực hiện 3 bước theo thứ tự:

```
1. stop_requested_ = true
2. Đóng HTTP connection ngay lập tức (qua http_mutex_)
   → download_task thoát nhanh thay vì chờ HTTP timeout 15s
3. Đợi download_task_exited_ == true (timeout 3s, rồi force delete)
4. Đợi stream_task_exited_ == true (timeout 3s, rồi force delete)
5. Free: PSRAM stacks, ring buffer, resampler
```

**Lưu ý:** `active_http_` được bảo vệ bởi `http_mutex_` (FreeRTOS semaphore) vì nó truy cập từ cả 2 task. **Không dùng `std::mutex`** với PSRAM stack vì `std::mutex` dùng TLS (Thread Local Storage) có thể không hoạt động đúng với FreeRTOS tasks trên PSRAM.

---

## 5. Luồng giải mã MP3 (StreamAndDecode)

```
while (!stop_requested_):

  [1] Fill input_buf từ ring buffer (8KB local buffer, memmove khi hết)
      → nếu buffer rỗng và download_done_: thoát loop

  [2] mp3dec_decode_frame(mp3d, input_buf, bytes_left, pcm, &info)
      → info.frame_bytes: số byte đã tiêu thụ (luôn advance dù samples=0)
      → samples: số PCM samples decoded (0 = frame không hợp lệ, skip 1 byte)

  [3] Nếu samples > 0:
      a. Stereo → Mono: average left+right channels
      b. Resample: nếu info.hz != target_sr → esp_ae_rate_cvt_process()
         - Tạo resampler lần đầu hoặc khi sample rate thay đổi
         - esp_ae_rate_cvt_get_max_out_sample_num() để tính output buffer size
      c. Append sang output_buffer (std::vector<int16_t>)
      d. Update play_time_ms_ để lyrics sync
      e. Nếu output_buffer >= threshold (70ms): OutputData() → I2S

  [4] taskYIELD() — tránh watchdog timeout
```

---

## 6. Resampler (esp_ae_rate_cvt)

```cpp
// Cấu hình
esp_ae_rate_cvt_cfg_t cfg = {
    .src_rate  = (uint32_t)info.hz,      // Lấy từ MP3 frame header
    .dest_rate = (uint32_t)target_sr,    // codec_->output_sample_rate()
    .channel   = 1,                      // Mono sau khi down-mix
    .bits_per_sample = ESP_AE_BIT16,
    .complexity = 2,                     // 1=thấp, 2=trung bình, 5=cao
    .perf_type  = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,  // Ưu tiên tốc độ
};
esp_ae_rate_cvt_open(&cfg, &resampler_);
```

**Quan trọng:** Channels phải là `1` (mono) vì stereo-to-mono đã được thực hiện trước đó. Nếu truyền stereo data vào resampler 1-channel sẽ gây output sai.

---

## 7. Tính toán thời gian phát (play_time_ms_)

```cpp
// Sau khi resample, số sample thực tế ở target_sr:
int frame_samples = (info.hz != target_sr && info.hz > 0) ? 
                    (int)(samples / ((float)info.hz / target_sr)) : samples;
play_time_ms_ += (int64_t)frame_samples * 1000 / target_sr;
```

Dùng để sync lyrics: `UpdateCurrentLyric()` binary-search trong `lyrics_[]` theo `play_time_ms_`.

---

## 8. Quản lý bộ nhớ

| Vùng nhớ | Loại | Ghi chú |
|---|---|---|
| `ring_buffer_` | PSRAM → fallback internal | 256KB, alloc khi SearchAndPlay, free khi Stop |
| `mp3d` (mp3dec_t) | PSRAM → fallback internal | ~68KB struct |
| `pcm` buffer | PSRAM → fallback internal | MINIMP3_MAX_SAMPLES_PER_FRAME × 2 = 2304 × 2 = 4608 bytes |
| `input_buf` | PSRAM → fallback internal | 8KB |
| Decode task TCB | **INTERNAL** | `heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL)` |
| Decode task stack | PSRAM | 32KB |
| Download task stack | **INTERNAL** (tự động khi dùng `xTaskCreatePinnedToCore`) | 8KB |

**Pattern fallback:**
```cpp
ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
if (!ptr) ptr = malloc(size);  // Fallback nếu PSRAM đầy
```

---

## 9. Server API

### Tìm kiếm bài hát
```
GET {server_url}/stream_pcm?song={encoded}&artist={encoded}

Response JSON:
{
  "title": "Tên bài hát",
  "artist": "Tên nghệ sĩ",
  "thumbnail": "https://...",   // Có thể rỗng
  "audio_url": "/audio/...",    // Relative hoặc absolute URL
  "lyric_url": "/lyric/..."     // Có thể rỗng
}
```

### URL Encoding
- Dùng `url_decode()` trước để normalize input (input có thể đã encoded từ web UI)
- Dùng `url_encode()` sau khi decode để encode lại an toàn
- `' '` → `'+'` (không dùng `%20`)

### Server URL
- Lưu/đọc từ NVS namespace `"music"`, key `"server_url"`
- Strip trailing slash khi lưu để tránh double-slash trong URLs

---

## 10. Xử lý ảnh thumbnail

| Loại ảnh | Hành vi |
|---|---|
| JPEG Baseline (`FF D8 ... FF C0`) | ✅ Hỗ trợ, trả về data |
| JPEG Progressive (`FF C2`) | ⚠️ Detect + warn, vẫn trả về (software decoder tự xử lý) |
| WebP (`RIFF....WEBP`) | ❌ Reject ngay tại Content-Type check |
| Khác (PNG, GIF...) | ❌ Reject vì không có magic bytes `FF D8` |

**Giới hạn:** Max 500KB per thumbnail. Alloc PSRAM trước, fallback internal.

---

## 11. Các lỗi thường gặp và cách sửa

### Lỗi: Âm thanh bị giật/đứt đoạn
**Nguyên nhân có thể:**
1. Ring buffer không đủ lớn → download không kịp decode
2. Output threshold quá nhỏ → flush I2S quá thường xuyên
3. Decode task priority thấp hơn download task → decode không kịp

**Cách kiểm tra:**
- Log `RingAvailable()` trong decode loop — nếu thường xuyên < 4KB là download chậm
- Tăng `MIN_BUFFER_BEFORE_PLAY` từ 64KB lên 96KB nếu kết nối chập chờn
- Đảm bảo decode priority (6) > download priority (4)

### Lỗi: Crash `Guru Meditation Error: Core 0 LoadProhibited` khi stream
**Nguyên nhân:** Download task stack nằm trong PSRAM trên Core 0 (WiFi core).  
**Sửa:** Dùng `xTaskCreatePinnedToCore` (stack tự động INTERNAL), không dùng `xTaskCreateStaticPinnedToCore` với PSRAM stack cho Core 0.

### Lỗi: `Assertion failed: mutex != NULL` hoặc deadlock trong Stop()
**Nguyên nhân:** Đã gọi `Stop()` khi chưa khởi tạo, hoặc `mutex_` / `http_mutex_` bị NULL.  
**Sửa:** Kiểm tra `if (!stream_task_ && !download_task_) return;` ở đầu `Stop()`.

### Lỗi: Bài hát tìm thấy nhưng không phát được
**Kiểm tra thứ tự:**
1. `FetchSongInfo` → log JSON response, kiểm tra `audio_url` có hợp lệ không
2. HTTP status code của audio URL (phải là 200 hoặc 206)
3. Ring buffer có được alloc thành công không
4. Resampler có tạo thành công không (check log `"Created resampler"`)

### Lỗi: Lyrics không sync
**Nguyên nhân:** `play_time_ms_` tính sai vì dùng `samples` thay vì `frame_samples` sau resample.  
**Sửa:** Đảm bảo dùng đúng công thức:
```cpp
int frame_samples = (info.hz != target_sr && info.hz > 0)
                  ? (int)(samples / ((float)info.hz / target_sr))
                  : samples;
play_time_ms_ += (int64_t)frame_samples * 1000 / target_sr;
```

### Lỗi: Stop() tốn quá nhiều thời gian (3+ giây)
**Nguyên nhân:** Download task không thoát nhanh vì HTTP read đang block.  
**Sửa:** Đảm bảo `active_http_` được close ngay trong `Stop()` trước khi đợi task:
```cpp
xSemaphoreTake(http_mutex_, portMAX_DELAY);
if (active_http_) {
    esp_http_client_close(active_http_);
    esp_http_client_cleanup(active_http_);
    active_http_ = nullptr;
}
xSemaphoreGive(http_mutex_);
```

---

## 12. Hướng dẫn tối ưu hóa tiếp theo

### Tối ưu latency khi bắt đầu phát
Hiện tại: đợi 64KB trước khi decode. Có thể giảm xuống 32KB nếu bitrate thấp (128kbps):
```cpp
// 128kbps ≈ 16KB/s → 32KB = ~2 giây buffer = đủ an toàn
static const size_t MIN_BUFFER_BEFORE_PLAY = 32 * 1024;
```

### Tối ưu memory cho output_buffer
`output_buffer` hiện dùng `std::vector` với `reserve(8192)` → mỗi frame push_back. Có thể thay bằng circular buffer pre-allocated để tránh heap alloc trong decode loop.

### Tối ưu stereo-to-mono
Hiện tại dùng `std::vector<int16_t> mono_pcm` → alloc trong loop. Tốt hơn là dùng static buffer:
```cpp
static int16_t mono_pcm_buf[MINIMP3_MAX_SAMPLES_PER_FRAME];
// In-place down-mix không cần alloc
```

### Tăng độ ổn định khi mạng chập chờn
Thêm retry logic trong DownloadLoop khi `read_len < 0`:
```cpp
} else {
    // Hiện tại: break ngay khi lỗi
    // Tốt hơn: retry nếu đã buffered đủ data
    if (RingAvailable() > MIN_BUFFER_BEFORE_PLAY * 2) {
        // Reconnect với Range header từ total_downloaded_
        // "Range: bytes={total_downloaded_}-"
    }
}
```

---

## 13. Checklist trước khi commit thay đổi

- [ ] Download task stack là INTERNAL SRAM (không PSRAM)
- [ ] `RING_BUFFER_SIZE` vẫn là lũy thừa của 2
- [ ] `RING_BUFFER_MASK = RING_BUFFER_SIZE - 1` được cập nhật đồng bộ
- [ ] Atomic exit flags set TRƯỚC `vTaskDelete`
- [ ] `http_mutex_` dùng `SemaphoreHandle_t` (FreeRTOS), không phải `std::mutex`
- [ ] Resampler channel = 1 (mono, sau stereo-to-mono)
- [ ] `play_time_ms_` dùng `frame_samples` (sau resample), không phải `samples` gốc
- [ ] Tất cả malloc có fallback: `PSRAM → internal → error`
- [ ] `Stop()` reset `stop_requested_ = false` ở cuối (cho lần Search tiếp theo)

---

## 14. File liên quan

| File | Vai trò |
|---|---|
| `stream_player.cc` | Implementation chính |
| `stream_player.h` | Class definition, C interface |
| `stream_player_c.h` | C wrapper header (cho webserver.c) |
| `minimp3.h` | Header-only MP3 decoder (minimp3 library) |
| `webserver.c` | Gọi `StreamPlayer_*` C API qua HTTP endpoints |
| `robot_mcp_controller.h` | MCP tools: `play_music`, `stop_music` gọi StreamPlayer |
| `xingzhi-cube-1.54tft-wifi.cc` | Board init, tạo `StreamPlayer_Init()` |
| `mcp_server.cc` | MCP server, kết nối AI với hardware |

---

*Tài liệu này được tạo từ phân tích source code thực tế ngày 27/02/2026.*

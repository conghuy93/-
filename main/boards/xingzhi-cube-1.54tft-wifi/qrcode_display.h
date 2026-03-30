#ifndef QRCODE_DISPLAY_H
#define QRCODE_DISPLAY_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Show a QR code on the LVGL display for the given URL.
 * The QR code will auto-dismiss after `duration_ms` milliseconds.
 * Must be called from a context where LVGL port is available.
 *
 * @param url         The URL to encode (e.g., "http://192.168.1.100")
 * @param duration_ms How long to show the QR code (0 = no auto-dismiss)
 */
void qrcode_display_show(const char* url, int duration_ms);

/**
 * Hide the QR code overlay if visible.
 */
void qrcode_display_hide(void);

#ifdef __cplusplus
}
#endif

#endif // QRCODE_DISPLAY_H

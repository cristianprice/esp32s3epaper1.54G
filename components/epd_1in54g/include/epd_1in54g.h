// Driver for the Waveshare 1.54" e-Paper (G): 200x200, 4 colours, 2 bits per pixel.
// Command sequence taken from Waveshare's ESP-IDF example (09_E_Paper_Test).
//
// The panel keeps its picture without power, so it is powered only for the length of a
// refresh: epd_show() powers it on, wakes it, sends the frame, refreshes (~20 s), puts it in
// deep sleep and switches its rail off again. It can be called any number of times.
//
// Threading: epd_show() and epd_show_color() may be called from any task; concurrent calls run
// one after the other (internal mutex). They call epd_bus_init() themselves if needed.
#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EPD_WIDTH   200
#define EPD_HEIGHT  200
#define EPD_ROW_LEN (EPD_WIDTH / 4)               // 50 bytes per row
#define EPD_BUF_LEN (EPD_ROW_LEN * EPD_HEIGHT)    // 10000 bytes

typedef enum {
    EPD_BLACK  = 0x0,
    EPD_WHITE  = 0x1,
    EPD_YELLOW = 0x2,
    EPD_RED    = 0x3,
} epd_color_t;

// One-time setup of the GPIOs and the SPI bus. Safe to call more than once.
// Does not power the panel.
esp_err_t epd_bus_init(void);

// Full cycle: power on, reset + init, send the EPD_BUF_LEN frame (any memory, PSRAM is fine),
// refresh, deep sleep, power off. Blocks for the refresh (~20 s). The panel is powered off
// on every return path, including errors.
esp_err_t epd_show(const uint8_t *buf);

// Same cycle, filling the whole screen with one colour.
esp_err_t epd_show_color(epd_color_t color);

// Frame-buffer helpers (4 pixels per byte, leftmost pixel in the high bits).
void epd_buf_fill(uint8_t *buf, epd_color_t color);
void epd_buf_set_pixel(uint8_t *buf, int x, int y, epd_color_t color);
epd_color_t epd_buf_get_pixel(const uint8_t *buf, int x, int y);
void epd_buf_fill_rect(uint8_t *buf, int x, int y, int w, int h, epd_color_t color);

#ifdef __cplusplus
}
#endif

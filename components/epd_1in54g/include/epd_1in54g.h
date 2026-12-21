// Driver for the Waveshare 1.54" e-Paper (G): 200x200, 4 colours, 2 bits per pixel.
// Command sequence taken from Waveshare's ESP-IDF example (09_E_Paper_Test).
#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EPD_WIDTH   200
#define EPD_HEIGHT  200
#define EPD_BUF_LEN (EPD_WIDTH / 4 * EPD_HEIGHT) // 10000 bytes

typedef enum {
    EPD_BLACK  = 0x0,
    EPD_WHITE  = 0x1,
    EPD_YELLOW = 0x2,
    EPD_RED    = 0x3,
} epd_color_t;

// Powers the panel, sets up SPI and runs the init sequence. Call once.
esp_err_t epd_init(void);
// Wakes the panel after epd_sleep() (reset + init sequence).
esp_err_t epd_wake(void);
// Fills the whole screen with one colour and refreshes (~20 s).
esp_err_t epd_clear(epd_color_t color);
// Sends a full EPD_BUF_LEN frame buffer and refreshes (~20 s).
esp_err_t epd_display(const uint8_t *buf);
// Puts the panel in deep sleep. Content stays on screen.
void epd_sleep(void);

// Frame-buffer helpers (4 pixels per byte, leftmost pixel in the high bits).
void epd_buf_fill(uint8_t *buf, epd_color_t color);
void epd_buf_set_pixel(uint8_t *buf, int x, int y, epd_color_t color);
void epd_buf_fill_rect(uint8_t *buf, int x, int y, int w, int h, epd_color_t color);

#ifdef __cplusplus
}
#endif

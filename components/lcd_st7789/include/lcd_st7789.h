// Driver for the ST7789 SPI LCD of LCD board profiles (Waveshare ESP32-S3-GEEK: 1.14" IPS,
// 240x135 landscape window at offset 40,53 of the controller's 240x320 RAM).
//
// The frame (BOARD_DISP_W x BOARD_DISP_H RGB565 in CPU byte order, any memory, PSRAM is fine)
// is pushed in strips through a small internal DMA buffer, byte-swapped to the panel's
// big-endian order on the way. A full frame takes about 15 ms at 40 MHz.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// SPI bus, panel reset and init, a black screen, backlight on. Safe to call more than once.
esp_err_t lcd_init(void);

// Sends the whole frame. Thread-safe (one caller at a time).
// Blocks until the last strip has been sent (about 15 ms). ESP_ERR_INVALID_STATE before
// lcd_init(), ESP_ERR_TIMEOUT if a strip transfer does not complete within 500 ms.
esp_err_t lcd_show(const uint8_t *fb);  // fb: BOARD_DISP_W x BOARD_DISP_H x 2 bytes

// Backlight GPIO (BOARD_LCD_BL, active high); no PWM dimming.
void lcd_backlight(bool on);

#ifdef __cplusplus
}
#endif

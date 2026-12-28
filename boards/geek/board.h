// Board profile: Waveshare ESP32-S3-GEEK (see README.md in this folder).
// Pins, capabilities and memory budgets; the board API is in components/board (board_api.h).
#pragma once

#define BOARD_ID            "geek"
#define BOARD_DEVICE_NAME   "SimStation-GEEK"                  // display, web app, FTP banner
#define BOARD_MODEL         "Waveshare ESP32-S3-GEEK"
#define BOARD_HOSTNAME      "simstation-geek"                  // default; changeable at run time

// ---- capabilities (1 = present) ----
#define BOARD_HAS_AUDIO      0   // no codec, microphone or speaker
#define BOARD_HAS_SHTC3      0   // no temperature / humidity sensor
#define BOARD_HAS_RTC        0   // no battery-backed clock: time from NTP only
#define BOARD_HAS_BATTERY    0   // USB powered only
#define BOARD_HAS_PWR_BUTTON 0   // BOOT is the only button
#define BOARD_HAS_I2C        0   // (the I2C header is free for the user; nothing on it here)

// ---- display: 1.14" ST7789 IPS LCD, 240x135 landscape, RGB565 ----
#define BOARD_DISPLAY_EPD    0
#define BOARD_DISPLAY_LCD    1
#define BOARD_DISP_W         240
#define BOARD_DISP_H         135
#define BOARD_TOOLBAR_H      16      // image area: rows 16..134 (240x119)
#define BOARD_IMG_AREA_H     119     // BOARD_DISP_H - BOARD_TOOLBAR_H, as a literal for text
#define BOARD_REFRESH_S      0       // a full redraw is shown at once
#define BOARD_DISPLAY_DESC   "1.14 inch IPS LCD (ST7789), 240x135, RGB565 colour"

// LCD (SPI2, from Waveshare's GEEK examples and the esp32SnmpEmulator port)
#define BOARD_LCD_MOSI     GPIO_NUM_11
#define BOARD_LCD_SCLK     GPIO_NUM_12
#define BOARD_LCD_CS       GPIO_NUM_10
#define BOARD_LCD_DC       GPIO_NUM_8
#define BOARD_LCD_RST      GPIO_NUM_9
#define BOARD_LCD_BL       GPIO_NUM_7    // high = backlight on
#define BOARD_LCD_X_GAP    40            // visible window inside the 240x320 controller RAM
#define BOARD_LCD_Y_GAP    53
#define BOARD_LCD_PCLK_HZ  (40 * 1000 * 1000)

// Buttons (active low, internal pull-up)
#define BOARD_BTN_BOOT     GPIO_NUM_0
// The button that toggles the status screen (short press)
#define BOARD_BTN_STATUS   BOARD_BTN_BOOT
#define BOARD_BTN_STATUS_NAME "BOOT"

// TF card: SD bus on the vendor's SPI pins (CS 34, MOSI 35, SCK 36, MISO 37). In SD mode the
// same lines are CLK 36, CMD 35, D0 37 and D3 34 (held high), driven by the SDMMC host 1-bit.
#define BOARD_SD_BUS_SDMMC 1
#define BOARD_SD_BUS_SPI   0
#define BOARD_SD_BUS_DESC  "sdmmc-1bit"
#define BOARD_SD_CLK       GPIO_NUM_36
#define BOARD_SD_CMD       GPIO_NUM_35
#define BOARD_SD_D0        GPIO_NUM_37
#define BOARD_SD_D3        GPIO_NUM_34
#define BOARD_SD_HOLD_D3   1             // drive D3 high (and use internal pull-ups) for SD mode
#define BOARD_SD_SPI_MOSI  GPIO_NUM_35
#define BOARD_SD_SPI_MISO  GPIO_NUM_37
#define BOARD_SD_SPI_SCK   GPIO_NUM_36
#define BOARD_SD_SPI_CS    GPIO_NUM_34

// ---- memory budgets (2 MB quad PSRAM) ----
#define BOARD_PSRAM_SMALL          1
// Worst cases measured on the device must leave >= 400 KB of PSRAM free (about 1.2 MB is free
// at idle): a JPEG job holds the file, the decoded picture and the box-filtered copy at once.
#define BOARD_IMG_MAX_FILE_BYTES   (256u * 1024)         // JPEG input, decoded from PSRAM whole
#define BOARD_IMG_MAX_DECODED      (256u * 1024)         // RGB565 bytes of a JPEG after its scaling
#define BOARD_IMG_MAX_PIXELS       (8u * 1000 * 1000)    // JPEG width x height (8 MP at 1/8: 250 KB)
#define BOARD_IMG_MAX_INTERLACED   (100u * 1000)         // pixels of an interlaced PNG (held whole: 400 KB RGBA)
// Shared PSRAM budget for the big transient users, so that two of them at once cannot run the
// PSRAM out: an image job reserves BOARD_IMG_JOB_PSRAM (waits for it; less the input file when
// the image is already in memory), an MCP request reserves its body plus the parsed JSON and
// decoded data: 2 x the body, measured; 503 "device memory busy" if it does not fit). Idle free
// PSRAM is about 1.42 MB, so even with the SNMP-sim index at its budget >= 400 KB stay free.
#define BOARD_PSRAM_SHARED_BUDGET  (820u * 1024)
#define BOARD_IMG_JOB_PSRAM        (680u * 1024)   // measured peak of the largest JPEG: ~660 KB
// SNMP simulation: index of all datasets, block cache, live-edit overlays
#define BOARD_SNMP_SIM_INDEX_BUDGET   (192u * 1024)
#define BOARD_SNMP_SIM_CACHE_SIZE     (64u * 1024)
#define BOARD_SNMP_SIM_OVERLAY_BUDGET (128u * 1024)
#define BOARD_IMG_JPEG_MIN_RATIO   1                     // decoder scaling keeps >= this x the target

#include "board_api.h"

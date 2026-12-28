// Board profile: Waveshare ESP32-S3-ePaper-1.54G (see README.md in this folder).
// Pins, capabilities and memory budgets; the board API is in components/board (board_api.h).
#pragma once

#define BOARD_ID            "epaper154g"
#define BOARD_DEVICE_NAME   "SimStation-154G"                  // display, web app, FTP banner
#define BOARD_MODEL         "Waveshare ESP32-S3-ePaper-1.54G"
#define BOARD_HOSTNAME      "simstation-154g"                  // default; changeable at run time

// ---- capabilities (1 = present) ----
#define BOARD_HAS_AUDIO      1   // ES8311 codec, microphone, speaker amplifier
#define BOARD_HAS_SHTC3      1   // temperature / humidity sensor
#define BOARD_HAS_RTC        1   // PCF85063, battery-backed clock
#define BOARD_HAS_BATTERY    1   // LiPo, VBAT ADC, battery latch
#define BOARD_HAS_PWR_BUTTON 1   // PWR button: power off / on
#define BOARD_HAS_I2C        1

// ---- display: 1.54" 4-colour e-paper, 200x200, 2 bits per pixel ----
#define BOARD_DISPLAY_EPD    1
#define BOARD_DISPLAY_LCD    0
#define BOARD_DISP_W         200
#define BOARD_DISP_H         200
#define BOARD_TOOLBAR_H      10      // image area: rows 10..199
#define BOARD_IMG_AREA_H     190     // BOARD_DISP_H - BOARD_TOOLBAR_H, as a literal for text
#define BOARD_REFRESH_S      20      // a full colour refresh takes about 20 s
#define BOARD_DISPLAY_DESC   "1.54 inch e-paper, 200x200, 4 colours (black, white, yellow, red)"

// E-paper (SPI, write-only)
#define BOARD_EPD_SCK      GPIO_NUM_12
#define BOARD_EPD_MOSI     GPIO_NUM_13
#define BOARD_EPD_CS       GPIO_NUM_11
#define BOARD_EPD_DC       GPIO_NUM_10
#define BOARD_EPD_RST      GPIO_NUM_9
#define BOARD_EPD_BUSY     GPIO_NUM_8    // high = idle
#define BOARD_EPD_PWR      GPIO_NUM_6    // low = panel powered

// Power
#define BOARD_VBAT_HOLD    GPIO_NUM_17   // high = battery power latched on; low only to power off
#define BOARD_VBAT_ADC     GPIO_NUM_4    // ADC1_CH3, VBAT = Vadc * 2
#define BOARD_AUDIO_PWR    GPIO_NUM_42   // low = codec/amp powered

// Buttons (active low, internal pull-up; from Waveshare's 08_BATT_PWR_Test)
#define BOARD_BTN_BOOT     GPIO_NUM_0
#define BOARD_BTN_PWR      GPIO_NUM_18
// The button that toggles the status screen (short press)
#define BOARD_BTN_STATUS   BOARD_BTN_PWR
#define BOARD_BTN_STATUS_NAME "PWR"

// I2C bus: PCF85063 RTC (0x51), SHTC3 (0x70), ES8311 codec (0x18)
#define BOARD_I2C_SDA      GPIO_NUM_47
#define BOARD_I2C_SCL      GPIO_NUM_48
#define BOARD_RTC_INT      GPIO_NUM_5

// ES8311 audio (I2S)
#define BOARD_I2S_MCLK     GPIO_NUM_14
#define BOARD_I2S_SCLK     GPIO_NUM_15
#define BOARD_I2S_ASDOUT   GPIO_NUM_16
#define BOARD_I2S_LRCK     GPIO_NUM_38
#define BOARD_I2S_DSDIN    GPIO_NUM_45
#define BOARD_PA_CTRL      GPIO_NUM_46

// TF card (SDMMC, 1-bit)
#define BOARD_SD_BUS_SDMMC 1
#define BOARD_SD_BUS_SPI   0
#define BOARD_SD_BUS_DESC  "sdmmc-1bit"
#define BOARD_SD_CLK       GPIO_NUM_39
#define BOARD_SD_CMD       GPIO_NUM_41
#define BOARD_SD_D0        GPIO_NUM_40
#define BOARD_SD_D3        GPIO_NUM_NC
#define BOARD_SD_HOLD_D3   0

// ---- memory budgets (8 MB octal PSRAM) ----
#define BOARD_PSRAM_SMALL          0
#define BOARD_IMG_MAX_FILE_BYTES   (4u * 1024 * 1024)    // JPEG input, decoded from PSRAM whole
#define BOARD_IMG_MAX_DECODED      (2u * 1024 * 1024)    // RGB888 bytes of a JPEG after its scaling
                                                         // (decoded to RGB565 if BOARD_PSRAM_SMALL)
#define BOARD_IMG_MAX_PIXELS       (50u * 1000 * 1000)   // JPEG width x height (decoded scaled down)
#define BOARD_IMG_MAX_INTERLACED   (1000u * 1000)        // pixels of an interlaced PNG
// Shared PSRAM budget for big transient users: 0 = no limit (8 MB PSRAM)
#define BOARD_PSRAM_SHARED_BUDGET  0
#define BOARD_IMG_JOB_PSRAM        0
// SNMP simulation: index of all datasets, block cache, live-edit overlays
#define BOARD_SNMP_SIM_INDEX_BUDGET   (3u * 1024 * 1024)
#define BOARD_SNMP_SIM_CACHE_SIZE     (256u * 1024)
#define BOARD_SNMP_SIM_OVERLAY_BUDGET (512u * 1024)
#define BOARD_IMG_JPEG_MIN_RATIO   2                     // decoder scaling keeps >= this x the target

#include "board_api.h"

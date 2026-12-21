// Waveshare ESP32-S3-ePaper-1.54G pin map and board power control.
#pragma once

#include <stdbool.h>
#include "driver/gpio.h"

#ifdef __cplusplus
extern "C" {
#endif

// E-paper (SPI, write-only)
#define BOARD_EPD_SCK      GPIO_NUM_12
#define BOARD_EPD_MOSI     GPIO_NUM_13
#define BOARD_EPD_CS       GPIO_NUM_11
#define BOARD_EPD_DC       GPIO_NUM_10
#define BOARD_EPD_RST      GPIO_NUM_9
#define BOARD_EPD_BUSY     GPIO_NUM_8    // high = idle
#define BOARD_EPD_PWR      GPIO_NUM_6    // low = panel powered

// Power
#define BOARD_VBAT_HOLD    GPIO_NUM_17   // high = keep battery power latched on
#define BOARD_VBAT_ADC     GPIO_NUM_4    // ADC1_CH3, VBAT = Vadc * 2
#define BOARD_AUDIO_PWR    GPIO_NUM_42   // low = codec/amp powered

// Buttons
#define BOARD_BTN_BOOT     GPIO_NUM_0
#define BOARD_BTN_PWR      GPIO_NUM_18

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
#define BOARD_SD_CLK       GPIO_NUM_39
#define BOARD_SD_CMD       GPIO_NUM_41
#define BOARD_SD_D0        GPIO_NUM_40

// Configures the power-control pins: latches battery power on,
// leaves the e-paper and audio rails off.
void board_power_init(void);
void board_epd_power(bool on);
void board_audio_power(bool on);

// Battery voltage in millivolts, or -1 on error.
int board_battery_mv(void);

#ifdef __cplusplus
}
#endif

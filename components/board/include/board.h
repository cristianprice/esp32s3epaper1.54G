// Waveshare ESP32-S3-ePaper-1.54G pin map and board power control.
#pragma once

#include <stdbool.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_err.h"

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
#define BOARD_VBAT_HOLD    GPIO_NUM_17   // high = battery power latched on; low only to power off
#define BOARD_VBAT_ADC     GPIO_NUM_4    // ADC1_CH3, VBAT = Vadc * 2
#define BOARD_AUDIO_PWR    GPIO_NUM_42   // low = codec/amp powered

// Buttons (active low, internal pull-up; from Waveshare's 08_BATT_PWR_Test)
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
// Releases any pad hold left by a previous deep sleep first (see board_power_release()).
void board_power_init(void);
void board_epd_power(bool on);
void board_audio_power(bool on);

// Drives the battery latch (GPIO17) low and holds it there, also through deep sleep: on
// battery the board loses power (once PWR is released, since the button itself also powers
// the board); on USB it keeps running. Also switches the panel and audio rails off.
void board_power_release(void);

// Shutdown hooks: services that must finish cleanly before power is cut (stop a recording,
// flush and unmount the SD card) register one. board_shutdown_run() calls them in reverse
// registration order (last started, first stopped), once. Hooks may block for a short time.
#define BOARD_SHUTDOWN_HOOKS_MAX 8
typedef void (*board_shutdown_fn_t)(void *arg);
esp_err_t board_shutdown_register(const char *name, board_shutdown_fn_t fn, void *arg);
void board_shutdown_run(void);

// One VBAT sample in millivolts, or -1 on error. Not thread-safe: sys_info is its only caller.
int board_battery_mv(void);

// Shared I2C master bus (GPIO47/48). board_i2c_init() runs once from app_main before any
// user of the bus starts; the RTC, SHTC3 and codec drivers add their devices to this handle.
esp_err_t board_i2c_init(void);
i2c_master_bus_handle_t board_i2c_bus(void);

// Buttons. The callback runs in the esp_timer task, so it must return quickly.
typedef enum {
    BOARD_BTN_SHORT,   // pressed 50 ms..3 s, reported on release
    BOARD_BTN_LONG,    // held 3 s, reported once while still held
} board_btn_event_t;
typedef void (*board_btn_cb_t)(gpio_num_t button, board_btn_event_t event);

// Polls BOOT and PWR every 20 ms. A button that is held at start (for example PWR held to
// power the board on) is ignored until it has been released once.
esp_err_t board_buttons_start(board_btn_cb_t cb);
bool board_button_held(gpio_num_t button);

#ifdef __cplusplus
}
#endif

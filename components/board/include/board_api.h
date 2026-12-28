// Board API shared by every profile. Include "board.h" (boards/<profile>/board.h, selected by
// the PlatformIO env), never this file directly: the profile defines the pins and BOARD_HAS_*
// capabilities and then includes this header.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_err.h"

#ifndef BOARD_ID
#error "include board.h (the board profile), not board_api.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

// The one text every front end (REST, MCP, web app) uses for a feature the board lacks.
#define BOARD_NOT_AVAILABLE "not available on this board"

// What this board has, for /api/status, MCP device_info and the web app ("board.features").
typedef struct {
    const char *id;             // profile name, e.g. "geek"
    const char *device_name;    // "SimStation-GEEK"
    const char *model;          // "Waveshare ESP32-S3-GEEK"
    bool audio;                 // codec, microphone, speaker
    bool sensors;               // SHTC3 temperature / humidity
    bool rtc;                   // battery-backed clock
    bool battery;               // battery voltage, charge level
    bool power_off;             // PWR button / software power off
    const char *display_type;   // "epaper" or "lcd"
    int display_w, display_h, toolbar_h;
    const char *display_colors; // "black,white,yellow,red" or "rgb565"
    const char *display_desc;
    const char *sd_bus;         // "sdmmc-1bit", "spi"
} board_caps_t;

// Returns the static capability table of this build's profile (never NULL, any task).
const board_caps_t *board_caps(void);

// Shared PSRAM budget (BOARD_PSRAM_SHARED_BUDGET bytes; 0 = unlimited, every take succeeds) for
// the big transient PSRAM users: image jobs and large MCP requests. take() never blocks.
bool board_psram_take(size_t bytes);
void board_psram_give(size_t bytes);
// Bytes currently reserved (for status pages).
size_t board_psram_in_use(void);

// Configures the power-control pins (e-paper board: latches battery power on and leaves the
// e-paper and audio rails off; boards without them: nothing). Releases any pad hold left by a
// previous deep sleep first (see board_power_release()).
void board_power_init(void);
#if BOARD_DISPLAY_EPD
// Switch the e-paper panel rail.
void board_epd_power(bool on);
#endif
#if BOARD_HAS_AUDIO
// Switch the codec / speaker amplifier rail.
void board_audio_power(bool on);
#endif

#if BOARD_HAS_PWR_BUTTON
// Drives the battery latch (GPIO17) low and holds it there, also through deep sleep: on
// battery the board loses power (once PWR is released, since the button itself also powers
// the board); on USB it keeps running. Also switches the panel and audio rails off.
void board_power_release(void);
#endif

// Shutdown hooks: services that must finish cleanly before power is cut (stop a recording,
// flush and unmount the SD card) register one. board_shutdown_run() calls them in reverse
// registration order (last started, first stopped), once. Hooks may block for a short time.
#define BOARD_SHUTDOWN_HOOKS_MAX 8
typedef void (*board_shutdown_fn_t)(void *arg);
esp_err_t board_shutdown_register(const char *name, board_shutdown_fn_t fn, void *arg);
void board_shutdown_run(void);

// One VBAT sample in millivolts, or -1 on error / no battery. Not thread-safe: sys_info is its
// only caller.
int board_battery_mv(void);

// Shared I2C master bus. board_i2c_init() runs once from app_main before any user of the bus
// starts; the RTC, SHTC3 and codec drivers add their devices to this handle. Boards without
// I2C devices: init returns ESP_ERR_NOT_SUPPORTED and the bus is NULL (the drivers then report
// their device as not present).
esp_err_t board_i2c_init(void);
i2c_master_bus_handle_t board_i2c_bus(void);

// Buttons. The callback runs in the esp_timer task, so it must return quickly.
typedef enum {
    BOARD_BTN_SHORT,   // pressed 50 ms..3 s, reported on release
    BOARD_BTN_LONG,    // held 3 s, reported once while still held
} board_btn_event_t;
typedef void (*board_btn_cb_t)(gpio_num_t button, board_btn_event_t event);

// Polls the buttons (BOOT, and PWR where present) every 20 ms. A button that is held at start
// (for example PWR held to power the board on) is ignored until it has been released once.
esp_err_t board_buttons_start(board_btn_cb_t cb);
bool board_button_held(gpio_num_t button);

#ifdef __cplusplus
}
#endif

// Power-off sequence (PWR long press, REST POST /api/power/off, MCP power_off).
//
// power_off_start() runs, in its own task:
//   1. the shutdown hooks registered with board_shutdown_register() (stop recording, flush
//      and unmount the SD card), newest first;
//   2. the "Powered off - press PWR to turn on" page on the e-paper (waits for a refresh in
//      progress, then about 21 s; gives up after 60 s);
//   3. waits until PWR is released (at most 10 s): the button itself powers the board;
//   4. releases the battery latch (GPIO17 low, 200 ms after the page as in Waveshare's
//      08_BATT_PWR_Test). On battery the board is now off;
//   5. still running 500 ms later means external (USB) power: deep sleep, woken by PWR
//      (GPIO18 low, ext0). The latch stays released during the sleep, so unplugging USB
//      then simply removes all power. A wake is a normal boot.
//
// wake_after_s > 0 adds a timer wake-up to step 5. It exists for remote tests (nobody can
// press PWR from the network); a normal power-off passes 0.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define POWER_WAKE_AFTER_MAX_S 86400

// Call early in app_main: logs the reset reason and wake cause, releases the PWR pad from
// the RTC domain after a deep-sleep wake.
void power_boot_init(void);

// ESP_ERR_INVALID_STATE if a power-off is already running.
esp_err_t power_off_start(const char *reason, uint32_t wake_after_s);
bool power_off_in_progress(void);

// "poweron", "software", "deepsleep", "panic", ... and "pwr-button", "timer", "none".
const char *power_reset_reason(void);
const char *power_wake_cause(void);

#ifdef __cplusplus
}
#endif

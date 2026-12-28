// System information cache: battery (and later chip, heap, RTC, RSSI).
// A low-priority task refreshes the cache; readers never touch the ADC.
// Boards without a battery (BOARD_HAS_BATTERY 0, the ESP32-S3-GEEK) report valid, present =
// false, mv/percent -1 and usb = true; the low-battery hook never fires there.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool valid;          // false until the first measurement
    bool present;        // the board has a battery (false: USB powered only, mv/percent -1)
    int mv;              // VBAT, average of 16 samples
    int percent;         // 0..100 from the LiPo discharge table
    bool usb;            // external (USB) power assumed
    int64_t updated_us;  // esp_timer time of the measurement
} sys_battery_t;

// Starts the "sys_info" task (5 s period, PSRAM stack). Call once at boot.
esp_err_t sys_info_start(void);
// Copies the cached battery state. Non-blocking, any task.
void sys_info_battery(sys_battery_t *out);

// Low-battery hook: cb(20 or 10, battery) when the charge falls to or below that level on
// battery power (not at the first measurement); re-armed 3 % above the level or on USB. Runs
// in the sys_info task, whose stack is in PSRAM: no NVS or flash writes, no blocking.
typedef void (*sys_battery_low_cb_t)(int level_pct, const sys_battery_t *b);
void sys_info_on_battery_low(sys_battery_low_cb_t cb);

// Power-source hook: cb(usb) at the first measurement after registration and whenever the
// `usb` flag changes (checked every 5 s; after unplugging, a full battery can read as USB for a
// while). Runs in the sys_info task (PSRAM stack): no NVS or flash writes; keep it short.
typedef void (*sys_power_cb_t)(bool usb);
void sys_info_on_power_change(sys_power_cb_t cb);

// LiPo discharge table: 3300 mV = 0 %, 4200 mV = 100 %.
int sys_info_battery_percent(int mv);

#ifdef __cplusplus
}
#endif

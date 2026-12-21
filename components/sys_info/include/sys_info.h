// System information cache: battery (and later chip, heap, RTC, RSSI).
// A low-priority task refreshes the cache; readers never touch the ADC.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool valid;          // false until the first measurement
    int mv;              // VBAT, average of 16 samples
    int percent;         // 0..100 from the LiPo discharge table
    bool usb;            // external (USB) power assumed
    int64_t updated_us;  // esp_timer time of the measurement
} sys_battery_t;

esp_err_t sys_info_start(void);
void sys_info_battery(sys_battery_t *out);

// LiPo discharge table: 3300 mV = 0 %, 4200 mV = 100 %.
int sys_info_battery_percent(int mv);

#ifdef __cplusplus
}
#endif

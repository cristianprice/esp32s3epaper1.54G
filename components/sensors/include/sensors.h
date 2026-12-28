// Temperature and humidity from the on-board SHTC3 (I2C 0x70 on the shared board bus).
//
// A task samples every 10 s and caches the latest value; web, MCP and SNMP read only the
// cache. After 3 failed reads in a row the value is marked unavailable. One averaged sample
// per minute goes into a 24 h ring buffer in PSRAM (lost on reboot). Calibration offsets
// are kept in NVS and applied when values are read, so they also apply to past history.
//
// Boards: only built in when BOARD_HAS_SHTC3 (the e-paper board). On the ESP32-S3-GEEK
// main.c never calls sensors_start(): sensors_get() then reports SENSORS_INIT with zeros,
// sensors_history() returns 0, and the REST/MCP layers answer "not available on this board".
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SENSORS_INIT,         // no successful read yet
    SENSORS_OK,
    SENSORS_UNAVAILABLE,  // 3 or more failed reads in a row (values are the last good ones)
} sensors_status_t;

typedef struct {
    sensors_status_t status;
    int32_t temp_c100;    // 0.01 degC, calibrated
    int32_t rh_c100;      // 0.01 %RH, calibrated, clamped to 0..10000
    int64_t updated_us;   // esp_timer time of the last good read, 0 = never
    uint32_t reads, failures;
} sensors_reading_t;

typedef struct {
    uint32_t minute;      // minutes since boot at the end of the averaging window
    int32_t temp_c100;
    int32_t rh_c100;
} sensors_point_t;

#define SENSORS_HISTORY_LEN 1440  // 24 h at 1 per minute
#define SENSORS_PERIOD_MS   10000

// Adds the SHTC3 to the board I2C bus (board_i2c_init() must have run), allocates the history
// and starts the sampling task. ESP_ERR_INVALID_STATE without an I2C bus. Call once at boot.
esp_err_t sensors_start(void);
// Latest cached reading with the calibration applied. Non-blocking, any task.
void sensors_get(sensors_reading_t *out);

// Copies the points of the last `minutes` minutes, oldest first, at most `max`.
// Returns the number copied.
size_t sensors_history(sensors_point_t *out, size_t max, uint32_t minutes);

// Offsets in 0.01 units (temp -20..+20 degC, RH -30..+30 %); saved in NVS, so call it from a
// task with an internal-RAM stack. ESP_ERR_INVALID_ARG out of range, else the NVS error.
esp_err_t sensors_set_calibration(int32_t temp_off_c100, int32_t rh_off_c100);
void sensors_get_calibration(int32_t *temp_off_c100, int32_t *rh_off_c100);

// SHTC3 ID register (for ENTITY-MIB SerialNum), 0 if not read yet.
uint16_t sensors_shtc3_id(void);

#ifdef __cplusplus
}
#endif

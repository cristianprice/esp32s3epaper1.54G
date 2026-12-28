// PCF85063 real-time clock (I2C 0x51 on the shared board bus), kept in UTC.
// Registers from Waveshare's 02_I2C_PCF85063 example (SensorLib): time at 0x04..0x0A in BCD,
// bit 7 of the seconds register (OS) set = oscillator stopped, time not valid.
// Calls block on I2C (at most 100 ms per transfer); do not call them from the lwIP tcpip thread.
#pragma once

#include <stdbool.h>
#include <time.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Adds the RTC to board_i2c_bus(). Needs board_i2c_init() first.
// ESP_ERR_INVALID_STATE without a bus, or the I2C error when the chip does not answer.
esp_err_t rtc_pcf85063_init(void);

// Reads the time (UTC). ESP_ERR_INVALID_STATE if the oscillator stopped since the last set
// (battery removed) or the value is implausible.
esp_err_t rtc_pcf85063_get(time_t *out);

// Sets the time (UTC) and clears the oscillator-stopped flag.
esp_err_t rtc_pcf85063_set(time_t t);

#ifdef __cplusplus
}
#endif

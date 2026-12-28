// PCF85063 RTC driver (see rtc_pcf85063.h). No lock of its own: the ESP-IDF I2C master driver
// serialises access to the shared bus. Callers are net_services_init() at boot and the
// esp_timer RTC write after an SNTP sync. Every call blocks for at most I2C_TIMEOUT per transfer.
#include "rtc_pcf85063.h"

#include <string.h>
#include "board.h"
#include "esp_log.h"

static const char *TAG = "rtc";

#define RTC_ADDR      0x51
#define REG_CTRL1     0x00
#define REG_SECONDS   0x04   // seconds..years: 0x04..0x0A
#define OS_FLAG       0x80
#define I2C_TIMEOUT   100    // ms

static i2c_master_dev_handle_t s_dev;

// The time registers are BCD.
static uint8_t bcd2dec(uint8_t v) { return (uint8_t)((v >> 4) * 10 + (v & 0x0F)); }
static uint8_t dec2bcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

// Days since 1970-01-01 of a proleptic Gregorian date (H. Hinnant's days_from_civil). The RTC
// keeps UTC, so this replaces mktime(), which would apply the local time zone.
static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

// Adds the device to the board bus (100 kHz) and makes sure the clock runs in 24 h mode. Returns
// the I2C error if the chip does not answer, so the caller can treat the RTC as absent.
esp_err_t rtc_pcf85063_init(void)
{
    if (s_dev != NULL) {
        return ESP_OK;
    }
    i2c_master_bus_handle_t bus = board_i2c_bus();
    if (bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = RTC_ADDR,
        .scl_speed_hz = 100000,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_dev);
    if (err != ESP_OK) {
        return err;
    }
    // Control 1: running (STOP=0), 24 h mode, 7 pF load; nothing else to configure.
    uint8_t ctrl1 = 0;
    const uint8_t reg = REG_CTRL1;
    err = i2c_master_transmit_receive(s_dev, &reg, 1, &ctrl1, 1, I2C_TIMEOUT);
    if (err == ESP_OK && (ctrl1 & 0x22)) {  // STOP (bit 5) or 12 h mode (bit 1) set
        const uint8_t w[2] = { REG_CTRL1, (uint8_t)(ctrl1 & ~0x22) };
        err = i2c_master_transmit(s_dev, w, sizeof w, I2C_TIMEOUT);
    }
    return err;
}

esp_err_t rtc_pcf85063_get(time_t *out)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    // One burst read of seconds, minutes, hours, days, weekdays, months, years (0x04..0x0A);
    // the masks drop the bits that are not part of each value. The weekday is not needed.
    uint8_t b[7];
    const uint8_t reg = REG_SECONDS;
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, b, sizeof b, I2C_TIMEOUT);
    if (err != ESP_OK) {
        return err;
    }
    if (b[0] & OS_FLAG) {
        return ESP_ERR_INVALID_STATE;
    }
    struct tm tm = {
        .tm_sec = bcd2dec(b[0] & 0x7F),
        .tm_min = bcd2dec(b[1] & 0x7F),
        .tm_hour = bcd2dec(b[2] & 0x3F),
        .tm_mday = bcd2dec(b[3] & 0x3F),
        .tm_mon = bcd2dec(b[5] & 0x1F) - 1,
        .tm_year = bcd2dec(b[6]) + 100,  // 2000..2099
    };
    if (tm.tm_sec > 59 || tm.tm_min > 59 || tm.tm_hour > 23 || tm.tm_mday < 1 || tm.tm_mon < 0 ||
        tm.tm_mon > 11 || tm.tm_year < 124) {  // before 2024: never set
        return ESP_ERR_INVALID_STATE;
    }
    *out = (time_t)(days_from_civil(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday) * 86400 +
                    tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec);
    return ESP_OK;
}

// Writes all seven time registers in one burst starting at REG_SECONDS.
esp_err_t rtc_pcf85063_set(time_t t)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    struct tm tm;
    gmtime_r(&t, &tm);  // UTC whatever TZ says
    const uint8_t w[8] = {
        REG_SECONDS,
        dec2bcd(tm.tm_sec),            // writing the seconds clears OS
        dec2bcd(tm.tm_min),
        dec2bcd(tm.tm_hour),
        dec2bcd(tm.tm_mday),
        (uint8_t)tm.tm_wday,
        dec2bcd(tm.tm_mon + 1),
        dec2bcd(tm.tm_year % 100),
    };
    esp_err_t err = i2c_master_transmit(s_dev, w, sizeof w, I2C_TIMEOUT);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set failed: %s", esp_err_to_name(err));
    }
    return err;
}

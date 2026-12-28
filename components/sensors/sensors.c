// SHTC3 driver and sampler (API in sensors.h). The "sensors" task (internal stack, priority 3)
// measures every SENSORS_PERIOD_MS, updates the s_raw cache under the s_mux spinlock, and pushes
// one averaged point per minute into the PSRAM history ring (guarded by s_hist_lock). The cache
// and history hold uncalibrated values; the offsets are added when they are read.
// Only started when BOARD_HAS_SHTC3 (not on the ESP32-S3-GEEK).
#include "sensors.h"

#include <string.h>
#include "board.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "sensors";

#define SHTC3_ADDR      0x70
#define I2C_HZ          300000
#define I2C_TIMEOUT_MS  50
#define MAX_FAILS       3
#define NVS_NS          "sensors"

// SHTC3 commands (datasheet section 5)
#define CMD_WAKEUP      0x3517
#define CMD_SLEEP       0xB098
#define CMD_SOFT_RESET  0x805D
#define CMD_READ_ID     0xEFC8
#define CMD_MEAS_T_RH   0x7866   // normal mode, T first, no clock stretching

typedef struct {
    uint32_t minute;
    int16_t t;      // raw-converted, 0.01 degC, uncalibrated
    uint16_t rh;    // 0.01 %RH, uncalibrated
} hist_t;

static i2c_master_dev_handle_t s_dev;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static sensors_reading_t s_raw;            // uncalibrated cache, guarded by s_mux
static int32_t s_t_off, s_rh_off;          // guarded by s_mux
static uint16_t s_id;

static SemaphoreHandle_t s_hist_lock;
static hist_t *s_hist;                     // PSRAM ring
static size_t s_hist_head, s_hist_count;

// ---- SHTC3 ----

// Sensirion CRC-8: polynomial 0x31, init 0xFF, over each 16-bit data word.
static uint8_t crc8(const uint8_t *d, int n)
{
    uint8_t crc = 0xFF;
    for (int i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++) {
            crc = crc & 0x80 ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

static esp_err_t cmd(uint16_t c)
{
    const uint8_t b[2] = { c >> 8, c & 0xFF };
    return i2c_master_transmit(s_dev, b, 2, I2C_TIMEOUT_MS);
}

static esp_err_t wakeup(void)
{
    esp_err_t err = cmd(CMD_WAKEUP);
    esp_rom_delay_us(300); // tSU 240 us
    return err;
}

// Reads `words` 16-bit words, each followed by its CRC byte (3 bytes per word).
static esp_err_t read_words(uint8_t *buf, int words)
{
    esp_err_t err = i2c_master_receive(s_dev, buf, words * 3, I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }
    for (int i = 0; i < words; i++) {
        if (crc8(&buf[i * 3], 2) != buf[i * 3 + 2]) {
            return ESP_ERR_INVALID_CRC;
        }
    }
    return ESP_OK;
}

static esp_err_t read_id(uint16_t *id)
{
    uint8_t b[3];
    esp_err_t err = wakeup();
    if (err == ESP_OK) {
        err = cmd(CMD_READ_ID);
    }
    if (err == ESP_OK) {
        err = read_words(b, 1);
    }
    if (err == ESP_OK) {
        *id = (uint16_t)(b[0] << 8 | b[1]);
    }
    cmd(CMD_SLEEP);
    return err;
}

// One measurement: wake up, start (normal mode, no clock stretching), wait, read T and RH, then
// put the sensor back to sleep (it draws less between samples).
static esp_err_t measure(int32_t *t_c100, int32_t *rh_c100)
{
    uint8_t b[6];
    esp_err_t err = wakeup();
    if (err == ESP_OK) {
        err = cmd(CMD_MEAS_T_RH);
    }
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(15)); // normal mode: 12.1 ms max
        err = read_words(b, 2);
        if (err == ESP_ERR_INVALID_STATE || err == ESP_FAIL) {
            vTaskDelay(pdMS_TO_TICKS(5)); // NACK: not ready yet
            err = read_words(b, 2);
        }
    }
    cmd(CMD_SLEEP);
    if (err != ESP_OK) {
        return err;
    }
    const uint32_t rt = (uint32_t)(b[0] << 8 | b[1]);
    const uint32_t rr = (uint32_t)(b[3] << 8 | b[4]);
    *t_c100 = -4500 + (int32_t)((17500u * rt) >> 16);   // T = -45 + 175 * raw / 2^16
    *rh_c100 = (int32_t)((10000u * rr) >> 16);          // RH = 100 * raw / 2^16
    return ESP_OK;
}

// ---- public API ----

static int32_t clamp_rh(int32_t v)
{
    return v < 0 ? 0 : v > 10000 ? 10000 : v;
}

void sensors_get(sensors_reading_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_raw;
    out->temp_c100 += s_t_off;
    out->rh_c100 = clamp_rh(out->rh_c100 + s_rh_off);
    portEXIT_CRITICAL(&s_mux);
}

void sensors_get_calibration(int32_t *temp_off_c100, int32_t *rh_off_c100)
{
    portENTER_CRITICAL(&s_mux);
    *temp_off_c100 = s_t_off;
    *rh_off_c100 = s_rh_off;
    portEXIT_CRITICAL(&s_mux);
}

esp_err_t sensors_set_calibration(int32_t temp_off_c100, int32_t rh_off_c100)
{
    if (temp_off_c100 < -2000 || temp_off_c100 > 2000 || rh_off_c100 < -3000 || rh_off_c100 > 3000) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_i32(h, "t_off", temp_off_c100);
    if (err == ESP_OK) {
        err = nvs_set_i32(h, "rh_off", rh_off_c100);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        portENTER_CRITICAL(&s_mux);
        s_t_off = temp_off_c100;
        s_rh_off = rh_off_c100;
        portEXIT_CRITICAL(&s_mux);
        ESP_LOGI(TAG, "calibration: temp %+ld, rh %+ld (0.01 units)", (long)temp_off_c100, (long)rh_off_c100);
    }
    return err;
}

uint16_t sensors_shtc3_id(void)
{
    return s_id;
}

// Ring order: the oldest point is at (head - count), the newest at (head - 1).
size_t sensors_history(sensors_point_t *out, size_t max, uint32_t minutes)
{
    if (s_hist == NULL) {
        return 0;
    }
    int32_t t_off, rh_off;
    sensors_get_calibration(&t_off, &rh_off);
    const uint32_t now_min = (uint32_t)(esp_timer_get_time() / 60000000LL);

    xSemaphoreTake(s_hist_lock, portMAX_DELAY);
    // Find the oldest point inside the window, then copy forward.
    size_t start = s_hist_count;
    for (size_t i = 0; i < s_hist_count; i++) {
        const hist_t *p = &s_hist[(s_hist_head + SENSORS_HISTORY_LEN - s_hist_count + i) % SENSORS_HISTORY_LEN];
        if (now_min - p->minute < minutes) {
            start = i;
            break;
        }
    }
    size_t n = 0;
    for (size_t i = start; i < s_hist_count && n < max; i++) {
        const hist_t *p = &s_hist[(s_hist_head + SENSORS_HISTORY_LEN - s_hist_count + i) % SENSORS_HISTORY_LEN];
        out[n++] = (sensors_point_t){ .minute = p->minute, .temp_c100 = p->t + t_off,
                                      .rh_c100 = clamp_rh(p->rh + rh_off) };
    }
    xSemaphoreGive(s_hist_lock);
    return n;
}

// ---- task ----

static void hist_push(uint32_t minute, int32_t t, int32_t rh)
{
    xSemaphoreTake(s_hist_lock, portMAX_DELAY);
    s_hist[s_hist_head] = (hist_t){ .minute = minute, .t = (int16_t)t, .rh = (uint16_t)rh };
    s_hist_head = (s_hist_head + 1) % SENSORS_HISTORY_LEN;
    if (s_hist_count < SENSORS_HISTORY_LEN) {
        s_hist_count++;
    }
    xSemaphoreGive(s_hist_lock);
}

// Sampling loop. Samples of one clock minute are averaged; the average is stored when the first
// sample of the next minute arrives, stamped with the end of its window (acc_min + 1).
static void sensors_task(void *arg)
{
    (void)arg;
    uint32_t acc_min = 0;
    int32_t acc_t = 0, acc_rh = 0, acc_n = 0;
    bool first = true;
    TickType_t last = xTaskGetTickCount();

    for (;;) {
        if (s_id == 0) {
            uint16_t id;
            esp_err_t err = read_id(&id);
            if (err == ESP_OK) {
                s_id = id;
                ESP_LOGI(TAG, "SHTC3 ID 0x%04x (%s)", id,
                         (id & 0x083F) == 0x0807 ? "valid SHTC3 product code" : "unexpected product code");
            } else {
                ESP_LOGW(TAG, "SHTC3 ID read failed: %s", esp_err_to_name(err));
            }
        }

        int32_t t, rh;
        const esp_err_t err = measure(&t, &rh);
        const int64_t now = esp_timer_get_time();
        portENTER_CRITICAL(&s_mux);
        s_raw.reads++;
        if (err == ESP_OK) {
            s_raw.status = SENSORS_OK;
            s_raw.temp_c100 = t;
            s_raw.rh_c100 = rh;
            s_raw.updated_us = now;
            s_raw.failures = 0;
        } else if (++s_raw.failures >= MAX_FAILS) {
            s_raw.status = SENSORS_UNAVAILABLE;
        }
        portEXIT_CRITICAL(&s_mux);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "SHTC3 read failed: %s", esp_err_to_name(err));
        } else {
            if (first) {
                first = false;
                ESP_LOGI(TAG, "first reading: %ld.%02ld C, %ld.%02ld %%RH (raw, before calibration)",
                         (long)(t / 100), (long)(t < 0 ? -t % 100 : t % 100), (long)(rh / 100), (long)(rh % 100));
            }
            const uint32_t minute = (uint32_t)(now / 60000000LL);
            if (acc_n > 0 && minute != acc_min) {
                const int32_t at = acc_t / acc_n, arh = acc_rh / acc_n;
                hist_push(acc_min + 1, at, arh);
                sensors_reading_t r;
                sensors_get(&r);
                ESP_LOGI(TAG, "minute %lu: avg %ld.%02ld C %ld.%02ld %%RH (%ld samples); now %ld.%02ld C %ld.%02ld %%RH calibrated",
                         (unsigned long)(acc_min + 1), (long)(at / 100), (long)(at < 0 ? -at % 100 : at % 100),
                         (long)(arh / 100), (long)(arh % 100), (long)acc_n,
                         (long)(r.temp_c100 / 100), (long)(r.temp_c100 < 0 ? -r.temp_c100 % 100 : r.temp_c100 % 100),
                         (long)(r.rh_c100 / 100), (long)(r.rh_c100 % 100));
                acc_t = acc_rh = acc_n = 0;
            }
            acc_min = minute;
            acc_t += t;
            acc_rh += rh;
            acc_n++;
        }
        vTaskDelayUntil(&last, pdMS_TO_TICKS(SENSORS_PERIOD_MS));
    }
}

static void load_calibration(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    int32_t t = 0, rh = 0;
    nvs_get_i32(h, "t_off", &t);
    nvs_get_i32(h, "rh_off", &rh);
    nvs_close(h);
    s_t_off = t;
    s_rh_off = rh;
}

esp_err_t sensors_start(void)
{
    i2c_master_bus_handle_t bus = board_i2c_bus();
    if (bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    // Logs which devices answer on the shared bus (diagnostics only).
    static const struct { uint8_t addr; const char *name; } probe[] = {
        { 0x70, "SHTC3" }, { 0x51, "PCF85063" }, { 0x18, "ES8311" },
    };
    for (size_t i = 0; i < sizeof probe / sizeof probe[0]; i++) {
        const esp_err_t e = i2c_master_probe(bus, probe[i].addr, I2C_TIMEOUT_MS);
        ESP_LOGI(TAG, "I2C 0x%02x %s: %s", probe[i].addr, probe[i].name, e == ESP_OK ? "present" : esp_err_to_name(e));
    }

    const i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SHTC3_ADDR,
        .scl_speed_hz = I2C_HZ,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &dev, &s_dev);
    if (err != ESP_OK) {
        return err;
    }
    s_hist = heap_caps_calloc(SENSORS_HISTORY_LEN, sizeof(hist_t), MALLOC_CAP_SPIRAM);
    s_hist_lock = xSemaphoreCreateMutex();
    if (s_hist == NULL || s_hist_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    load_calibration();
    ESP_LOGI(TAG, "calibration: temp %+ld, rh %+ld (0.01 units)", (long)s_t_off, (long)s_rh_off);
    return xTaskCreate(sensors_task, "sensors", 4096, NULL, 3, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

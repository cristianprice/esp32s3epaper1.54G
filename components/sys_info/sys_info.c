// Battery / power-source cache (API in sys_info.h). The "sys_info" task (PSRAM stack) measures
// VBAT every PERIOD_MS through board_battery_mv(), keeps a 5-minute trend to guess USB power,
// stores the result in s_batt under the s_mux spinlock and runs the low-battery and power-change
// hooks. It also logs heap figures every 5 minutes. Without a battery (BOARD_HAS_BATTERY 0, the
// GEEK) it only publishes a fixed "USB power, no battery" state.
#include "sys_info.h"

#include "board.h"
#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

static const char *TAG = "sys_info";

#define PERIOD_MS      5000
#define SAMPLES        16
#define TREND_SLOTS    6      // one per minute: compares now with 5 min ago
#define USB_FULL_MV    4150   // at or above with no discharge trend: on USB
#define CHARGE_RISE_MV 20     // rise over 5 min: charging, so on USB
#define LOG_EVERY_MS   (5 * 60 * 1000)

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static sys_battery_t s_batt;

static const struct { int mv, pct; } LIPO[] = {
    { 4200, 100 }, { 4150, 95 }, { 4110, 90 }, { 4080, 85 }, { 4020, 80 }, { 3980, 75 },
    { 3950, 70 },  { 3910, 65 }, { 3870, 60 }, { 3850, 55 }, { 3840, 50 }, { 3820, 45 },
    { 3800, 40 },  { 3790, 35 }, { 3770, 30 }, { 3750, 25 }, { 3730, 20 }, { 3710, 15 },
    { 3690, 10 },  { 3610, 5 },  { 3300, 0 },
};

// Linear interpolation between the neighbouring rows of LIPO (sorted by falling voltage).
int sys_info_battery_percent(int mv)
{
    const int n = sizeof LIPO / sizeof LIPO[0];
    if (mv >= LIPO[0].mv) {
        return 100;
    }
    for (int i = 1; i < n; i++) {
        if (mv >= LIPO[i].mv) {
            const int span = LIPO[i - 1].mv - LIPO[i].mv;
            return LIPO[i].pct + (mv - LIPO[i].mv) * (LIPO[i - 1].pct - LIPO[i].pct) / span;
        }
    }
    return 0;
}

void sys_info_battery(sys_battery_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_batt;
    portEXIT_CRITICAL(&s_mux);
}

// Average of SAMPLES ADC reads 2 ms apart; failed reads (<= 0) are skipped, -1 if all failed.
static int measure_mv(void)
{
    int sum = 0, n = 0;
    for (int i = 0; i < SAMPLES; i++) {
        const int mv = board_battery_mv();
        if (mv > 0) {
            sum += mv;
            n++;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return n ? sum / n : -1;
}

static const int LOW_PCT[] = { 20, 10 };
static bool s_low_hit[2], s_low_seeded;
static sys_battery_low_cb_t s_low_cb;

void sys_info_on_battery_low(sys_battery_low_cb_t cb)
{
    s_low_cb = cb;
}

static sys_power_cb_t s_power_cb;
static volatile int s_power_reported = -1;  // -1: report at the next measurement

void sys_info_on_power_change(sys_power_cb_t cb)
{
    s_power_cb = cb;
    s_power_reported = -1;
}

// Calls the power-change hook when the reported source differs from the last one reported.
static void check_power(bool usb)
{
    sys_power_cb_t cb = s_power_cb;
    if (cb != NULL && s_power_reported != (int)usb) {
        s_power_reported = usb;
        cb(usb);
    }
}

// Low-battery thresholds with 3 % hysteresis. The first measurement only seeds s_low_hit, so a
// boot on a low battery does not alert at once.
static void check_low(const sys_battery_t *b)
{
    int fire = 0;
    for (int i = 0; i < 2; i++) {
        if (b->usb || b->percent >= LOW_PCT[i] + 3) {
            s_low_hit[i] = false;
        } else if (b->percent <= LOW_PCT[i] && !s_low_hit[i]) {
            s_low_hit[i] = true;
            fire = s_low_seeded ? LOW_PCT[i] : 0;
        }
    }
    s_low_seeded = true;
    if (fire && s_low_cb) {
        s_low_cb(fire, b);
    }
}

static void sys_task(void *arg)
{
    (void)arg;
    int trend[TREND_SLOTS];
    int trend_n = 0, trend_head = 0;
    int64_t next_trend = 0, next_log = 0;

    for (;;) {
        const int64_t now = esp_timer_get_time();
#if !BOARD_HAS_BATTERY
        // No battery on this board: always on USB power (valid, so the display and the Wi-Fi
        // power policy see USB), level unknown.
        (void)trend;
        (void)trend_n;
        (void)trend_head;
        (void)next_trend;
        const sys_battery_t nb = { .valid = true, .present = false, .mv = -1, .percent = -1, .usb = true,
                                   .updated_us = now };
        portENTER_CRITICAL(&s_mux);
        s_batt = nb;
        portEXIT_CRITICAL(&s_mux);
        check_power(true);
        if (now >= next_log) {
            next_log = now + LOG_EVERY_MS * 1000LL;
            ESP_LOGI(TAG, "USB power (no battery); internal free %u min %u, PSRAM free %u min %u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                     (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
        }
        vTaskDelay(pdMS_TO_TICKS(PERIOD_MS));
        continue;
#endif
        const int mv = measure_mv();
        if (mv > 0) {
            if (now >= next_trend) {
                trend[trend_head] = mv;
                trend_head = (trend_head + 1) % TREND_SLOTS;
                if (trend_n < TREND_SLOTS) {
                    trend_n++;
                }
                next_trend = now + 60LL * 1000 * 1000;
            }
            // Oldest slot once the window is full; otherwise no trend yet.
            const int old = trend_n == TREND_SLOTS ? trend[trend_head] : mv;
            // No charger-status pin: USB power is inferred from a USB host on the Serial/JTAG
            // port, a full and not falling voltage, or a rising voltage (charging).
            const bool host = usb_serial_jtag_is_connected();
            const bool full = mv >= USB_FULL_MV && mv >= old - 10;
            const bool charging = mv > old + CHARGE_RISE_MV;
            sys_battery_t b = {
                .valid = true,
                .present = true,
                .mv = mv,
                .percent = sys_info_battery_percent(mv),
                .usb = host || full || charging,
                .updated_us = now,
            };
            portENTER_CRITICAL(&s_mux);
            s_batt = b;
            portEXIT_CRITICAL(&s_mux);
            check_low(&b);
            check_power(b.usb);

            if (now >= next_log) {
                next_log = now + LOG_EVERY_MS * 1000LL;
                ESP_LOGI(TAG, "battery %d mV %d%% usb=%d (host=%d full=%d charging=%d); "
                         "internal free %u min %u, PSRAM free %u",
                         mv, b.percent, b.usb, host, full, charging,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                         (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(PERIOD_MS));
    }
}

esp_err_t sys_info_start(void)
{
    // PSRAM stack: ADC reads and logging only, no flash or NVS writes.
    return xTaskCreatePinnedToCoreWithCaps(sys_task, "sys_info", 4096, NULL, 2, NULL, tskNO_AFFINITY,
                                           MALLOC_CAP_SPIRAM) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

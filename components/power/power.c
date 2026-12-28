// Power-off sequence and reset/wake reporting (steps in power.h). The sequence runs in its own
// "power_off" task (internal stack: the shutdown hooks it runs may touch flash). s_mux guards
// s_running so that only one power-off can start. Everything but the reason strings is compiled
// only when BOARD_HAS_PWR_BUTTON (not on the ESP32-S3-GEEK).
#include "power.h"

#include <string.h>
#include "board.h"
#include "display_svc.h"
#include "driver/rtc_io.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "power";

#define PAGE_TIMEOUT_MS    60000
#define RELEASE_WAIT_MS    10000
#define LATCH_DELAY_MS     200    // as Waveshare's 08_BATT_PWR_Test
#define STILL_ALIVE_MS     500

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_running;
#if BOARD_HAS_PWR_BUTTON
static uint32_t s_wake_after_s;
static char s_reason[40];
#endif

const char *power_reset_reason(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "poweron";
    case ESP_RST_EXT: return "external";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int-watchdog";
    case ESP_RST_TASK_WDT: return "task-watchdog";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    case ESP_RST_USB: return "usb";
    case ESP_RST_JTAG: return "jtag";
    default: return "unknown";
    }
}

const char *power_wake_cause(void)
{
    switch (esp_sleep_get_wakeup_cause()) {
    case ESP_SLEEP_WAKEUP_EXT0: return "pwr-button";
    case ESP_SLEEP_WAKEUP_TIMER: return "timer";
    case ESP_SLEEP_WAKEUP_UNDEFINED: return "none";
    default: return "other";
    }
}

void power_boot_init(void)
{
#if BOARD_HAS_PWR_BUTTON
    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0) {
        rtc_gpio_deinit(BOARD_BTN_PWR);  // back to a digital pad for the button poller
    }
#endif
    ESP_LOGI(TAG, "reset reason %s, wake cause %s", power_reset_reason(), power_wake_cause());
}

bool power_off_in_progress(void)
{
    portENTER_CRITICAL(&s_mux);
    const bool r = s_running;
    portEXIT_CRITICAL(&s_mux);
    return r;
}

#if BOARD_HAS_PWR_BUTTON
// Deep sleep woken by PWR (ext0, level low) and optionally by the timer. Does not return.
static void deep_sleep(uint32_t wake_after_s)
{
    if (rtc_gpio_is_valid_gpio(BOARD_BTN_PWR)) {
        // PWR is active low with no guaranteed external pull-up: keep the RTC pull-up on.
        rtc_gpio_pullup_en(BOARD_BTN_PWR);
        rtc_gpio_pulldown_dis(BOARD_BTN_PWR);
        esp_sleep_enable_ext0_wakeup(BOARD_BTN_PWR, 0);
    } else {
        ESP_LOGE(TAG, "GPIO%d is not an RTC pad: no PWR wake-up", BOARD_BTN_PWR);
    }
    if (wake_after_s > 0) {
        esp_sleep_enable_timer_wakeup((uint64_t)wake_after_s * 1000000ULL);
    }
    ESP_LOGW(TAG, "on external power: deep sleep, wake on PWR%s", wake_after_s ? " or timer" : "");
    if (wake_after_s) {
        ESP_LOGW(TAG, "timer wake-up in %lu s (test)", (unsigned long)wake_after_s);
    }
    vTaskDelay(pdMS_TO_TICKS(100));  // let the log leave
    esp_deep_sleep_start();
}

// Steps 1-5 of power.h. Never returns: the board loses power or enters deep sleep.
static void power_task(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "power-off: %s", s_reason);

    board_shutdown_run();

    esp_err_t err = display_svc_power_off_page(PAGE_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "power-off page: %s (continuing)", esp_err_to_name(err));
    }

    // The PWR button feeds power on its own while pressed, and a held button would also
    // wake the deep sleep at once: wait for the release.
    int ms = 0;
    while (board_button_held(BOARD_BTN_PWR) && ms < RELEASE_WAIT_MS) {
        vTaskDelay(pdMS_TO_TICKS(50));
        ms += 50;
    }
    vTaskDelay(pdMS_TO_TICKS(LATCH_DELAY_MS));
    board_power_release();

    vTaskDelay(pdMS_TO_TICKS(STILL_ALIVE_MS));
    // Still alive: USB (or another external supply) keeps the board running.
    if (board_button_held(BOARD_BTN_PWR)) {
        ESP_LOGW(TAG, "PWR still held: waiting for release before sleeping");
        while (board_button_held(BOARD_BTN_PWR)) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    deep_sleep(s_wake_after_s);
}

#endif  // BOARD_HAS_PWR_BUTTON

esp_err_t power_off_start(const char *reason, uint32_t wake_after_s)
{
#if !BOARD_HAS_PWR_BUTTON
    (void)reason;
    (void)wake_after_s;
    return ESP_ERR_NOT_SUPPORTED;   // no battery latch, no PWR button to wake it again
#else
    if (wake_after_s > POWER_WAKE_AFTER_MAX_S) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_mux);
    const bool busy = s_running;
    s_running = true;
    portEXIT_CRITICAL(&s_mux);
    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }
    strlcpy(s_reason, reason ? reason : "?", sizeof s_reason);
    s_wake_after_s = wake_after_s;
    if (xTaskCreate(power_task, "power_off", 3072, NULL, 5, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_mux);
        s_running = false;
        portEXIT_CRITICAL(&s_mux);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#endif
}

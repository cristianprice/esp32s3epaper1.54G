#include "board.h"
#include "display_svc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "nvs_flash.h"
#include "sensors.h"
#include "sys_info.h"

static const char *TAG = "main";

static void nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition unusable (%s), erasing", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

static void on_button(gpio_num_t button, board_btn_event_t event)
{
    if (button == BOARD_BTN_PWR && event == BOARD_BTN_SHORT) {
        ESP_LOGI(TAG, "PWR short press: toggle status screen");
        display_svc_toggle_status();
    } else {
        ESP_LOGI(TAG, "%s %s press (no action)", button == BOARD_BTN_PWR ? "PWR" : "BOOT",
                 event == BOARD_BTN_SHORT ? "short" : "long");
    }
}

void app_main(void)
{
    board_power_init();
    nvs_init();

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    ESP_LOGI(TAG, "ESP32-S3 rev %d, %d cores, flash %lu MB, PSRAM %u MB",
             chip.revision, chip.cores, (unsigned long)(flash >> 20),
             (unsigned)(esp_psram_get_size() >> 20));

    ESP_ERROR_CHECK(sys_info_start());
    ESP_ERROR_CHECK(display_svc_start());
    esp_err_t err = board_i2c_init();
    if (err == ESP_OK) {
        err = sensors_start();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "sensors not started: %s", esp_err_to_name(err));
    }
    ESP_ERROR_CHECK(board_buttons_start(on_button));

    ESP_LOGI(TAG, "started; internal free %u min %u, PSRAM free %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

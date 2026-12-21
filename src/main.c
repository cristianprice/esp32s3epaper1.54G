#include <stdlib.h>
#include "board.h"
#include "epd_1in54g.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "nvs_flash.h"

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
    ESP_LOGI(TAG, "battery: %d mV", board_battery_mv());

    uint8_t *fb = heap_caps_malloc(EPD_BUF_LEN, MALLOC_CAP_SPIRAM);
    if (fb == NULL) {
        ESP_LOGE(TAG, "no memory for frame buffer");
        return;
    }
    ESP_ERROR_CHECK(epd_bus_init());

    // Two full power cycles: proves the panel can be re-powered and re-woken.
    for (int pass = 0; pass < 2; pass++) {
        epd_buf_fill(fb, EPD_WHITE);
        epd_buf_fill_rect(fb, 10,  10, 180, 40, pass ? EPD_RED : EPD_BLACK);
        epd_buf_fill_rect(fb, 10,  55, 180, 40, pass ? EPD_BLACK : EPD_RED);
        epd_buf_fill_rect(fb, 10, 100, 180, 40, EPD_YELLOW);
        epd_buf_fill_rect(fb, 10, 145,  85, 45, EPD_RED);
        epd_buf_fill_rect(fb, 105, 145, 85, 45, EPD_BLACK);
        const int64_t t0 = esp_timer_get_time();
        esp_err_t err = epd_show(fb);
        ESP_LOGI(TAG, "refresh %d: %s in %lld ms", pass, esp_err_to_name(err),
                 (esp_timer_get_time() - t0) / 1000);
    }
    free(fb);
    ESP_LOGI(TAG, "done; min free internal heap %u",
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
}

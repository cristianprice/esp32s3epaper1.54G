#include <stdlib.h>
#include "board.h"
#include "epd_1in54g.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"

static const char *TAG = "main";

void app_main(void)
{
    board_power_init();

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    ESP_LOGI(TAG, "ESP32-S3 rev %d, %d cores, flash %lu MB, PSRAM %u MB",
             chip.revision, chip.cores, (unsigned long)(flash >> 20),
             (unsigned)(esp_psram_get_size() >> 20));
    ESP_LOGI(TAG, "battery: %d mV", board_battery_mv());

    uint8_t *fb = heap_caps_malloc(EPD_BUF_LEN, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (fb == NULL) {
        ESP_LOGE(TAG, "no memory for frame buffer");
        return;
    }

    ESP_ERROR_CHECK(epd_init());

    // Test pattern: colour bands on a white background.
    epd_buf_fill(fb, EPD_WHITE);
    epd_buf_fill_rect(fb, 10,  10, 180, 40, EPD_BLACK);
    epd_buf_fill_rect(fb, 10,  55, 180, 40, EPD_RED);
    epd_buf_fill_rect(fb, 10, 100, 180, 40, EPD_YELLOW);
    epd_buf_fill_rect(fb, 10, 145,  85, 45, EPD_RED);
    epd_buf_fill_rect(fb, 105, 145, 85, 45, EPD_BLACK);

    ESP_LOGI(TAG, "refreshing display...");
    ESP_ERROR_CHECK(epd_display(fb));
    epd_sleep();
    board_epd_power(false);
    free(fb);
    ESP_LOGI(TAG, "done");
}

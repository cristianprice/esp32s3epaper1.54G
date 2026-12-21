#include "board.h"

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"

static const char *TAG = "board";

void board_power_init(void)
{
    const gpio_config_t out = {
        .pin_bit_mask = (1ULL << BOARD_EPD_PWR) | (1ULL << BOARD_AUDIO_PWR) | (1ULL << BOARD_VBAT_HOLD),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&out));
    gpio_set_level(BOARD_VBAT_HOLD, 1);
    board_epd_power(false);
    board_audio_power(false);
}

void board_epd_power(bool on)   { gpio_set_level(BOARD_EPD_PWR, on ? 0 : 1); }
void board_audio_power(bool on) { gpio_set_level(BOARD_AUDIO_PWR, on ? 0 : 1); }

int board_battery_mv(void)
{
    static adc_oneshot_unit_handle_t adc;
    static adc_cali_handle_t cali;
    const adc_channel_t ch = ADC_CHANNEL_3; // GPIO4

    if (adc == NULL) {
        const adc_oneshot_unit_init_cfg_t unit = { .unit_id = ADC_UNIT_1 };
        const adc_oneshot_chan_cfg_t chan = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
        const adc_cali_curve_fitting_config_t cc = {
            .unit_id = ADC_UNIT_1, .chan = ch, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        if (adc_oneshot_new_unit(&unit, &adc) != ESP_OK
            || adc_oneshot_config_channel(adc, ch, &chan) != ESP_OK
            || adc_cali_create_scheme_curve_fitting(&cc, &cali) != ESP_OK) {
            ESP_LOGE(TAG, "battery ADC init failed");
            return -1;
        }
    }

    int raw, mv;
    if (adc_oneshot_read(adc, ch, &raw) != ESP_OK || adc_cali_raw_to_voltage(cali, raw, &mv) != ESP_OK) {
        return -1;
    }
    return mv * 2; // 200k/200k divider
}

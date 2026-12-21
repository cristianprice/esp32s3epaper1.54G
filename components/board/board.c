#include "board.h"

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "board";

void board_power_init(void)
{
    // Set the levels before switching the pins to outputs, so the battery latch never
    // glitches low and the rails never glitch on.
    gpio_set_level(BOARD_VBAT_HOLD, 1);
    gpio_set_level(BOARD_EPD_PWR, 1);
    gpio_set_level(BOARD_AUDIO_PWR, 1);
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

// ---- I2C ----

static i2c_master_bus_handle_t s_i2c;

esp_err_t board_i2c_init(void)
{
    if (s_i2c != NULL) {
        return ESP_OK;
    }
    const i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = BOARD_I2C_SDA,
        .scl_io_num = BOARD_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    return i2c_new_master_bus(&cfg, &s_i2c);
}

i2c_master_bus_handle_t board_i2c_bus(void)
{
    return s_i2c;
}

// ---- Buttons ----

#define BTN_POLL_MS   20
#define BTN_SHORT_MIN 50
#define BTN_LONG_MS   1500

typedef struct {
    gpio_num_t pin;
    bool armed;        // seen released at least once
    bool down;
    bool long_sent;
    int held_ms;
} btn_state_t;

static btn_state_t s_btn[2] = { { .pin = BOARD_BTN_BOOT }, { .pin = BOARD_BTN_PWR } };
static board_btn_cb_t s_btn_cb;

bool board_button_held(gpio_num_t button)
{
    return gpio_get_level(button) == 0;
}

static void btn_poll(void *arg)
{
    (void)arg;
    for (int i = 0; i < 2; i++) {
        btn_state_t *b = &s_btn[i];
        const bool pressed = gpio_get_level(b->pin) == 0;
        if (!b->armed) {
            b->armed = !pressed;
            continue;
        }
        if (pressed) {
            if (!b->down) {
                b->down = true;
                b->long_sent = false;
                b->held_ms = 0;
            } else {
                b->held_ms += BTN_POLL_MS;
            }
            if (!b->long_sent && b->held_ms >= BTN_LONG_MS) {
                b->long_sent = true;
                s_btn_cb(b->pin, BOARD_BTN_LONG);
            }
        } else if (b->down) {
            b->down = false;
            if (!b->long_sent && b->held_ms >= BTN_SHORT_MIN) {
                s_btn_cb(b->pin, BOARD_BTN_SHORT);
            }
        }
    }
}

esp_err_t board_buttons_start(board_btn_cb_t cb)
{
    if (s_btn_cb != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const gpio_config_t in = {
        .pin_bit_mask = (1ULL << BOARD_BTN_BOOT) | (1ULL << BOARD_BTN_PWR),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    esp_err_t err = gpio_config(&in);
    if (err != ESP_OK) {
        return err;
    }
    s_btn_cb = cb;
    const esp_timer_create_args_t args = { .callback = btn_poll, .name = "buttons" };
    esp_timer_handle_t t;
    err = esp_timer_create(&args, &t);
    if (err == ESP_OK) {
        err = esp_timer_start_periodic(t, BTN_POLL_MS * 1000);
    }
    return err;
}

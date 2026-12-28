// Board support shared by every profile: capability table, shared PSRAM budget, power pins,
// shutdown hooks, battery ADC, the shared I2C bus and button polling.
//
// Per-board differences come only from the BOARD_* macros of the selected board.h:
// - epaper154g: battery latch, switched e-paper and audio rails, VBAT ADC, I2C bus (RTC, SHTC3,
//   codec), BOOT and PWR buttons, no PSRAM budget (BOARD_PSRAM_SHARED_BUDGET 0).
// - geek: none of the power pins, no battery, no I2C devices, BOOT button only, and an 820 KB
//   shared PSRAM budget for its 2 MB of PSRAM.
//
// Locking: the PSRAM budget and the hook table use spinlocks (portMUX), so they may be called
// from any task. The buttons are polled from an esp_timer callback (esp_timer task).

#include "board.h"

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "board";

// Static capability table built from the profile macros; never changes at run time.
const board_caps_t *board_caps(void)
{
    static const board_caps_t caps = {
        .id = BOARD_ID,
        .device_name = BOARD_DEVICE_NAME,
        .model = BOARD_MODEL,
        .audio = BOARD_HAS_AUDIO,
        .sensors = BOARD_HAS_SHTC3,
        .rtc = BOARD_HAS_RTC,
        .battery = BOARD_HAS_BATTERY,
        .power_off = BOARD_HAS_PWR_BUTTON,
        .display_type = BOARD_DISPLAY_EPD ? "epaper" : "lcd",
        .display_w = BOARD_DISP_W,
        .display_h = BOARD_DISP_H,
        .toolbar_h = BOARD_TOOLBAR_H,
        .display_colors = BOARD_DISPLAY_EPD ? "black,white,yellow,red" : "rgb565",
        .display_desc = BOARD_DISPLAY_DESC,
        .sd_bus = BOARD_SD_BUS_DESC,
    };
    return &caps;
}

// ---- shared PSRAM budget ----

static portMUX_TYPE s_psram_mux = portMUX_INITIALIZER_UNLOCKED;
static size_t s_psram_used;

// Reserve bytes of the shared budget; fails (never waits) when the reservation would exceed
// BOARD_PSRAM_SHARED_BUDGET. Callers decide whether to retry (image jobs) or answer 503 (MCP).
bool board_psram_take(size_t bytes)
{
    bool ok = true;
    portENTER_CRITICAL(&s_psram_mux);
    if (BOARD_PSRAM_SHARED_BUDGET > 0 && s_psram_used + bytes > (size_t)BOARD_PSRAM_SHARED_BUDGET) {
        ok = false;
    } else {
        s_psram_used += bytes;
    }
    portEXIT_CRITICAL(&s_psram_mux);
    return ok;
}

// Return a reservation; clamps at 0 so an unbalanced give cannot wrap the counter.
void board_psram_give(size_t bytes)
{
    portENTER_CRITICAL(&s_psram_mux);
    s_psram_used = s_psram_used >= bytes ? s_psram_used - bytes : 0;
    portEXIT_CRITICAL(&s_psram_mux);
}

size_t board_psram_in_use(void)
{
    portENTER_CRITICAL(&s_psram_mux);
    const size_t n = s_psram_used;
    portEXIT_CRITICAL(&s_psram_mux);
    return n;
}

#if BOARD_HAS_PWR_BUTTON
void board_power_init(void)
{
    // A deep sleep entered from power-off holds these pads (latch low, rails off).
    gpio_hold_dis(BOARD_VBAT_HOLD);
    gpio_hold_dis(BOARD_EPD_PWR);
    gpio_hold_dis(BOARD_AUDIO_PWR);
    gpio_deep_sleep_hold_dis();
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

// Both rails are switched by active-low enables (low = powered).
void board_epd_power(bool on)   { gpio_set_level(BOARD_EPD_PWR, on ? 0 : 1); }
void board_audio_power(bool on) { gpio_set_level(BOARD_AUDIO_PWR, on ? 0 : 1); }

// Rails off, latch low, then hold all three pads so the levels stay put, also through deep
// sleep (board_power_init() releases the holds on the next boot).
void board_power_release(void)
{
    board_epd_power(false);
    board_audio_power(false);
    gpio_set_level(BOARD_VBAT_HOLD, 0);
    gpio_hold_en(BOARD_EPD_PWR);
    gpio_hold_en(BOARD_AUDIO_PWR);
    gpio_hold_en(BOARD_VBAT_HOLD);
    gpio_deep_sleep_hold_en();
    ESP_LOGW(TAG, "battery latch released (GPIO%d low)", BOARD_VBAT_HOLD);
}
#else
void board_power_init(void)
{
    // No battery latch and no switched rails: only release pad holds of an earlier deep sleep.
    gpio_deep_sleep_hold_dis();
}
#endif

// ---- shutdown hooks ----

static struct {
    const char *name;
    board_shutdown_fn_t fn;
    void *arg;
} s_hooks[BOARD_SHUTDOWN_HOOKS_MAX];
static int s_hook_count;
static portMUX_TYPE s_hook_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_hooks_ran;

esp_err_t board_shutdown_register(const char *name, board_shutdown_fn_t fn, void *arg)
{
    if (fn == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_OK;
    portENTER_CRITICAL(&s_hook_mux);
    if (s_hook_count < BOARD_SHUTDOWN_HOOKS_MAX) {
        s_hooks[s_hook_count].name = name ? name : "?";
        s_hooks[s_hook_count].fn = fn;
        s_hooks[s_hook_count].arg = arg;
        s_hook_count++;
    } else {
        err = ESP_ERR_NO_MEM;
    }
    portEXIT_CRITICAL(&s_hook_mux);
    return err;
}

// The once-flag and count are read under the lock; the hooks themselves run outside it,
// because they may block (spinlocks must not be held across blocking calls).
void board_shutdown_run(void)
{
    portENTER_CRITICAL(&s_hook_mux);
    const bool ran = s_hooks_ran;
    s_hooks_ran = true;
    const int n = s_hook_count;
    portEXIT_CRITICAL(&s_hook_mux);
    if (ran) {
        return;
    }
    for (int i = n - 1; i >= 0; i--) {
        ESP_LOGI(TAG, "shutdown: %s", s_hooks[i].name);
        s_hooks[i].fn(s_hooks[i].arg);
    }
}

#if BOARD_HAS_BATTERY
// Lazily creates the ADC1 one-shot unit and a curve-fitting calibration on the first call,
// then returns the calibrated reading scaled by the board's resistor divider.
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
#else
int board_battery_mv(void)
{
    return -1;
}
#endif

// ---- I2C ----
#if BOARD_HAS_I2C

// I2C0 master bus, created once by board_i2c_init() (idempotent); devices are added by their
// drivers.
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
#else
esp_err_t board_i2c_init(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

i2c_master_bus_handle_t board_i2c_bus(void)
{
    return NULL;
}
#endif

// ---- Buttons ----

// Polling every 20 ms debounces the buttons without interrupts: a press must last at least
// BTN_SHORT_MIN to count, BTN_LONG_MS of holding sends the long event once.
#define BTN_POLL_MS   20
#define BTN_SHORT_MIN 50
#define BTN_LONG_MS   3000

typedef struct {
    gpio_num_t pin;
    bool armed;        // seen released at least once
    bool down;
    bool long_sent;
    int held_ms;
} btn_state_t;

#if BOARD_HAS_PWR_BUTTON
static btn_state_t s_btn[] = { { .pin = BOARD_BTN_BOOT }, { .pin = BOARD_BTN_PWR } };
#define BTN_MASK ((1ULL << BOARD_BTN_BOOT) | (1ULL << BOARD_BTN_PWR))
#else
static btn_state_t s_btn[] = { { .pin = BOARD_BTN_BOOT } };
#define BTN_MASK (1ULL << BOARD_BTN_BOOT)
#endif
#define BTN_COUNT ((int)(sizeof s_btn / sizeof s_btn[0]))
static board_btn_cb_t s_btn_cb;

// Instant level read (active low), no debouncing.
bool board_button_held(gpio_num_t button)
{
    return gpio_get_level(button) == 0;
}

// esp_timer callback: per button, wait until it is seen released once (armed), then track
// press time and emit SHORT on release or LONG once while still held.
static void btn_poll(void *arg)
{
    (void)arg;
    for (int i = 0; i < BTN_COUNT; i++) {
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

// Configures the button pins as inputs with pull-ups and starts the periodic poll timer.
// Only one callback is supported: a second call returns ESP_ERR_INVALID_STATE.
esp_err_t board_buttons_start(board_btn_cb_t cb)
{
    if (s_btn_cb != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const gpio_config_t in = {
        .pin_bit_mask = BTN_MASK,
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

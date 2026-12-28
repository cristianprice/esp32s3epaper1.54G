// ST7789 LCD over SPI2 with esp_lcd (see lcd_st7789.h). Orientation and window as in the
// esp32SnmpEmulator GEEK port: colour inversion on, MADCTL MV|MX (swap_xy + mirror x), RAM gap
// BOARD_LCD_X_GAP x BOARD_LCD_Y_GAP.
#include "lcd_st7789.h"

#include "board.h"
#if BOARD_DISPLAY_LCD
#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// Memory: only the 7.5 KB strip buffer is internal DMA-capable RAM, the SPI DMA source; the
// caller's frame can sit anywhere (PSRAM) because it is copied and byte-swapped strip by strip.
// Locking: s_lock serialises lcd_show() callers (one frame at a time); s_done is given from
// the SPI transaction-done ISR so the copy into s_strip never overwrites a strip still being
// transmitted.

static const char *TAG = "lcd";

#define LCD_HOST     SPI2_HOST
#define STRIP_ROWS   16                                // 240 x 16 x 2 = 7.5 KB internal DMA
#define STRIP_PX     (BOARD_DISP_W * STRIP_ROWS)

static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_done;      // a strip has left the DMA buffer
static SemaphoreHandle_t s_lock;
static uint16_t *s_strip;

// Colour-transfer-done callback (ISR context, so IRAM and FromISR only): the strip buffer is
// free again. Returns whether a higher-priority task was woken.
static bool IRAM_ATTR on_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *e, void *ctx)
{
    (void)io;
    (void)e;
    (void)ctx;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_done, &woken);
    return woken == pdTRUE;
}

void lcd_backlight(bool on)
{
    gpio_set_level(BOARD_LCD_BL, on ? 1 : 0);
}

// Rows y..y+n-1 from `fb` (CPU-order RGB565, or NULL = black).
static esp_err_t send_rows(esp_lcd_panel_handle_t panel, const uint16_t *fb, int y, int n)
{
    const int px = BOARD_DISP_W * n;
    if (fb) {
        const uint16_t *src = fb + (size_t)y * BOARD_DISP_W;
        for (int i = 0; i < px; i++) {
            const uint16_t c = src[i];
            s_strip[i] = (uint16_t)((c >> 8) | (c << 8));   // the panel wants big-endian
        }
    } else {
        memset(s_strip, 0, (size_t)px * 2);
    }
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, 0, y, BOARD_DISP_W, y + n, s_strip);
    if (err == ESP_OK && xSemaphoreTake(s_done, pdMS_TO_TICKS(500)) != pdTRUE) {
        err = ESP_ERR_TIMEOUT;
    }
    return err;
}

// Whole frame in STRIP_ROWS strips (the last one shorter: 135 = 8 x 16 + 7). NULL = black.
static esp_err_t send_frame(esp_lcd_panel_handle_t panel, const uint16_t *fb)
{
    for (int y = 0; y < BOARD_DISP_H; y += STRIP_ROWS) {
        const int n = y + STRIP_ROWS > BOARD_DISP_H ? BOARD_DISP_H - y : STRIP_ROWS;
        const esp_err_t err = send_rows(panel, fb, y, n);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

esp_err_t lcd_show(const uint8_t *fb)
{
    if (s_panel == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const esp_err_t err = send_frame(s_panel, (const uint16_t *)fb);
    xSemaphoreGive(s_lock);
    return err;
}

// Undoes a partial lcd_init() in reverse order, so that a later call can start again from a
// clean state (the SPI bus freed, no stale handles or semaphores).
static void lcd_cleanup(esp_lcd_panel_handle_t panel, esp_lcd_panel_io_handle_t io, bool bus)
{
    if (panel) {
        esp_lcd_panel_del(panel);
    }
    if (io) {
        esp_lcd_panel_io_del(io);
    }
    if (bus) {
        spi_bus_free(LCD_HOST);
    }
    if (s_lock) {
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
    }
    if (s_done) {
        vSemaphoreDelete(s_done);
        s_done = NULL;
    }
    heap_caps_free(s_strip);
    s_strip = NULL;
}

// Order: backlight off, buffers, SPI bus, panel IO, ST7789 reset/init and
// orientation, a black frame, display on, then backlight on. s_panel is published only when
// everything succeeded (lcd_show() refuses until then); any failure releases what was
// created, so lcd_init() may simply be called again.
esp_err_t lcd_init(void)
{
    if (s_panel != NULL) {
        return ESP_OK;
    }
    const gpio_config_t bl = { .pin_bit_mask = 1ULL << BOARD_LCD_BL, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&bl);
    lcd_backlight(false);

    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_panel_io_handle_t io = NULL;
    bool bus_ok = false;
    s_strip = heap_caps_malloc(STRIP_PX * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_done = xSemaphoreCreateBinary();
    s_lock = xSemaphoreCreateMutex();
    esp_err_t err = s_strip && s_done && s_lock ? ESP_OK : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        const spi_bus_config_t bus = {
            .mosi_io_num = BOARD_LCD_MOSI, .miso_io_num = -1, .sclk_io_num = BOARD_LCD_SCLK,
            .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = STRIP_PX * sizeof(uint16_t),
        };
        err = spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO);
        bus_ok = err == ESP_OK;
    }
    if (err == ESP_OK) {
        const esp_lcd_panel_io_spi_config_t ioc = {
            .dc_gpio_num = BOARD_LCD_DC, .cs_gpio_num = BOARD_LCD_CS, .pclk_hz = BOARD_LCD_PCLK_HZ,
            .lcd_cmd_bits = 8, .lcd_param_bits = 8, .spi_mode = 0, .trans_queue_depth = 2,
            .on_color_trans_done = on_done,
        };
        err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &ioc, &io);
        if (err != ESP_OK) {
            io = NULL;
        }
    }
    if (err == ESP_OK) {
        const esp_lcd_panel_dev_config_t pc = {
            .reset_gpio_num = BOARD_LCD_RST, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB, .bits_per_pixel = 16,
        };
        err = esp_lcd_new_panel_st7789(io, &pc, &panel);
        if (err != ESP_OK) {
            panel = NULL;
        }
    }
    if (err == ESP_OK) err = esp_lcd_panel_reset(panel);
    if (err == ESP_OK) err = esp_lcd_panel_init(panel);
    if (err == ESP_OK) err = esp_lcd_panel_invert_color(panel, true);
    if (err == ESP_OK) err = esp_lcd_panel_swap_xy(panel, true);
    if (err == ESP_OK) err = esp_lcd_panel_mirror(panel, true, false);
    if (err == ESP_OK) err = esp_lcd_panel_set_gap(panel, BOARD_LCD_X_GAP, BOARD_LCD_Y_GAP);
    if (err == ESP_OK) err = send_frame(panel, NULL);
    if (err == ESP_OK) err = esp_lcd_panel_disp_on_off(panel, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ST7789 init failed: %s", esp_err_to_name(err));
        lcd_cleanup(panel, io, bus_ok);
        return err;
    }
    s_panel = panel;
    lcd_backlight(true);
    ESP_LOGI(TAG, "ST7789 %dx%d ready (SPI %d MHz)", BOARD_DISP_W, BOARD_DISP_H, BOARD_LCD_PCLK_HZ / 1000000);
    return ESP_OK;
}
#endif  // BOARD_DISPLAY_LCD

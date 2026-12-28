// Waveshare 1.54" e-Paper (G) driver; see epd_1in54g.h.
//
// Compiled only on boards with BOARD_DISPLAY_EPD (board.h); on the ESP32-S3-GEEK the file is
// empty and display_svc drives the ST7789 LCD (lcd_st7789) instead.
//
// Bus: SPI2_HOST at 20 MHz, mode 0, write only; CS and DC are plain GPIOs driven by this file.
// The frame may be in PSRAM: it is copied through s_dma, a CHUNK-byte DMA-capable internal
// buffer, and sent with polling transactions.
//
// Threading: s_lock serialises whole refresh cycles, so epd_show() and epd_show_color() may be
// called from any task; a second caller waits for the running cycle (~20 s). The frame-buffer
// helpers only touch the caller's buffer and take no lock.
#include "epd_1in54g.h"

#include <string.h>
#include "board.h"
#if BOARD_DISPLAY_EPD
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "epd";

#define BUSY_TIMEOUT_MS 60000
#define CHUNK           1000   // internal DMA bounce buffer; the frame itself may be in PSRAM

static spi_device_handle_t s_spi;
static uint8_t *s_dma;          // CHUNK bytes, DMA-capable internal RAM
static SemaphoreHandle_t s_lock;

// Sends len bytes in CHUNK-sized pieces through the DMA bounce buffer.
static esp_err_t spi_write(const uint8_t *data, size_t len)
{
    while (len > 0) {
        const size_t n = len > CHUNK ? CHUNK : len;
        memcpy(s_dma, data, n);
        spi_transaction_t t = { .length = n * 8, .tx_buffer = s_dma };
        esp_err_t err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) {
            return err;
        }
        data += n;
        len -= n;
    }
    return ESP_OK;
}

// DC low: a command byte. DC high (send_data): its parameters or frame data. CS framed by hand.
static esp_err_t send_cmd(uint8_t cmd)
{
    gpio_set_level(BOARD_EPD_DC, 0);
    gpio_set_level(BOARD_EPD_CS, 0);
    esp_err_t err = spi_write(&cmd, 1);
    gpio_set_level(BOARD_EPD_CS, 1);
    return err;
}

static esp_err_t send_data(const uint8_t *data, size_t len)
{
    gpio_set_level(BOARD_EPD_DC, 1);
    gpio_set_level(BOARD_EPD_CS, 0);
    esp_err_t err = spi_write(data, len);
    gpio_set_level(BOARD_EPD_CS, 1);
    return err;
}

// Command with constant parameters; returns from the calling function on error.
#define CMD(c, ...) do { \
        static const uint8_t d_[] = { __VA_ARGS__ }; \
        esp_err_t e_ = send_cmd(c); \
        if (e_ == ESP_OK) { e_ = send_data(d_, sizeof d_); } \
        if (e_ != ESP_OK) { return e_; } \
    } while (0)

// Returns from the calling function when x fails.
#define TRY(x) do { esp_err_t e_ = (x); if (e_ != ESP_OK) { return e_; } } while (0)

// Waits for BUSY to go high (low means the controller is busy) after a 10 ms initial delay,
// polling every 20 ms. ESP_ERR_TIMEOUT after BUSY_TIMEOUT_MS.
static esp_err_t wait_idle(void)
{
    vTaskDelay(pdMS_TO_TICKS(10));
    for (int ms = 0; gpio_get_level(BOARD_EPD_BUSY) == 0; ms += 20) {
        if (ms >= BUSY_TIMEOUT_MS) {
            ESP_LOGE(TAG, "busy timeout");
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return ESP_OK;
}

// Hardware reset pulse (low for 20 ms); this also wakes the controller from deep sleep.
static void hw_reset(void)
{
    gpio_set_level(BOARD_EPD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(BOARD_EPD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(BOARD_EPD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
}

esp_err_t epd_bus_init(void)
{
    if (s_spi != NULL) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    s_dma = heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (s_lock == NULL || s_dma == NULL) {
        return ESP_ERR_NO_MEM;
    }

    // Control lines low while the panel is unpowered, so they do not back-feed it.
    gpio_set_level(BOARD_EPD_RST, 0);
    gpio_set_level(BOARD_EPD_DC, 0);
    gpio_set_level(BOARD_EPD_CS, 0);
    const gpio_config_t out = {
        .pin_bit_mask = (1ULL << BOARD_EPD_RST) | (1ULL << BOARD_EPD_DC) | (1ULL << BOARD_EPD_CS),
        .mode = GPIO_MODE_OUTPUT,
    };
    TRY(gpio_config(&out));
    const gpio_config_t in = {
        .pin_bit_mask = 1ULL << BOARD_EPD_BUSY,
        .mode = GPIO_MODE_INPUT,
    };
    TRY(gpio_config(&in));

    const spi_bus_config_t bus = {
        .mosi_io_num = BOARD_EPD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = BOARD_EPD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = CHUNK,   // matches the bounce buffer
    };
    const spi_device_interface_config_t dev = {
        .clock_speed_hz = 20 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = -1, // CS driven manually so command/data framing is explicit
        .queue_size = 1,
    };
    TRY(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));
    return spi_bus_add_device(SPI2_HOST, &dev, &s_spi);
}

// Reset and init sequence from Waveshare's example (0x4D and 0xE9 are used there without
// documentation), then power on (0x04) and wait for BUSY.
static esp_err_t panel_init(void)
{
    gpio_set_level(BOARD_EPD_CS, 1);
    hw_reset();
    CMD(0x4D, 0x78);
    CMD(0x00, 0x0F, 0x29);                                 // panel setting
    CMD(0x06, 0x0D, 0x12, 0x30, 0x20, 0x19, 0x2A, 0x22);   // booster soft start
    CMD(0x50, 0x37);                                       // VCOM / data interval
    CMD(0x61, EPD_WIDTH >> 8, EPD_WIDTH & 0xFF,            // resolution
              EPD_HEIGHT >> 8, EPD_HEIGHT & 0xFF);
    CMD(0xE9, 0x01);
    CMD(0x30, 0x08);                                       // PLL
    TRY(send_cmd(0x04));                                   // power on
    return wait_idle();
}

// Power off (0x02), then deep sleep (0x07 with check code 0xA5). Deep sleep is sent even if the
// power-off wait timed out; the power-off error is returned.
static esp_err_t panel_sleep(void)
{
    CMD(0x02, 0x00); // power off
    esp_err_t err = wait_idle();
    CMD(0x07, 0xA5); // deep sleep
    return err;
}

// Panel supply on, with 10 ms to settle before the reset.
static void rail_on(void)
{
    board_epd_power(true);
    vTaskDelay(pdMS_TO_TICKS(10));
}

// Supply off, then the control lines low so they do not back-feed the unpowered panel.
static void rail_off(void)
{
    board_epd_power(false);
    gpio_set_level(BOARD_EPD_RST, 0);
    gpio_set_level(BOARD_EPD_DC, 0);
    gpio_set_level(BOARD_EPD_CS, 0);
}

// 0x10 starts the frame data, 0x12 refreshes the panel. Without buf the screen is filled with one
// colour: color * 0x55 repeats the 2-bit code in all four pixels of a byte, sent row by row.
static esp_err_t refresh(const uint8_t *buf, int color)
{
    TRY(panel_init());
    TRY(send_cmd(0x10));
    if (buf != NULL) {
        TRY(send_data(buf, EPD_BUF_LEN));
    } else {
        uint8_t row[EPD_ROW_LEN];
        memset(row, color * 0x55, sizeof row);
        for (int y = 0; y < EPD_HEIGHT; y++) {
            TRY(send_data(row, sizeof row));
        }
    }
    CMD(0x12, 0x00); // display refresh
    return wait_idle();
}

// One full power cycle under s_lock. The rail is switched off on every path; the refresh error
// wins over the sleep error.
static esp_err_t cycle(const uint8_t *buf, int color)
{
    TRY(epd_bus_init());
    xSemaphoreTake(s_lock, portMAX_DELAY);
    rail_on();
    esp_err_t err = refresh(buf, color);
    esp_err_t err2 = panel_sleep();
    rail_off();
    xSemaphoreGive(s_lock);
    return err != ESP_OK ? err : err2;
}

esp_err_t epd_show(const uint8_t *buf)
{
    return cycle(buf, 0);
}

esp_err_t epd_show_color(epd_color_t color)
{
    return cycle(NULL, color);
}

void epd_buf_fill(uint8_t *buf, epd_color_t color)
{
    memset(buf, color * 0x55, EPD_BUF_LEN);
}

// Out-of-range coordinates are ignored.
void epd_buf_set_pixel(uint8_t *buf, int x, int y, epd_color_t color)
{
    if (x < 0 || y < 0 || x >= EPD_WIDTH || y >= EPD_HEIGHT) {
        return;
    }
    uint8_t *b = &buf[y * EPD_ROW_LEN + x / 4];
    const int shift = 6 - 2 * (x % 4);
    *b = (*b & ~(0x3 << shift)) | (color << shift);
}

// Out-of-range coordinates read as white.
epd_color_t epd_buf_get_pixel(const uint8_t *buf, int x, int y)
{
    if (x < 0 || y < 0 || x >= EPD_WIDTH || y >= EPD_HEIGHT) {
        return EPD_WHITE;
    }
    return (epd_color_t)((buf[y * EPD_ROW_LEN + x / 4] >> (6 - 2 * (x % 4))) & 0x3);
}

// Clipped to the screen pixel by pixel through epd_buf_set_pixel().
void epd_buf_fill_rect(uint8_t *buf, int x, int y, int w, int h, epd_color_t color)
{
    for (int j = y; j < y + h; j++) {
        for (int i = x; i < x + w; i++) {
            epd_buf_set_pixel(buf, i, j, color);
        }
    }
}
#endif  // BOARD_DISPLAY_EPD

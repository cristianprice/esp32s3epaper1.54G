#include "epd_1in54g.h"

#include <string.h>
#include "board.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "epd";
static spi_device_handle_t s_spi;

#define BUSY_TIMEOUT_MS 60000

static void spi_write(const uint8_t *data, size_t len)
{
    while (len > 0) {
        const size_t n = len > 4000 ? 4000 : len;
        spi_transaction_t t = { .length = n * 8, .tx_buffer = data };
        ESP_ERROR_CHECK(spi_device_polling_transmit(s_spi, &t));
        data += n;
        len -= n;
    }
}

static void send_cmd(uint8_t cmd)
{
    gpio_set_level(BOARD_EPD_DC, 0);
    gpio_set_level(BOARD_EPD_CS, 0);
    spi_write(&cmd, 1);
    gpio_set_level(BOARD_EPD_CS, 1);
}

static void send_data(const uint8_t *data, size_t len)
{
    gpio_set_level(BOARD_EPD_DC, 1);
    gpio_set_level(BOARD_EPD_CS, 0);
    spi_write(data, len);
    gpio_set_level(BOARD_EPD_CS, 1);
}

#define CMD(c, ...) do { \
        static const uint8_t d_[] = { __VA_ARGS__ }; \
        send_cmd(c); \
        send_data(d_, sizeof d_); \
    } while (0)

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

static void hw_reset(void)
{
    gpio_set_level(BOARD_EPD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(BOARD_EPD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(BOARD_EPD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
}

esp_err_t epd_wake(void)
{
    hw_reset();
    CMD(0x4D, 0x78);
    CMD(0x00, 0x0F, 0x29);                                 // panel setting
    CMD(0x06, 0x0D, 0x12, 0x30, 0x20, 0x19, 0x2A, 0x22);   // booster soft start
    CMD(0x50, 0x37);                                       // VCOM / data interval
    CMD(0x61, EPD_WIDTH >> 8, EPD_WIDTH & 0xFF,            // resolution
              EPD_HEIGHT >> 8, EPD_HEIGHT & 0xFF);
    CMD(0xE9, 0x01);
    CMD(0x30, 0x08);                                       // PLL
    send_cmd(0x04);                                        // power on
    return wait_idle();
}

esp_err_t epd_init(void)
{
    board_epd_power(true);
    vTaskDelay(pdMS_TO_TICKS(10));

    const gpio_config_t out = {
        .pin_bit_mask = (1ULL << BOARD_EPD_RST) | (1ULL << BOARD_EPD_DC) | (1ULL << BOARD_EPD_CS),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&out));
    gpio_set_level(BOARD_EPD_CS, 1);

    const gpio_config_t in = {
        .pin_bit_mask = 1ULL << BOARD_EPD_BUSY,
        .mode = GPIO_MODE_INPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&in));

    const spi_bus_config_t bus = {
        .mosi_io_num = BOARD_EPD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = BOARD_EPD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    const spi_device_interface_config_t dev = {
        .clock_speed_hz = 20 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = -1, // CS driven manually so command/data framing is explicit
        .queue_size = 1,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &dev, &s_spi));

    return epd_wake();
}

static esp_err_t refresh(void)
{
    CMD(0x12, 0x00);
    return wait_idle();
}

esp_err_t epd_display(const uint8_t *buf)
{
    send_cmd(0x10);
    send_data(buf, EPD_BUF_LEN);
    return refresh();
}

esp_err_t epd_clear(epd_color_t color)
{
    uint8_t row[EPD_WIDTH / 4];
    memset(row, color * 0x55, sizeof row);
    send_cmd(0x10);
    for (int y = 0; y < EPD_HEIGHT; y++) {
        send_data(row, sizeof row);
    }
    return refresh();
}

void epd_sleep(void)
{
    CMD(0x02, 0x00); // power off
    wait_idle();
    CMD(0x07, 0xA5); // deep sleep; needs epd_wake() afterwards
}

void epd_buf_fill(uint8_t *buf, epd_color_t color)
{
    memset(buf, color * 0x55, EPD_BUF_LEN);
}

void epd_buf_set_pixel(uint8_t *buf, int x, int y, epd_color_t color)
{
    if (x < 0 || y < 0 || x >= EPD_WIDTH || y >= EPD_HEIGHT) {
        return;
    }
    uint8_t *b = &buf[y * (EPD_WIDTH / 4) + x / 4];
    const int shift = 6 - 2 * (x % 4);
    *b = (*b & ~(0x3 << shift)) | (color << shift);
}

void epd_buf_fill_rect(uint8_t *buf, int x, int y, int w, int h, epd_color_t color)
{
    for (int j = y; j < y + h; j++) {
        for (int i = x; i < x + w; i++) {
            epd_buf_set_pixel(buf, i, j, color);
        }
    }
}

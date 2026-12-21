idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       REQUIRES board epd_1in54g esp_psram spi_flash esp_timer nvs_flash)

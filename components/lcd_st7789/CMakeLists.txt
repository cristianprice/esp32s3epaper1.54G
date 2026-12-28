# ST7789 SPI LCD (LCD board profiles); compiles to nothing on the e-paper board.
idf_component_register(SRCS "lcd_st7789.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES board esp_lcd esp_driver_spi esp_driver_gpio)

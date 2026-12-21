idf_component_register(SRCS "epd_1in54g.c"
                       INCLUDE_DIRS "include"
                       REQUIRES board
                       PRIV_REQUIRES esp_driver_spi)

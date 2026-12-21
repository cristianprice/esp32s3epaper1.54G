idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       REQUIRES board display_svc sensors sys_info esp_psram spi_flash nvs_flash)

idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       REQUIRES board display_svc sensors sys_info net_services wifi_manager
                                esp_psram esp_timer spi_flash nvs_flash)

idf_component_register(SRCS "device_api.c" "rest.c"
                       INCLUDE_DIRS "include"
                       REQUIRES json
                       PRIV_REQUIRES http_server wifi_manager net_services sensors sys_info display_svc power
                                     esp_app_format esp_timer esp_psram spi_flash esp_hw_support heap)

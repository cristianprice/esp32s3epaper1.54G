idf_component_register(SRCS "device_api.c" "rest.c" "sd_api.c" "ftp_api.c" "mem_api.c"
                       INCLUDE_DIRS "include"
                       REQUIRES json
                       PRIV_REQUIRES http_server wifi_manager net_services sensors sys_info display_svc power sd_service ftp_server
                                     esp_app_format esp_timer esp_psram spi_flash esp_hw_support heap)

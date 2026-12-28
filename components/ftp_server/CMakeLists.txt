idf_component_register(SRCS "ftp_server.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES board sd_service wifi_manager lwip nvs_flash esp_timer)

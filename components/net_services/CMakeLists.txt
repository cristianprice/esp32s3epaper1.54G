idf_component_register(SRCS "net_services.c" "rtc_pcf85063.c"
                       INCLUDE_DIRS "include"
                       REQUIRES wifi_manager board
                       PRIV_REQUIRES display_svc esp_netif esp_timer nvs_flash lwip)

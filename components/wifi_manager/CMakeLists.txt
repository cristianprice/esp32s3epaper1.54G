# Wi-Fi manager (station or open soft-AP, exclusive) on top of the standard esp_wifi API.
# Ported from esp32_mcp.
idf_component_register(SRCS "wifi_manager.c"
                            "wifi_store.c"
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "priv_include"
                       REQUIRES esp_wifi esp_netif
                       PRIV_REQUIRES esp_event esp_timer esp_hw_support nvs_flash freertos log)

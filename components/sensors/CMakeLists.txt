# SHTC3 temperature / humidity sensor (only started when BOARD_HAS_SHTC3).
idf_component_register(SRCS "sensors.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES board nvs_flash esp_timer)

idf_component_register(SRCS "sensors.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES board nvs_flash esp_timer)

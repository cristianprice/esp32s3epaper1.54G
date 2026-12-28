# Power-off sequence (PWR button boards) and reset / wake cause strings.
idf_component_register(SRCS "power.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES board display_svc esp_driver_gpio esp_hw_support)

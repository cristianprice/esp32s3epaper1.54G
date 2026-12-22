idf_component_register(SRCS "sd_service.c" "sd_hooks.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES board fatfs sdmmc esp_driver_sdmmc esp_timer)

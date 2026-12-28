# SD card service: SDMMC + FATFS (sd_service.c) and write hooks (sd_hooks.c).
# board gives the pins (board.h) and the shutdown hook.
idf_component_register(SRCS "sd_service.c" "sd_hooks.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES board fatfs sdmmc esp_driver_sdmmc esp_timer)

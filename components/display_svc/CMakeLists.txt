idf_component_register(SRCS "display_svc.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES epd_1in54g gfx sys_info nvs_flash esp_app_format esp_timer)

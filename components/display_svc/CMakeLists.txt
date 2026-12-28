idf_component_register(SRCS "display_svc.c"
                       INCLUDE_DIRS "include"
                       REQUIRES board gfx image_codec sd_service
                       PRIV_REQUIRES epd_1in54g lcd_st7789 sys_info nvs_flash esp_app_format esp_timer heap)

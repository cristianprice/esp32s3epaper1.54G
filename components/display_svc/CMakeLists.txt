idf_component_register(SRCS "display_svc.c"
                       INCLUDE_DIRS "include"
                       REQUIRES epd_1in54g image_codec sd_service
                       PRIV_REQUIRES gfx sys_info nvs_flash esp_app_format esp_timer heap)

idf_component_register(SRCS "http_server.c" "json_depth.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_http_server json
                       PRIV_REQUIRES heap freertos esp_timer)

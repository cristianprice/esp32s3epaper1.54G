# HTTP(S) device simulator (PLAN 13.2). port_posix.c and hs_port_posix.h are for the host
# tests in test/host/http_sim and are not built here.
idf_component_register(
    SRCS "hs_path.c" "hs_routes.c" "hs_serve.c" "hs_core.c" "hs_tls.c" "port_idf.c" "hs_server_idf.c"
    INCLUDE_DIRS "include"
    REQUIRES json
    PRIV_REQUIRES board sd_service esp_http_server esp_https_server mbedtls nvs_flash esp_timer esp_netif
                  esp_event heap freertos)

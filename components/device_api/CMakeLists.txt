# device_api: the REST routes and the service functions shared with the MCP tools.
# All sources build on every board; hardware a board lacks is gated at run time with
# board_caps() (501 "not available on this board"), not left out of the build.
idf_component_register(SRCS "device_api.c" "rest.c" "sd_api.c" "ftp_api.c" "mem_api.c" "display_api.c" "http_sim_api.c" "audio_api.c"
                            "snmp_api.c" "sim_snmp_api.c" "board_api.c"
                       INCLUDE_DIRS "include"
                       REQUIRES json display_svc http_server board
                       PRIV_REQUIRES http_server wifi_manager net_services sensors sys_info power sd_service ftp_server http_sim audio_svc
                                     image_codec esp_app_format esp_timer esp_psram spi_flash esp_hw_support heap lwip
                                     snmp_agent snmp_sim)

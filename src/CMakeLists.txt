# Main component: app_main (main.c) starts every service, so it requires all of them. The
# board-specific parts come from board.h (root CMakeLists.txt adds boards/<profile>/ to the
# include path), not from this list.
idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       REQUIRES board display_svc sensors sys_info net_services wifi_manager
                                http_server device_api web_ui mcp_server mcp_tools power sd_service ftp_server http_sim audio_svc snmp_agent
                                esp_psram esp_timer spi_flash nvs_flash)

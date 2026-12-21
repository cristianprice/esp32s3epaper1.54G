idf_component_register(SRCS "mcp_tools.c" "mcp_sd.c" "mcp_display.c" "mcp_http_sim.c" "mcp_audio.c"
                       INCLUDE_DIRS "include"
                       REQUIRES mcp_server
                       PRIV_REQUIRES device_api display_svc image_codec json sd_service mbedtls audio_svc)

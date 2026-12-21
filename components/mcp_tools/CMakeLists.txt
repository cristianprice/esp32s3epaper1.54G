idf_component_register(SRCS "mcp_tools.c" "mcp_sd.c" "mcp_display.c" "mcp_snmp.c"
                       INCLUDE_DIRS "include"
                       REQUIRES mcp_server
                       PRIV_REQUIRES device_api display_svc image_codec json sd_service mbedtls
                                     snmp_agent snmp_sim)

idf_component_register(SRCS "mcp_tools.c"
                       INCLUDE_DIRS "include"
                       REQUIRES mcp_server
                       PRIV_REQUIRES device_api json)

# MCP server (ported from esp32_mcp): Streamable HTTP transport + JSON-RPC 2.0 dispatch +
# tool registry.
#   mcp_http.c       POST/GET/DELETE /mcp on the shared 8080 http_server, PSRAM bodies
#   mcp_rpc.c        JSON-RPC parsing, batches, initialize/ping/tools/list/tools/call
#   mcp_registry.c   tool registry, result builders, argument helpers (public API)
#   mcp_mem.c        PSRAM-preferring allocator and cJSON hooks
# Requests are executed one at a time under a mutex (esp32_mcp used its cmd_queue).
idf_component_register(SRCS "mcp_http.c" "mcp_rpc.c" "mcp_registry.c" "mcp_mem.c"
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "priv_include"
                       REQUIRES json
                       PRIV_REQUIRES board http_server esp_http_server esp_app_format esp_timer
                                     esp_hw_support heap log freertos mbedtls)

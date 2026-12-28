// MCP tools of the device.
//
// Registration pattern: every service owns its tools. A component defines a static array of
// mcp_tool_t (name, description, JSON-schema string, handler) and registers it with
// mcp_tools_register_array() from its own *_register_mcp() function, called from main at boot.
// Handlers call the same service functions as the REST API (device_api), so web and MCP
// behave the same.
//
// This component registers the system, Wi-Fi, sensor, SD, display, HTTP simulator, audio and
// SNMP tools and sets the server instructions:
//   device_info, reboot, power_off, time_configure, wifi_status, wifi_scan, wifi_configure,
//   wifi_forget, sensor_read, sensor_history, sensor_set_calibration (mcp_tools.c)
//
// Boards: tools of hardware a board lacks (power_off and sensor_* on the ESP32-S3-GEEK) are
// registered with mcp_tools_register_array_if(..., available = false), following board_caps().
// Handlers run in the MCP server's request task, one call at a time.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "mcp_server.h"

#ifdef __cplusplus
extern "C" {
#endif

// Registers `count` tools; returns the first error (the others are still registered).
esp_err_t mcp_tools_register_array(const mcp_tool_t *tools, size_t count);
// Same, for tools of optional hardware: when !available they are still listed under the same
// names, with "NOT AVAILABLE ON THIS BOARD (<missing>)" in front of the description, and every
// call answers a tool error "not available on this board" (BOARD_NOT_AVAILABLE).
esp_err_t mcp_tools_register_array_if(const mcp_tool_t *tools, size_t count, bool available, const char *missing);

// Instructions text and the core tools listed above.
esp_err_t mcp_tools_register_core(void);
// sd_info, sd_list, sd_read, sd_write, sd_delete, sd_mkdir, sd_move, ftp_status,
// ftp_configure (mcp_sd.c).
esp_err_t mcp_tools_register_sd(void);
// display_status, display_set_image, display_get_image, display_draw, display_clear,
// display_show_status (mcp_display.c).
esp_err_t mcp_tools_register_display(void);
// http_sim_status, http_sim_select_profile, http_sim_list_routes, http_sim_set_route,
// http_sim_remove_route, http_sim_save, http_sim_discard, http_sim_configure,
// http_sim_tls_info, http_sim_test (mcp_http_sim.c).
esp_err_t mcp_tools_register_http_sim(void);

#ifdef __cplusplus
}
#endif

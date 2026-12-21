// Service functions shared by the REST API and the MCP tools, so both front ends behave the
// same. Each *_json() returns a new cJSON object the caller owns; actions return ESP_OK or an
// error with a readable message in `msg`.
//
// device_api_register_rest() installs the REST routes of this phase on http_server:
//   GET  /api/status                 everything on the Status tab
//   GET  /api/time                   UTC and local time, zone, source, last sync, RTC drift
//   POST /api/time                   {"tz": "<POSIX TZ string>"}
//   GET  /api/wifi                   Wi-Fi state and hostname
//   GET  /api/wifi/scan              nearby networks (blocks up to 15 s)
//   POST /api/wifi                   {"ssid","password","persist"} and/or {"hostname"}
//   DELETE /api/wifi                 forget the network, start the soft-AP
//   GET  /api/sensors                SHTC3 values
//   GET  /api/sensors/history        ?minutes=1..1440&points=2..1440
//   POST /api/sensors/calibration    {"temp_offset_c","rh_offset_pct"}
//   GET  /api/display                display state
//   POST /api/display/status         {"on": true|false} (omitted = toggle)
//   POST /api/reboot
//   GET /api/sd, GET /api/sd/list?path=&offset=&limit=, GET|PUT|DELETE /api/sd/file?path=,
//   POST /api/sd/mkdir {path,parents}, POST /api/sd/move {from,to}, POST /api/sd/mount {mount}
//                                    (sd_api.c; file transfers run in the async workers)
//   POST /api/power/off              {"wake_after_s": n} optional (tests: timer wake on USB)
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define API_APPLY_DELAY_MS 1000  // Wi-Fi changes and reboots wait so the reply leaves first

esp_err_t device_api_register_rest(void);   // also registers the SD routes
esp_err_t device_api_register_sd_rest(void);
esp_err_t device_api_register_ftp_rest(void);   // GET/POST /api/ftp
esp_err_t device_api_register_mem_rest(void);   // GET /api/sys/memory
cJSON *api_memory_json(void);                   // heaps per capability, task stack marks

cJSON *api_status_json(void);
cJSON *api_time_json(void);
esp_err_t api_set_tz(const char *posix_tz, char *msg, size_t len);
cJSON *api_wifi_json(void);
cJSON *api_sensors_json(void);
// Oldest first, averaged into at most max_points buckets.
cJSON *api_sensor_history_json(uint32_t minutes, uint32_t max_points);
cJSON *api_display_json(void);

// Blocks until the scan finishes (up to 15 s). *out = {"networks":[...]}.
esp_err_t api_wifi_scan(cJSON **out, char *msg, size_t len);
// Joins a network after API_APPLY_DELAY_MS. ssid 1..32 chars, password empty or 8..64.
// *out describes what happens next (expected address).
esp_err_t api_wifi_connect(const char *ssid, const char *password, bool persist, cJSON **out,
                           char *msg, size_t len);
esp_err_t api_wifi_forget(cJSON **out, char *msg, size_t len);
esp_err_t api_set_hostname(const char *hostname, char *msg, size_t len);

esp_err_t api_sensor_calibrate(double temp_offset_c, double rh_offset_pct, char *msg, size_t len);

// on: 1 = status screen, 0 = image screen, -1 = toggle.
void api_display_status(int on);

void api_reboot(uint32_t delay_ms);

// Starts the power-off sequence (see power.h). wake_after_s 0 = wake only by PWR.
esp_err_t api_power_off(const char *reason, uint32_t wake_after_s, char *msg, size_t len);
cJSON *api_power_json(void);

// ---- SD card (sd_api.c) ----
cJSON *api_sd_info_json(void);
// Directory listing {path, entries[{name,dir,size,mtime,modified}], total, offset, truncated};
// limit 0 = all. Errors are sd_service codes (sd_err_str()).
esp_err_t api_sd_list_json(const char *path, int offset, int limit, cJSON **out);
// HTTP status line for an sd_service error.
const char *api_sd_http_status(esp_err_t err);

// ---- FTP (ftp_api.c) ----
cJSON *api_ftp_json(void);
// Applies the fields present in `in`: enabled, read_only, pasv_min, pasv_max, idle_timeout_s.
esp_err_t api_ftp_configure(const cJSON *in, char *msg, size_t len);

#ifdef __cplusplus
}
#endif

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
//   GET  /api/display                display state, current image, last refresh, last image job
//   POST /api/display/status         {"on": true|false} (omitted = toggle)
//   POST /api/display/image, GET /api/display/preview, POST /api/display/clear,
//   POST /api/display/draw           (display_api.c; image work runs in the display's image task)
//   POST /api/reboot
//   GET /api/sd, GET /api/sd/list?path=&offset=&limit=, GET|PUT|DELETE /api/sd/file?path=,
//   POST /api/sd/mkdir {path,parents}, POST /api/sd/move {from,to}, POST /api/sd/mount {mount}
//                                    (sd_api.c; file transfers run in the async workers)
//   POST /api/power/off              {"wake_after_s": n} optional (tests: timer wake on USB)
//   GET|POST /api/ftp                (ftp_api.c) FTP server state and settings
//   GET  /api/sys/memory             (mem_api.c) heaps, sockets, task stack marks
//   /api/sim/http/...                (http_sim_api.c) HTTP(S) simulator management
// The audio and SNMP routes are registered by their own files (audio_api.c, snmp_api.c,
// sim_snmp_api.c).
//
// Per board: routes of hardware the board lacks stay registered but answer
// 501 {"error": "not available on this board"} (api_route(), board_caps()). On the GEEK
// (no SHTC3, no PWR button / battery latch) that is /api/sensors, /api/sensors/history,
// /api/sensors/calibration and /api/power/off. /api/status still has its "sensors" object,
// with "available": false. The display and SD routes exist on every board.
//
// Handlers run in the 8080 httpd task (internal stack) unless they are handed to the async
// workers with http_run_async() (PSRAM stacks: no NVS or flash access there).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "display_svc.h"
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

#define API_APPLY_DELAY_MS 1000  // Wi-Fi changes and reboots wait so the reply leaves first

// Registers all the routes above (SD, FTP, memory, display, HTTP simulator, then rest.c's own).
// Called once from app_main after http_server has started. Returns the first error, but tries
// every route.
esp_err_t device_api_register_rest(void);   // also registers the SD routes

// ---- board profile (board_api.c) ----
// "board" object of /api/status: id, name, model, display, sd_bus and the "features" map
// (audio, sensors, rtc, battery, power_off, display, sd).
cJSON *api_board_json(void);
// REST answer for hardware the board lacks: 501 {"error": "not available on this board"}.
esp_err_t api_not_available(httpd_req_t *req);
// http_server_route() with fn, or with api_not_available when !available.
esp_err_t api_route(const char *uri, httpd_method_t method, esp_err_t (*fn)(httpd_req_t *), bool available);
esp_err_t device_api_register_sd_rest(void);
esp_err_t device_api_register_ftp_rest(void);   // GET/POST /api/ftp
esp_err_t device_api_register_mem_rest(void);   // GET /api/sys/memory
cJSON *api_memory_json(void);                   // heaps per capability, task stack marks

// Everything on the Status tab: device, chip, board, uptime, time, memory, battery, power,
// sensors, wifi, display. NULL only if out of memory.
cJSON *api_status_json(void);
// Clock: source, UTC/local (null while unset), zone, last NTP sync; rtc_drift_s only on boards
// with an RTC.
cJSON *api_time_json(void);
// Sets and saves the POSIX TZ string. ESP_ERR_INVALID_ARG for a bad string (msg explains).
esp_err_t api_set_tz(const char *posix_tz, char *msg, size_t len);
// Wi-Fi mode, station and soft-AP state, power save, and the URLs the device answers at.
cJSON *api_wifi_json(void);
// SHTC3 reading and calibration. On boards without the sensor: {"available": false,
// "status": "not available", "error": "not available on this board"}.
cJSON *api_sensors_json(void);
// Oldest first, averaged into at most max_points buckets.
cJSON *api_sensor_history_json(uint32_t minutes, uint32_t max_points);
// Display state, current image, toolbar, last refresh and last image job. NULL if out of memory.
cJSON *api_display_json(void);

// Creates the Wi-Fi scan semaphores; called by device_api_register_rest() before any route or
// MCP tool can scan.
esp_err_t device_api_init(void);
// Blocks until the scan finishes (up to 15 s). *out = {"networks":[...]}. A caller arriving
// while a scan runs shares that scan's results ("shared": true).
esp_err_t api_wifi_scan(cJSON **out, char *msg, size_t len);
// Joins a network after API_APPLY_DELAY_MS. ssid 1..32 chars, password empty or 8..64.
// *out describes what happens next (expected address).
esp_err_t api_wifi_connect(const char *ssid, const char *password, bool persist, cJSON **out,
                           char *msg, size_t len);
// Forgets the saved network; the soft-AP starts after API_APPLY_DELAY_MS. *out has a message.
esp_err_t api_wifi_forget(cJSON **out, char *msg, size_t len);
// Sets and saves the hostname (also the mDNS name). ESP_ERR_INVALID_ARG for a bad name.
esp_err_t api_set_hostname(const char *hostname, char *msg, size_t len);

// Saves the offsets (temperature -20..20 C, humidity -30..30 %RH); ESP_ERR_INVALID_ARG outside.
// Only meaningful on boards with the SHTC3 (REST and MCP gate it with board_caps()->sensors).
esp_err_t api_sensor_calibrate(double temp_offset_c, double rh_offset_pct, char *msg, size_t len);

// on: 1 = status screen, 0 = image screen, -1 = toggle.
void api_display_status(int on);

// ---- display images (display_api.c) ----
esp_err_t device_api_register_display_rest(void);
// rotate, fit, dither from `in` (top level and/or an "options" object); defaults 0/fit/fs.
esp_err_t api_display_opts(const cJSON *in, img_opts_t *out, char *msg, size_t len);
bool api_display_parse_color(const char *s, gfx_color_t *out);   // see gfx_parse_color()
const char *api_display_color_name(gfx_color_t c, char *buf, size_t len);   // buf: >= 8 bytes
// HTTP status line for a display_svc error (ESP_ERR_TIMEOUT / NO_MEM = 503, and so on).
const char *api_display_http_status(esp_err_t err);
// A free name in /images for an upload: the base name of `name` (sanitised) or
// upload-YYYYMMDD-HHMMSS, with the extension of the format; "-1", "-2", ... if taken.
esp_err_t api_display_upload_path(const char *name, img_format_t fmt, char *out, size_t len);
// Image in memory: dry_run previews it; otherwise saves it under /images (api_display_upload_path)
// and shows it.
esp_err_t api_display_set_data(const uint8_t *data, size_t len, const char *name, const img_opts_t *o,
                               bool dry_run, display_result_t *res);
esp_err_t api_display_set_path(const char *path, const img_opts_t *o, bool dry_run, display_result_t *res);
// Draw operations from a JSON array ([{op:"text", x, y, text, size, color, bg}, ...]); text
// pointers point into `arr`. *ops is PSRAM (heap_caps_free).
esp_err_t api_display_parse_ops(const cJSON *arr, display_op_t **ops, size_t *n, char *msg, size_t len);
// api_display_json() plus "shown" (the file) and a refresh note.
cJSON *api_display_result_json(const display_result_t *res);

// Restarts the chip after delay_ms (an esp_timer), so the reply can leave first. Non-blocking;
// a second call restarts the countdown.
void api_reboot(uint32_t delay_ms);

// Starts the power-off sequence (see power.h). wake_after_s 0 = wake only by PWR.
// ESP_ERR_NOT_SUPPORTED (msg "not available on this board") on boards without power-off.
esp_err_t api_power_off(const char *reason, uint32_t wake_after_s, char *msg, size_t len);
// Reset reason, wake cause and whether a power-off is in progress.
cJSON *api_power_json(void);

// ---- SD card (sd_api.c) ----
// Mount state, file system, space, card identity and bus, plus the running transfers.
cJSON *api_sd_info_json(void);
// Directory listing {path, entries[{name,dir,size,mtime,modified}], total, offset, truncated};
// limit 0 = all. Errors are sd_service codes (sd_err_str()).
esp_err_t api_sd_list_json(const char *path, int offset, int limit, cJSON **out);
// HTTP status line for an sd_service error.
const char *api_sd_http_status(esp_err_t err);

// ---- FTP (ftp_api.c) ----
// Settings, running state, URL, active sessions and counters.
cJSON *api_ftp_json(void);
// Applies the fields present in `in`: enabled, read_only, pasv_min, pasv_max, idle_timeout_s.
esp_err_t api_ftp_configure(const cJSON *in, char *msg, size_t len);

// ---- HTTP(S) simulator (http_sim_api.c) ----
esp_err_t device_api_register_http_sim_rest(void);   // /api/sim/http/...
// Runs one management operation for REST and MCP: status, profile {name, force}, routes,
// set_route {route, index, insert}, remove_route {index | method+path}, save {force}, discard,
// config {http_enabled, https_enabled, http_port, https_port} (partial), tls, tls_regenerate,
// test {method, uri, accept_encoding, max_body}. Returns the HTTP status (200 = *out is the
// result, caller deletes it; otherwise err holds the message). `in` may be NULL.
int api_http_sim(const char *op, const cJSON *in, cJSON **out, char *err, size_t n);

#ifdef __cplusplus
}
#endif

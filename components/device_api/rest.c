// REST routes of the status, Wi-Fi, sensor, display and system services (see device_api.h).
// Thin handlers: parse the request, call the api_* service function (shared with MCP), map
// its esp_err_t to an HTTP status. They run in the 8080 httpd task.
//
// Per board: sensor routes are gated by board_caps()->sensors (SHTC3) and /api/power/off by
// board_caps()->power_off; on the GEEK all four answer 501 "not available on this board".
#include <stdio.h>
#include <string.h>
#include "board.h"
#include "device_api.h"
#include "http_server.h"
#include "power.h"
#include "sensors.h"

#define MSG_LEN 192

// Sends o as JSON; a NULL from a *_json() builder means out of memory.
static esp_err_t send_or_500(httpd_req_t *req, cJSON *o)
{
    if (o == NULL) {
        return http_send_error(req, "500 Internal Server Error", "out of memory");
    }
    return http_send_json(req, NULL, o);
}

// HTTP status line for the esp_err_t of a service function.
static const char *status_for(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_ARG: return "400 Bad Request";
    case ESP_ERR_INVALID_STATE: return "409 Conflict";
    case ESP_ERR_TIMEOUT: return "504 Gateway Timeout";
    default: return "500 Internal Server Error";
    }
}

// GET /api/status
static esp_err_t get_status(httpd_req_t *req)
{
    return send_or_500(req, api_status_json());
}

// GET /api/time
static esp_err_t get_time(httpd_req_t *req)
{
    return send_or_500(req, api_time_json());
}

// POST /api/time {"tz": "<POSIX TZ>"}: saves the zone, answers the new /api/time.
static esp_err_t post_time(httpd_req_t *req)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    const cJSON *tz = cJSON_GetObjectItem(body, "tz");
    char msg[MSG_LEN];
    esp_err_t err = cJSON_IsString(tz) ? api_set_tz(tz->valuestring, msg, sizeof msg) : ESP_ERR_INVALID_ARG;
    if (!cJSON_IsString(tz)) {
        snprintf(msg, sizeof msg, "expected {\"tz\": \"<POSIX TZ string>\"}");
    }
    cJSON_Delete(body);
    if (err != ESP_OK) {
        return http_send_error(req, status_for(err), "%s", msg);
    }
    return send_or_500(req, api_time_json());
}

// GET /api/wifi
static esp_err_t get_wifi(httpd_req_t *req)
{
    return send_or_500(req, api_wifi_json());
}

// GET /api/wifi/scan: blocks this httpd task for up to 15 s (504 on timeout). A request that
// arrives while a scan runs shares its results; 409 only if the Wi-Fi manager is busy.
static esp_err_t get_wifi_scan(httpd_req_t *req)
{
    char msg[MSG_LEN];
    cJSON *out;
    esp_err_t err = api_wifi_scan(&out, msg, sizeof msg);
    if (err != ESP_OK) {
        return http_send_error(req, status_for(err), "%s", msg);
    }
    return http_send_json(req, NULL, out);
}

// POST /api/wifi: {"ssid","password","persist"} joins a network; {"hostname"} renames; both
// may be combined. The change applies after API_APPLY_DELAY_MS so this reply still goes out.
static esp_err_t post_wifi(httpd_req_t *req)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;  // error already sent
    }
    char msg[MSG_LEN];
    const cJSON *host = cJSON_GetObjectItem(body, "hostname");
    const cJSON *ssid = cJSON_GetObjectItem(body, "ssid");
    if (!cJSON_IsString(host) && !cJSON_IsString(ssid)) {
        cJSON_Delete(body);
        return http_send_error(req, "400 Bad Request", "expected \"ssid\" (with \"password\") and/or \"hostname\"");
    }
    cJSON *out = NULL;
    esp_err_t err = ESP_OK;
    if (cJSON_IsString(host)) {
        err = api_set_hostname(host->valuestring, msg, sizeof msg);
    }
    if (err == ESP_OK && cJSON_IsString(ssid)) {
        const cJSON *pw = cJSON_GetObjectItem(body, "password");
        const cJSON *persist = cJSON_GetObjectItem(body, "persist");
        err = api_wifi_connect(ssid->valuestring, cJSON_IsString(pw) ? pw->valuestring : "",
                               !cJSON_IsFalse(persist), &out, msg, sizeof msg);
    }
    // Wipe the password from the parsed body before it is freed.
    if (cJSON_IsString(cJSON_GetObjectItem(body, "password"))) {
        char *p = cJSON_GetObjectItem(body, "password")->valuestring;
        memset(p, 0, strlen(p));
    }
    cJSON_Delete(body);
    if (err != ESP_OK) {
        return http_send_error(req, status_for(err), "%s", msg);
    }
    if (out == NULL) {
        out = api_wifi_json();
    }
    return send_or_500(req, out);
}

// DELETE /api/wifi: forget the network; the soft-AP starts after API_APPLY_DELAY_MS.
static esp_err_t delete_wifi(httpd_req_t *req)
{
    char msg[MSG_LEN];
    cJSON *out;
    esp_err_t err = api_wifi_forget(&out, msg, sizeof msg);
    if (err != ESP_OK) {
        return http_send_error(req, status_for(err), "%s", msg);
    }
    return http_send_json(req, NULL, out);
}

// GET /api/sensors (SHTC3 boards only)
static esp_err_t get_sensors(httpd_req_t *req)
{
    return send_or_500(req, api_sensors_json());
}

// GET /api/sensors/history?minutes=&points= (defaults 60 and 240; SHTC3 boards only)
static esp_err_t get_sensor_history(httpd_req_t *req)
{
    long minutes = 60, points = 240;
    http_query_int(req, "minutes", &minutes);
    http_query_int(req, "points", &points);
    if (minutes < 1 || minutes > SENSORS_HISTORY_LEN || points < 2 || points > SENSORS_HISTORY_LEN) {
        return http_send_error(req, "400 Bad Request", "minutes must be 1..%d and points 2..%d",
                               SENSORS_HISTORY_LEN, SENSORS_HISTORY_LEN);
    }
    return send_or_500(req, api_sensor_history_json((uint32_t)minutes, (uint32_t)points));
}

// POST /api/sensors/calibration: an omitted offset keeps its current value (SHTC3 boards only).
static esp_err_t post_calibration(httpd_req_t *req)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    const cJSON *t = cJSON_GetObjectItem(body, "temp_offset_c");
    const cJSON *rh = cJSON_GetObjectItem(body, "rh_offset_pct");
    if ((t && !cJSON_IsNumber(t)) || (rh && !cJSON_IsNumber(rh)) || (!t && !rh)) {
        cJSON_Delete(body);
        return http_send_error(req, "400 Bad Request", "expected numbers \"temp_offset_c\" and/or \"rh_offset_pct\"");
    }
    int32_t cur_t, cur_rh;
    sensors_get_calibration(&cur_t, &cur_rh);
    const double tv = t ? t->valuedouble : cur_t / 100.0;
    const double rv = rh ? rh->valuedouble : cur_rh / 100.0;
    cJSON_Delete(body);
    char msg[MSG_LEN];
    esp_err_t err = api_sensor_calibrate(tv, rv, msg, sizeof msg);
    if (err != ESP_OK) {
        return http_send_error(req, status_for(err), "%s", msg);
    }
    return send_or_500(req, api_sensors_json());
}

// GET /api/display
static esp_err_t get_display(httpd_req_t *req)
{
    return send_or_500(req, api_display_json());
}

// POST /api/display/status {"on": bool}: status screen or image screen; no "on" = toggle.
static esp_err_t post_display_status(httpd_req_t *req)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    const cJSON *on = cJSON_GetObjectItem(body, "on");
    api_display_status(cJSON_IsBool(on) ? cJSON_IsTrue(on) : -1);
    cJSON_Delete(body);
    return send_or_500(req, api_display_json());
}

// POST /api/reboot: answers first, restarts after API_APPLY_DELAY_MS.
static esp_err_t post_reboot(httpd_req_t *req)
{
    api_reboot(API_APPLY_DELAY_MS);
    return http_send_ok(req, "rebooting in 1 s");
}

// POST /api/power/off {"wake_after_s": n}: boards with a PWR button and battery latch only
// (other boards: 501 via api_route()). 409 if a power-off is already running.
static esp_err_t post_power_off(httpd_req_t *req)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    const cJSON *w = cJSON_GetObjectItem(body, "wake_after_s");
    const double wake = cJSON_IsNumber(w) ? w->valuedouble : 0;
    cJSON_Delete(body);
    char msg[MSG_LEN];
    esp_err_t err = (wake < 0 || wake > POWER_WAKE_AFTER_MAX_S) ? ESP_ERR_INVALID_ARG
                    : api_power_off("REST /api/power/off", (uint32_t)wake, msg, sizeof msg);
    if (err == ESP_ERR_INVALID_ARG) {
        snprintf(msg, sizeof msg, "wake_after_s must be 0..%d", POWER_WAKE_AFTER_MAX_S);
    }
    if (err != ESP_OK) {
        return http_send_error(req, status_for(err), "%s", msg);
    }
    return http_send_ok(req, msg);
}

// Registers the other files' routes first, then this table; returns the first error.
esp_err_t device_api_register_rest(void)
{
    esp_err_t ierr = device_api_init();
    if (ierr != ESP_OK) {
        return ierr;
    }
    // `available` false: the route answers 501 "not available on this board" (api_route()).
    const board_caps_t *b = board_caps();
    const struct {
        const char *uri;
        httpd_method_t method;
        esp_err_t (*fn)(httpd_req_t *);
        bool available;
    } routes[] = {
        { "/api/status", HTTP_GET, get_status, true },
        { "/api/time", HTTP_GET, get_time, true },
        { "/api/time", HTTP_POST, post_time, true },
        { "/api/wifi", HTTP_GET, get_wifi, true },
        { "/api/wifi/scan", HTTP_GET, get_wifi_scan, true },
        { "/api/wifi", HTTP_POST, post_wifi, true },
        { "/api/wifi", HTTP_DELETE, delete_wifi, true },
        { "/api/sensors", HTTP_GET, get_sensors, b->sensors },
        { "/api/sensors/history", HTTP_GET, get_sensor_history, b->sensors },
        { "/api/sensors/calibration", HTTP_POST, post_calibration, b->sensors },
        { "/api/display", HTTP_GET, get_display, true },
        { "/api/display/status", HTTP_POST, post_display_status, true },
        { "/api/reboot", HTTP_POST, post_reboot, true },
        { "/api/power/off", HTTP_POST, post_power_off, b->power_off },
    };
    esp_err_t first = device_api_register_sd_rest();
    if (first == ESP_OK) {
        first = device_api_register_ftp_rest();
    }
    if (first == ESP_OK) {
        first = device_api_register_mem_rest();
    }
    if (first == ESP_OK) {
        first = device_api_register_display_rest();
    }
    if (first == ESP_OK) {
        first = device_api_register_http_sim_rest();
    }
    for (size_t i = 0; i < sizeof routes / sizeof routes[0]; i++) {
        esp_err_t err = api_route(routes[i].uri, routes[i].method, routes[i].fn, routes[i].available);
        if (first == ESP_OK) {
            first = err;
        }
    }
    return first;
}

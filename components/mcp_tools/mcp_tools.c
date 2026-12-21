// Core MCP tools: system, Wi-Fi, sensors, display. Thin wrappers over device_api.
#include "mcp_tools.h"

#include <string.h>
#include "device_api.h"
#include "esp_log.h"

static const char *TAG = "mcp_tools";

#define MSG_LEN 192

esp_err_t mcp_tools_register_array(const mcp_tool_t *tools, size_t count)
{
    esp_err_t first = ESP_OK;
    for (size_t i = 0; i < count; i++) {
        esp_err_t err = mcp_server_register_tool(&tools[i]);
        if (err != ESP_OK && first == ESP_OK) {
            first = err;
        }
    }
    return first;
}

static esp_err_t json_or_oom(mcp_result_t *res, cJSON *o)
{
    if (o == NULL) {
        return mcp_result_error(res, "out of memory");
    }
    mcp_result_json(res, o);
    return ESP_OK;
}

// ---- system ----

static esp_err_t t_device_info(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    return json_or_oom(res, api_status_json());
}

static esp_err_t t_reboot(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    api_reboot(API_APPLY_DELAY_MS);
    mcp_result_text(res, "Rebooting in 1 s. The device is back after about 5 s (Wi-Fi reconnect).");
    return ESP_OK;
}

static esp_err_t t_power_off(const cJSON *args, mcp_result_t *res)
{
    if (!mcp_arg_bool(args, "confirm", false)) {
        return mcp_result_error(res, "This turns the device off (on battery it stays off until someone presses "
                                     "PWR; on USB it deep-sleeps until PWR is pressed). You lose this MCP "
                                     "connection. Call again with confirm=true.");
    }
    const int wake = mcp_arg_int(args, "wake_after_s", 0);
    if (wake < 0) {
        return mcp_result_error(res, "wake_after_s must be >= 0");
    }
    char msg[MSG_LEN];
    if (api_power_off("MCP power_off", (uint32_t)wake, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    mcp_result_text(res, "%s", msg);
    return ESP_OK;
}

// ---- time ----

static esp_err_t t_time_configure(const cJSON *args, mcp_result_t *res)
{
    const char *tz = mcp_arg_str(args, "tz", NULL);
    char msg[MSG_LEN];
    if (tz && api_set_tz(tz, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    return json_or_oom(res, api_time_json());
}

// ---- Wi-Fi ----

static esp_err_t t_wifi_status(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    return json_or_oom(res, api_wifi_json());
}

static esp_err_t t_wifi_scan(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    char msg[MSG_LEN];
    cJSON *out;
    if (api_wifi_scan(&out, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    mcp_result_json(res, out);
    return ESP_OK;
}

static esp_err_t t_wifi_configure(const cJSON *args, mcp_result_t *res)
{
    char msg[MSG_LEN];
    const char *host = mcp_arg_str(args, "hostname", NULL);
    const char *ssid = mcp_arg_str(args, "ssid", NULL);
    if (!host && !ssid) {
        return mcp_result_error(res, "Pass 'ssid' (and 'password') to join a network, and/or 'hostname'.");
    }
    if (host && api_set_hostname(host, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    if (!ssid) {
        return json_or_oom(res, api_wifi_json());
    }
    cJSON *out;
    if (api_wifi_connect(ssid, mcp_arg_str(args, "password", ""), mcp_arg_bool(args, "persist", true),
                         &out, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    mcp_result_json(res, out);
    return ESP_OK;
}

static esp_err_t t_wifi_forget(const cJSON *args, mcp_result_t *res)
{
    if (!mcp_arg_bool(args, "confirm", false)) {
        return mcp_result_error(res, "This disconnects the device from the network and starts its open "
                                     "soft-AP; you will lose this MCP connection. Call again with confirm=true.");
    }
    char msg[MSG_LEN];
    cJSON *out;
    if (api_wifi_forget(&out, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    mcp_result_json(res, out);
    return ESP_OK;
}

// ---- sensors ----

static esp_err_t t_sensor_read(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    return json_or_oom(res, api_sensors_json());
}

static esp_err_t t_sensor_history(const cJSON *args, mcp_result_t *res)
{
    const int minutes = mcp_arg_int(args, "minutes", 60);
    const int points = mcp_arg_int(args, "points", 60);
    if (minutes < 1 || minutes > 1440 || points < 2 || points > 120) {
        return mcp_result_error(res, "minutes must be 1..1440 and points 2..120");
    }
    return json_or_oom(res, api_sensor_history_json((uint32_t)minutes, (uint32_t)points));
}

static esp_err_t t_sensor_set_calibration(const cJSON *args, mcp_result_t *res)
{
    const cJSON *t = cJSON_GetObjectItem(args, "temp_offset_c");
    const cJSON *rh = cJSON_GetObjectItem(args, "rh_offset_pct");
    if (!cJSON_IsNumber(t) && !cJSON_IsNumber(rh)) {
        return mcp_result_error(res, "Pass temp_offset_c and/or rh_offset_pct (numbers).");
    }
    cJSON *cur = api_sensors_json();
    const cJSON *cal = cJSON_GetObjectItem(cur, "calibration");
    const double tv = cJSON_IsNumber(t) ? t->valuedouble : cJSON_GetObjectItem(cal, "temp_offset_c")->valuedouble;
    const double rv = cJSON_IsNumber(rh) ? rh->valuedouble : cJSON_GetObjectItem(cal, "rh_offset_pct")->valuedouble;
    cJSON_Delete(cur);
    char msg[MSG_LEN];
    if (api_sensor_calibrate(tv, rv, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    return json_or_oom(res, api_sensors_json());
}

// ---- display ----

static esp_err_t t_display_status(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    return json_or_oom(res, api_display_json());
}

static esp_err_t t_display_show_status(const cJSON *args, mcp_result_t *res)
{
    const cJSON *on = cJSON_GetObjectItem(args, "on");
    api_display_status(cJSON_IsBool(on) ? cJSON_IsTrue(on) : 1);
    cJSON *o = api_display_json();
    if (o) {
        cJSON_AddStringToObject(o, "note", "A refresh of the colour e-paper takes about 20 s.");
    }
    return json_or_oom(res, o);
}

static const mcp_tool_t TOOLS[] = {
    { "device_info",
      "Device state: board, chip, firmware, uptime, UTC time, memory (internal/PSRAM), battery "
      "(mV, %, USB), temperature and humidity, Wi-Fi and display.",
      "{\"type\":\"object\",\"properties\":{}}", t_device_info },
    { "reboot", "Reboots the device after 1 s.", "{\"type\":\"object\",\"properties\":{}}", t_reboot },
    { "power_off",
      "Powers the device off like a 3 s PWR press: draws a 'Powered off' page (about 21 s), then releases "
      "the battery latch. On USB power it deep-sleeps instead, woken by PWR (or by `wake_after_s`, meant for "
      "tests). Requires confirm=true.",
      "{\"type\":\"object\",\"properties\":{\"confirm\":{\"type\":\"boolean\"},"
      "\"wake_after_s\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":86400,"
      "\"description\":\"on USB only: also wake after this many seconds (0 = PWR only)\"}},"
      "\"required\":[\"confirm\"]}",
      t_power_off },
    { "time_configure",
      "Clock state: UTC and local time (with offset), POSIX time zone, source (sntp or rtc), last NTP "
      "sync and RTC drift. Pass `tz` (POSIX TZ string, saved) to change the zone; default Europe/Bucharest "
      "EET-2EEST,M3.5.0/3,M10.5.0/4. Without arguments it only reports.",
      "{\"type\":\"object\",\"properties\":{\"tz\":{\"type\":\"string\",\"maxLength\":63}}}",
      t_time_configure },
    { "wifi_status", "Wi-Fi mode (sta, ap, ap-fallback), station SSID/IP/RSSI, open soft-AP, hostname and URLs.",
      "{\"type\":\"object\",\"properties\":{}}", t_wifi_status },
    { "wifi_scan", "Scans for nearby networks (about 3 s): SSID, RSSI dBm, channel, security.",
      "{\"type\":\"object\",\"properties\":{}}", t_wifi_scan },
    { "wifi_configure",
      "Joins a Wi-Fi network (applied 1 s after the reply; this MCP connection drops if the address "
      "changes; the device is then at http://<hostname>.local:8080/mcp) and/or sets the hostname. Without "
      "an IP after 20 s the device falls back to its open soft-AP at 192.168.4.1.",
      "{\"type\":\"object\",\"properties\":{"
      "\"ssid\":{\"type\":\"string\",\"maxLength\":32},"
      "\"password\":{\"type\":\"string\",\"description\":\"empty for an open network, else 8..64 chars\"},"
      "\"persist\":{\"type\":\"boolean\",\"default\":true,\"description\":\"save across reboots\"},"
      "\"hostname\":{\"type\":\"string\",\"pattern\":\"^[a-z0-9]([a-z0-9-]{0,30}[a-z0-9])?$\"}}}",
      t_wifi_configure },
    { "wifi_forget",
      "Forgets the saved network and switches to the open soft-AP SimStation-154G-XXXX (192.168.4.1). "
      "Disconnects this client. Requires confirm=true.",
      "{\"type\":\"object\",\"properties\":{\"confirm\":{\"type\":\"boolean\"}},\"required\":[\"confirm\"]}",
      t_wifi_forget },
    { "sensor_read",
      "Current SHTC3 temperature (degC) and relative humidity (%), calibrated, with age in seconds.",
      "{\"type\":\"object\",\"properties\":{}}", t_sensor_read },
    { "sensor_history",
      "Temperature/humidity history (one averaged sample per minute since boot, max 24 h), downsampled "
      "to at most `points`. Points are [age_min, temperature_c, humidity_pct], oldest first.",
      "{\"type\":\"object\",\"properties\":{"
      "\"minutes\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":1440,\"default\":60},"
      "\"points\":{\"type\":\"integer\",\"minimum\":2,\"maximum\":120,\"default\":60}}}",
      t_sensor_history },
    { "sensor_set_calibration",
      "Sets calibration offsets added to the raw readings (saved). The sensor sits next to the ESP32-S3 "
      "and reads high, so the temperature offset is usually negative.",
      "{\"type\":\"object\",\"properties\":{"
      "\"temp_offset_c\":{\"type\":\"number\",\"minimum\":-20,\"maximum\":20},"
      "\"rh_offset_pct\":{\"type\":\"number\",\"minimum\":-30,\"maximum\":30}}}",
      t_sensor_set_calibration },
    { "display_status",
      "E-paper state: shown screen (image or status), toolbar contents (network, IP, battery), whether a "
      "refresh (about 20 s) is running.",
      "{\"type\":\"object\",\"properties\":{}}", t_display_status },
    { "display_show_status",
      "Shows (on=true, default) or leaves (on=false) the full-screen status page with SSID, IP, URLs and "
      "hostname. Returns at once; the panel refresh takes about 20 s.",
      "{\"type\":\"object\",\"properties\":{\"on\":{\"type\":\"boolean\",\"default\":true}}}",
      t_display_show_status },
};

esp_err_t mcp_tools_register_core(void)
{
    mcp_server_set_instructions(
        "You control SimStation-154G, a Waveshare ESP32-S3-ePaper-1.54G board with a 200x200 "
        "4-colour e-paper (black, white, yellow, red; a refresh takes about 20 s), an SHTC3 "
        "temperature/humidity sensor, a battery and an SD card (sd_* tools; paths relative to the card "
        "root). Call device_info first. Tool calls run one at "
        "a time. Wi-Fi changes apply 1 s after the reply and may move the device to a new "
        "address; it stays reachable as <hostname>.local (default simstation-154g.local) on port 8080.");
    esp_err_t err = mcp_tools_register_array(TOOLS, sizeof TOOLS / sizeof TOOLS[0]);
    ESP_LOGI(TAG, "%u core tools registered (%s)", (unsigned)(sizeof TOOLS / sizeof TOOLS[0]), esp_err_to_name(err));
    return err;
}

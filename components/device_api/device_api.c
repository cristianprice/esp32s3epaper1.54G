// Shared service functions for REST and MCP (see device_api.h): status, time, Wi-Fi,
// sensors, power and reboot. Called from the 8080 httpd task (REST) and the MCP task, both
// with internal stacks, so the NVS writes behind api_set_tz(), api_set_hostname(),
// api_wifi_connect() and api_sensor_calibrate() are safe here.
//
// Per board (board_caps()): without the SHTC3 api_sensors_json() reports "not available";
// rtc_drift_s is only reported with an RTC; api_power_off() answers "not available on this
// board" without the PWR button / battery latch (power_off_start() returns
// ESP_ERR_NOT_SUPPORTED). On the GEEK all three apply.
#include "device_api.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "display_svc.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "board.h"
#include "http_server.h"
#include "net_services.h"
#include "power.h"
#include "sensors.h"
#include "sys_info.h"
#include "wifi_manager.h"
#include "sdkconfig.h"

static const char *TAG = "api";

// Upper bound for one Wi-Fi scan; at most SCAN_MAX_APS networks are reported.
#define SCAN_TIMEOUT_MS 15000
#define SCAN_MAX_APS    32

// ---- helpers ----

static double c100(int32_t v)
{
    return v / 100.0;
}

static const char *chip_model(esp_chip_model_t m)
{
    return m == CHIP_ESP32S3 ? "ESP32-S3" : "ESP32";
}

// ---- status ----

// Short heap summary for /api/status (the full view is GET /api/sys/memory).
static cJSON *memory_json(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "internal_free", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(o, "internal_min", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(o, "internal_largest", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(o, "psram_total", heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(o, "psram_free", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(o, "psram_min", heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    return o;
}

cJSON *api_time_json(void)
{
    cJSON *o = cJSON_CreateObject();
    const net_time_source_t src = net_services_time_source();
    const time_t now = time(NULL);
    char buf[40];
    cJSON_AddStringToObject(o, "source", net_services_time_source_name(src));
    if (src != NET_TIME_NONE) {
        net_services_format_utc(now, buf, sizeof buf);
        cJSON_AddStringToObject(o, "utc", buf);
        net_services_format_local(now, buf, sizeof buf);
        cJSON_AddStringToObject(o, "local", buf);
        cJSON_AddNumberToObject(o, "epoch", (double)now);
    } else {
        cJSON_AddNullToObject(o, "utc");
        cJSON_AddNullToObject(o, "local");
    }
    cJSON_AddStringToObject(o, "tz", net_services_tz());
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(buf, sizeof buf, "%Z", &tm);
    cJSON_AddStringToObject(o, "tz_abbrev", buf);
    const time_t sync = net_services_last_sync_epoch();
    if (sync) {
        net_services_format_utc(sync, buf, sizeof buf);
        cJSON_AddStringToObject(o, "last_sync_utc", buf);
        net_services_format_local(sync, buf, sizeof buf);
        cJSON_AddStringToObject(o, "last_sync_local", buf);
        cJSON_AddNumberToObject(o, "last_sync_s_ago",
                                (double)((esp_timer_get_time() - net_services_last_sync_us()) / 1000000));
        if (board_caps()->rtc) {
            cJSON_AddNumberToObject(o, "rtc_drift_s", net_services_last_drift_s());
        }
    } else {
        cJSON_AddNullToObject(o, "last_sync_utc");
    }
    cJSON_AddStringToObject(o, "ntp_server", "pool.ntp.org");
    cJSON_AddNumberToObject(o, "ntp_interval_s", CONFIG_LWIP_SNTP_UPDATE_DELAY / 1000);
    cJSON_AddBoolToObject(o, "rtc_present", net_services_rtc_present());
    return o;
}

esp_err_t api_set_tz(const char *posix_tz, char *msg, size_t len)
{
    esp_err_t err = net_services_set_tz(posix_tz);
    if (err == ESP_ERR_INVALID_ARG) {
        snprintf(msg, len, "tz must be a POSIX TZ string of 1..%d printable characters, for example "
                 "\"%s\" (Europe/Bucharest) or \"UTC0\"", NET_TZ_MAX, NET_DEFAULT_TZ);
    } else if (err != ESP_OK) {
        snprintf(msg, len, "time zone not saved: %s", esp_err_to_name(err));
    }
    return err;
}

// Battery as sys_info reports it ("present": false on USB-only boards such as the GEEK).
static cJSON *battery_json(void)
{
    sys_battery_t b;
    sys_info_battery(&b);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "present", b.present);
    cJSON_AddBoolToObject(o, "valid", b.valid);
    cJSON_AddNumberToObject(o, "mv", b.mv);
    cJSON_AddNumberToObject(o, "percent", b.percent);
    cJSON_AddBoolToObject(o, "usb", b.usb);
    return o;
}

cJSON *api_status_json(void)
{
    cJSON *o = cJSON_CreateObject();
    const esp_app_desc_t *app = esp_app_get_description();

    cJSON *dev = cJSON_AddObjectToObject(o, "device");
    cJSON_AddStringToObject(dev, "name", BOARD_DEVICE_NAME);
    cJSON_AddStringToObject(dev, "board", BOARD_MODEL);
    cJSON_AddStringToObject(dev, "hostname", net_services_hostname());
    cJSON_AddStringToObject(dev, "firmware", app->version);
    cJSON_AddStringToObject(dev, "idf", esp_get_idf_version());
    char built[40];
    snprintf(built, sizeof built, "%s %s", app->date, app->time);
    cJSON_AddStringToObject(dev, "built", built);

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_BASE);
    char macs[18], rev[8];
    snprintf(macs, sizeof macs, MACSTR, MAC2STR(mac));
    snprintf(rev, sizeof rev, "v%d.%d", chip.revision / 100, chip.revision % 100);
    cJSON *c = cJSON_AddObjectToObject(o, "chip");
    cJSON_AddStringToObject(c, "model", chip_model(chip.model));
    cJSON_AddStringToObject(c, "revision", rev);
    cJSON_AddNumberToObject(c, "cores", chip.cores);
    cJSON_AddNumberToObject(c, "cpu_mhz", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    cJSON_AddNumberToObject(c, "flash_mb", flash >> 20);
    cJSON_AddNumberToObject(c, "psram_mb", esp_psram_get_size() >> 20);
    cJSON_AddStringToObject(c, "mac", macs);

    cJSON_AddItemToObject(o, "board", api_board_json());
    cJSON_AddNumberToObject(o, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddItemToObject(o, "time", api_time_json());
    cJSON_AddItemToObject(o, "memory", memory_json());
    cJSON_AddItemToObject(o, "battery", battery_json());
    cJSON_AddItemToObject(o, "power", api_power_json());
    cJSON_AddItemToObject(o, "sensors", api_sensors_json());
    cJSON_AddItemToObject(o, "wifi", api_wifi_json());
    cJSON_AddItemToObject(o, "display", api_display_json());
    return o;
}

// ---- Wi-Fi ----

cJSON *api_wifi_json(void)
{
    wifi_mgr_status_t st;
    wifi_manager_get_status(&st);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "mode", st.sta_fallback ? "ap-fallback" : wifi_manager_mode_name(st.mode));
    cJSON_AddStringToObject(o, "hostname", st.hostname);
    char mdns[48];
    snprintf(mdns, sizeof mdns, "%s.local", st.hostname);
    cJSON_AddStringToObject(o, "mdns", mdns);

    cJSON *sta = cJSON_AddObjectToObject(o, "station");
    cJSON_AddStringToObject(sta, "ssid", st.sta_ssid);
    cJSON_AddBoolToObject(sta, "connected", st.sta_connected);
    cJSON_AddBoolToObject(sta, "fallback_to_ap", st.sta_fallback);
    cJSON_AddStringToObject(sta, "ip", st.sta_ip);
    cJSON_AddStringToObject(sta, "netmask", st.sta_netmask);
    cJSON_AddStringToObject(sta, "gateway", st.sta_gw);
    if (st.sta_connected) {
        cJSON_AddNumberToObject(sta, "rssi", wifi_manager_rssi());
        cJSON_AddNumberToObject(sta, "channel", st.sta_channel);
    }
    cJSON_AddStringToObject(sta, "mac", st.sta_mac);
    wifi_mgr_ps_info_t ps;
    wifi_manager_ps_info(&ps);
    cJSON *pso = cJSON_AddObjectToObject(sta, "power_save");
    cJSON_AddStringToObject(pso, "mode", ps.mode);
    cJSON_AddBoolToObject(pso, "usb_override", ps.usb);
    cJSON_AddNumberToObject(pso, "holds", ps.holds);

    cJSON *ap = cJSON_AddObjectToObject(o, "ap");
    cJSON_AddBoolToObject(ap, "active", st.ap_active);
    cJSON_AddStringToObject(ap, "ssid", st.ap_ssid);
    cJSON_AddBoolToObject(ap, "open", true);
    cJSON_AddStringToObject(ap, "ip", st.ap_ip);
    cJSON_AddStringToObject(ap, "mac", st.ap_mac);
    cJSON_AddNumberToObject(ap, "clients", st.ap_clients);

    const char *ip = st.sta_connected ? st.sta_ip : st.ap_active ? st.ap_ip : NULL;
    if (ip) {
        char url[64];
        cJSON *u = cJSON_AddObjectToObject(o, "urls");
        snprintf(url, sizeof url, "http://%s:%d/", ip, NET_HTTP_PORT);
        cJSON_AddStringToObject(u, "web", url);
        snprintf(url, sizeof url, "http://%s:%d/mcp", ip, NET_HTTP_PORT);
        cJSON_AddStringToObject(u, "mcp", url);
        snprintf(url, sizeof url, "http://%s:%d/", mdns, NET_HTTP_PORT);
        cJSON_AddStringToObject(u, "web_mdns", url);
    }
    return o;
}

// Scan results are copied by the callback (wifi task) and read by the caller. A generation
// counter drops results of a scan whose caller already timed out. One scan runs at a time
// (mutex): a caller that arrives while a scan runs waits for it and shares its results
// (`finished` tells it that scan completed), instead of being refused or restarting it.
// The semaphores are created once in device_api_init(), before any route or tool exists.
static struct {
    SemaphoreHandle_t done;      // given by the callback of the current scan
    SemaphoreHandle_t mutex;     // held by the caller running a scan
    portMUX_TYPE lock;           // gen, running, finished, results
    uint32_t gen;
    uint32_t finished;           // completed scans (results valid for the last one)
    bool running;
    wifi_mgr_ap_info_t aps[SCAN_MAX_APS];
    size_t count;
    esp_err_t err;
} s_scan = { .lock = portMUX_INITIALIZER_UNLOCKED };

esp_err_t device_api_init(void)
{
    if (s_scan.mutex == NULL) {
        s_scan.done = xSemaphoreCreateBinary();
        s_scan.mutex = xSemaphoreCreateMutex();
    }
    return s_scan.done && s_scan.mutex ? ESP_OK : ESP_ERR_NO_MEM;
}

// Scan callback (wifi task): copies the results only if gen is still the current scan.
static void on_scan_done(const wifi_mgr_ap_info_t *aps, size_t count, esp_err_t err, void *ctx)
{
    const uint32_t gen = (uint32_t)(uintptr_t)ctx;
    const size_t n = count < SCAN_MAX_APS ? count : SCAN_MAX_APS;
    portENTER_CRITICAL(&s_scan.lock);
    const bool current = gen == s_scan.gen;
    if (current) {
        if (n) {
            memcpy(s_scan.aps, aps, n * sizeof *aps);
        }
        s_scan.count = n;
        s_scan.err = err;
        s_scan.finished++;
    }
    portEXIT_CRITICAL(&s_scan.lock);
    if (current) {
        xSemaphoreGive(s_scan.done);
    }
}

// Starts a scan and waits for its callback (s_scan.mutex held by the caller).
static esp_err_t run_scan(char *msg, size_t len)
{
    xSemaphoreTake(s_scan.done, 0);  // clear a late give from a timed-out scan
    portENTER_CRITICAL(&s_scan.lock);
    const uint32_t gen = ++s_scan.gen;
    s_scan.running = true;
    portEXIT_CRITICAL(&s_scan.lock);

    esp_err_t err = wifi_manager_scan(on_scan_done, (void *)(uintptr_t)gen);
    if (err == ESP_OK && xSemaphoreTake(s_scan.done, pdMS_TO_TICKS(SCAN_TIMEOUT_MS)) != pdTRUE) {
        err = ESP_ERR_TIMEOUT;
    }
    portENTER_CRITICAL(&s_scan.lock);
    s_scan.running = false;
    if (err == ESP_ERR_TIMEOUT) {
        s_scan.gen++;                // a late callback of this scan is dropped
    }
    portEXIT_CRITICAL(&s_scan.lock);
    if (err == ESP_ERR_INVALID_STATE) {
        snprintf(msg, len, "a scan is already in progress; retry in a few seconds");
    } else if (err == ESP_ERR_TIMEOUT) {
        snprintf(msg, len, "scan timed out after %d ms", SCAN_TIMEOUT_MS);
    } else if (err != ESP_OK) {
        snprintf(msg, len, "scan not started: %s", esp_err_to_name(err));
    }
    return err;
}

// Blocks the caller until the scan finishes (at most SCAN_TIMEOUT_MS for its own scan, or
// the rest of a running scan it joins). ESP_ERR_INVALID_STATE (409) only when the Wi-Fi
// manager itself is busy scanning for another reason.
esp_err_t api_wifi_scan(cJSON **out, char *msg, size_t len)
{
    *out = NULL;
    if (s_scan.mutex == NULL) {
        snprintf(msg, len, "Wi-Fi scan not initialised");
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&s_scan.lock);
    const bool joined = s_scan.running;
    const uint32_t seen = s_scan.finished;
    portEXIT_CRITICAL(&s_scan.lock);
    if (xSemaphoreTake(s_scan.mutex, pdMS_TO_TICKS(SCAN_TIMEOUT_MS + 2000)) != pdTRUE) {
        snprintf(msg, len, "a scan is already in progress; retry in a few seconds");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err;
    if (joined) {
        // the scan that was running when this caller arrived: its results, or its failure
        err = s_scan.finished != seen ? ESP_OK : ESP_ERR_TIMEOUT;
        if (err != ESP_OK) {
            snprintf(msg, len, "the running scan did not finish; retry in a few seconds");
        }
    } else {
        err = run_scan(msg, len);
    }
    if (err == ESP_OK && s_scan.err != ESP_OK) {
        err = s_scan.err;
        snprintf(msg, len, "scan failed: %s", esp_err_to_name(err));
    }
    cJSON *o = NULL;
    if (err == ESP_OK) {
        o = cJSON_CreateObject();
        cJSON *arr = cJSON_AddArrayToObject(o, "networks");
        for (size_t i = 0; i < s_scan.count; i++) {
            const wifi_mgr_ap_info_t *ap = &s_scan.aps[i];
            cJSON *n = cJSON_CreateObject();
            cJSON_AddStringToObject(n, "ssid", ap->ssid);
            cJSON_AddNumberToObject(n, "rssi", ap->rssi);
            cJSON_AddNumberToObject(n, "channel", ap->channel);
            cJSON_AddStringToObject(n, "auth", wifi_manager_auth_name(ap->auth));
            cJSON_AddItemToArray(arr, n);
        }
        if (joined) {
            cJSON_AddBoolToObject(o, "shared", true);
        }
    }
    xSemaphoreGive(s_scan.mutex);
    if (err == ESP_OK && o == NULL) {
        snprintf(msg, len, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    *out = o;
    return err;
}
esp_err_t api_wifi_connect(const char *ssid, const char *password, bool persist, cJSON **out,
                           char *msg, size_t len)
{
    *out = NULL;
    const size_t sl = ssid ? strlen(ssid) : 0;
    const size_t pl = password ? strlen(password) : 0;
    if (sl == 0 || sl > WIFI_MGR_SSID_MAX) {
        snprintf(msg, len, "ssid must be 1..%d characters", WIFI_MGR_SSID_MAX);
        return ESP_ERR_INVALID_ARG;
    }
    if (pl != 0 && (pl < WIFI_MGR_PASS_MIN || pl > WIFI_MGR_PASS_MAX)) {
        snprintf(msg, len, "password must be empty (open network) or %d..%d characters",
                 WIFI_MGR_PASS_MIN, WIFI_MGR_PASS_MAX);
        return ESP_ERR_INVALID_ARG;
    }
    // wifi_manager applies the change after API_APPLY_DELAY_MS; the copy holding the password
    // is wiped right after.
    wifi_mgr_config_t cfg;
    wifi_manager_get_config(&cfg);
    cfg.mode = WIFI_MGR_MODE_STA;
    snprintf(cfg.sta_ssid, sizeof cfg.sta_ssid, "%s", ssid);
    snprintf(cfg.sta_pass, sizeof cfg.sta_pass, "%s", pl ? password : "");
    esp_err_t err = wifi_manager_configure(&cfg, persist, API_APPLY_DELAY_MS);
    memset(&cfg, 0, sizeof cfg);
    if (err != ESP_OK) {
        snprintf(msg, len, "configuration rejected: %s", esp_err_to_name(err));
        return err;
    }
    wifi_mgr_status_t st;
    wifi_manager_get_status(&st);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddStringToObject(o, "ssid", ssid);
    cJSON_AddBoolToObject(o, "persist", persist);
    char url[64];
    snprintf(url, sizeof url, "http://%s.local:%d/", st.hostname, NET_HTTP_PORT);
    cJSON_AddStringToObject(o, "expected_url", url);
    char text[256];
    snprintf(text, sizeof text,
             "Joining '%s' in %d s. The new DHCP address is shown on the display toolbar; the device "
             "also answers at %s. Without an IP after %d s it falls back to the open soft-AP '%s' "
             "(http://192.168.4.1:%d/).",
             ssid, API_APPLY_DELAY_MS / 1000, url, CONFIG_WIFI_MGR_STA_TIMEOUT_S, st.ap_ssid, NET_HTTP_PORT);
    cJSON_AddStringToObject(o, "message", text);
    ESP_LOGI(TAG, "Wi-Fi connect to '%s' requested (persist=%d)", ssid, persist);
    *out = o;
    return ESP_OK;
}

esp_err_t api_wifi_forget(cJSON **out, char *msg, size_t len)
{
    *out = NULL;
    esp_err_t err = wifi_manager_forget(API_APPLY_DELAY_MS);
    if (err != ESP_OK) {
        snprintf(msg, len, "forget failed: %s", esp_err_to_name(err));
        return err;
    }
    wifi_mgr_status_t st;
    wifi_manager_get_status(&st);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    char text[200];
    snprintf(text, sizeof text,
             "Saved network forgotten. In %d s the device starts the open soft-AP '%s'; join it and "
             "open http://192.168.4.1:%d/.", API_APPLY_DELAY_MS / 1000, st.ap_ssid, NET_HTTP_PORT);
    cJSON_AddStringToObject(o, "message", text);
    cJSON_AddStringToObject(o, "ap_ssid", st.ap_ssid);
    *out = o;
    return ESP_OK;
}

esp_err_t api_set_hostname(const char *hostname, char *msg, size_t len)
{
    esp_err_t err = net_services_set_hostname(hostname);
    if (err == ESP_ERR_INVALID_ARG) {
        snprintf(msg, len, "hostname must be 1..%d characters of a-z, 0-9 and '-', not starting or "
                 "ending with '-'", WIFI_MGR_HOST_MAX);
    } else if (err != ESP_OK) {
        snprintf(msg, len, "hostname not saved: %s", esp_err_to_name(err));
    }
    return err;
}

// ---- sensors ----

static const char *sensor_status_name(sensors_status_t s)
{
    switch (s) {
    case SENSORS_OK: return "ok";
    case SENSORS_UNAVAILABLE: return "unavailable";
    default: return "init";
    }
}

// Board without the SHTC3: a fixed "not available" object, so /api/status keeps its shape.
cJSON *api_sensors_json(void)
{
    if (!board_caps()->sensors) {
        cJSON *n = cJSON_CreateObject();
        cJSON_AddBoolToObject(n, "available", false);
        cJSON_AddStringToObject(n, "status", "not available");
        cJSON_AddStringToObject(n, "error", BOARD_NOT_AVAILABLE);
        return n;
    }
    sensors_reading_t r;
    sensors_get(&r);
    int32_t t_off, rh_off;
    sensors_get_calibration(&t_off, &rh_off);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "available", true);
    cJSON_AddStringToObject(o, "status", sensor_status_name(r.status));
    if (r.updated_us) {
        cJSON_AddNumberToObject(o, "temperature_c", c100(r.temp_c100));
        cJSON_AddNumberToObject(o, "humidity_pct", c100(r.rh_c100));
        cJSON_AddNumberToObject(o, "age_s", (double)((esp_timer_get_time() - r.updated_us) / 1000000));
    } else {
        cJSON_AddNullToObject(o, "temperature_c");
        cJSON_AddNullToObject(o, "humidity_pct");
        cJSON_AddNullToObject(o, "age_s");
    }
    cJSON_AddNumberToObject(o, "period_s", SENSORS_PERIOD_MS / 1000);
    cJSON_AddNumberToObject(o, "reads", r.reads);
    cJSON_AddNumberToObject(o, "failures", r.failures);
    cJSON *cal = cJSON_AddObjectToObject(o, "calibration");
    cJSON_AddNumberToObject(cal, "temp_offset_c", c100(t_off));
    cJSON_AddNumberToObject(cal, "rh_offset_pct", c100(rh_off));
    return o;
}

// The history copy (SENSORS_HISTORY_LEN points) goes to PSRAM; the arguments are clamped.
cJSON *api_sensor_history_json(uint32_t minutes, uint32_t max_points)
{
    if (minutes < 1) {
        minutes = 1;
    }
    if (minutes > SENSORS_HISTORY_LEN) {
        minutes = SENSORS_HISTORY_LEN;
    }
    if (max_points < 2) {
        max_points = 2;
    }
    if (max_points > SENSORS_HISTORY_LEN) {
        max_points = SENSORS_HISTORY_LEN;
    }
    sensors_point_t *pts = heap_caps_malloc(SENSORS_HISTORY_LEN * sizeof *pts, MALLOC_CAP_SPIRAM);
    if (pts == NULL) {
        return NULL;
    }
    const size_t n = sensors_history(pts, SENSORS_HISTORY_LEN, minutes);
    const uint32_t now_min = (uint32_t)(esp_timer_get_time() / 60000000LL);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "minutes", minutes);
    cJSON_AddNumberToObject(o, "samples", (double)n);
    if (net_services_time_source() != NET_TIME_NONE) {
        cJSON_AddNumberToObject(o, "now_epoch", (double)time(NULL));
    }
    cJSON_AddStringToObject(o, "format", "[age_min, temperature_c, humidity_pct], oldest first");
    cJSON *arr = cJSON_AddArrayToObject(o, "points");
    // Average consecutive samples into at most max_points buckets.
    // per = ceil(n / max_points), at least 1 (n may be 0).
    const size_t per = (n + max_points - 1) / max_points ? (n + max_points - 1) / max_points : 1;
    for (size_t i = 0; i < n; i += per) {
        const size_t end = i + per < n ? i + per : n;
        int64_t t = 0, rh = 0;
        for (size_t k = i; k < end; k++) {
            t += pts[k].temp_c100;
            rh += pts[k].rh_c100;
        }
        const int32_t cnt = (int32_t)(end - i);
        cJSON *p = cJSON_CreateArray();
        cJSON_AddItemToArray(p, cJSON_CreateNumber(now_min - pts[end - 1].minute));
        cJSON_AddItemToArray(p, cJSON_CreateNumber(round((double)t / cnt) / 100.0));
        cJSON_AddItemToArray(p, cJSON_CreateNumber(round((double)rh / cnt) / 100.0));
        cJSON_AddItemToArray(arr, p);
    }
    heap_caps_free(pts);
    return o;
}

esp_err_t api_sensor_calibrate(double temp_offset_c, double rh_offset_pct, char *msg, size_t len)
{
    if (!isfinite(temp_offset_c) || !isfinite(rh_offset_pct) || fabs(temp_offset_c) > 20.0 ||
        fabs(rh_offset_pct) > 30.0) {
        snprintf(msg, len, "offsets out of range: temperature -20..20 C, humidity -30..30 %%RH");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = sensors_set_calibration((int32_t)lround(temp_offset_c * 100),
                                            (int32_t)lround(rh_offset_pct * 100));
    if (err != ESP_OK) {
        snprintf(msg, len, "calibration not saved: %s", esp_err_to_name(err));
    }
    return err;
}

// ---- system ----

// esp_timer callback of api_reboot().
static void reboot_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

cJSON *api_power_json(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "reset_reason", power_reset_reason());
    cJSON_AddStringToObject(o, "wake_cause", power_wake_cause());
    cJSON_AddBoolToObject(o, "powering_off", power_off_in_progress());
    return o;
}

esp_err_t api_power_off(const char *reason, uint32_t wake_after_s, char *msg, size_t len)
{
    esp_err_t err = power_off_start(reason, wake_after_s);
    switch (err) {
    case ESP_ERR_NOT_SUPPORTED:
        snprintf(msg, len, "%s", BOARD_NOT_AVAILABLE);
        break;
    // ESP_OK is only reached on boards with power-off, which is the e-paper board so far.
    case ESP_OK:
        snprintf(msg, len, "Powering off: the e-paper shows the power-off page (about 21 s), then the "
                 "battery latch is released. On USB power the device deep-sleeps instead%s.",
                 wake_after_s ? " and wakes by timer or PWR" : "; press PWR to wake it");
        break;
    case ESP_ERR_INVALID_STATE:
        snprintf(msg, len, "a power-off is already in progress");
        break;
    case ESP_ERR_INVALID_ARG:
        snprintf(msg, len, "wake_after_s must be 0..%d", POWER_WAKE_AFTER_MAX_S);
        break;
    default:
        snprintf(msg, len, "power-off failed: %s", esp_err_to_name(err));
        break;
    }
    return err;
}

void api_reboot(uint32_t delay_ms)
{
    // One timer, created on first use; if it cannot be created, restart at once.
    static esp_timer_handle_t t;
    if (t == NULL) {
        const esp_timer_create_args_t args = { .callback = reboot_cb, .name = "reboot" };
        if (esp_timer_create(&args, &t) != ESP_OK) {
            esp_restart();
        }
    }
    ESP_LOGW(TAG, "reboot in %lu ms", (unsigned long)delay_ms);
    esp_timer_stop(t);
    esp_timer_start_once(t, (uint64_t)delay_ms * 1000);
}

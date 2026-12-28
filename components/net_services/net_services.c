// Hostname, time zone, SNTP, RTC and mDNS around wifi_manager; see net_services.h.
//
// Tasks: the setters and init/start run on their callers' tasks (boot code, HTTP and MCP
// handlers). The SNTP sync callback runs in the lwIP tcpip thread; the RTC write it triggers
// runs on the esp_timer task, because the tcpip thread must not wait on I2C.
// net_services_on_wifi() runs on whatever task wifi_manager calls its listener from.
//
// State: plain statics, no mutex. The time-source and sync values shown in the status are
// volatile scalars written by the SNTP callback / RTC timer; the hostname and time-zone
// buffers are replaced in place by their setters after the NVS write succeeded.
#include "net_services.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "display_svc.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "mdns.h"
#include "nvs.h"
#include "rtc_pcf85063.h"
#include "sdkconfig.h"

static const char *TAG = "net";

#define NVS_NS        "net"
#define NVS_KEY_HOST  "host"
#define NVS_KEY_TZ    "tz"
#define SNTP_SERVER   "pool.ntp.org"

static char s_host[WIFI_MGR_HOST_MAX + 1] = NET_DEFAULT_HOSTNAME;
static volatile net_time_source_t s_time_src = NET_TIME_NONE;
static volatile int64_t s_last_sync_us;
static bool s_rtc_ok;                   // RTC answered at init
static bool s_mdns_up;                  // mdns_init() succeeded
static esp_timer_handle_t s_rtc_write_timer;  // one-shot: writes the RTC after an SNTP sync
static char s_tz[NET_TZ_MAX + 1] = NET_DEFAULT_TZ;
static volatile time_t s_last_sync_epoch;
static volatile int s_last_drift_s;     // RTC minus system clock at the last sync
static bool s_sntp_up;                  // esp_netif_sntp_init() succeeded

// ---- time ----

void net_services_format_utc(time_t t, char *buf, size_t len)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

// RFC 3339 local time: strftime's %z gives "+0200", which is split into "+02:00".
void net_services_format_local(time_t t, char *buf, size_t len)
{
    struct tm tm;
    localtime_r(&t, &tm);
    char off[8];
    strftime(off, sizeof off, "%z", &tm);  // "+0200"
    char base[24];
    strftime(base, sizeof base, "%Y-%m-%dT%H:%M:%S", &tm);
    snprintf(buf, len, "%s%.3s:%.2s", base, off, off + 3);
}

// Logs the current time in UTC and local time.
static void log_time(const char *what)
{
    char u[32], l[32];
    const time_t now = time(NULL);
    net_services_format_utc(now, u, sizeof u);
    net_services_format_local(now, l, sizeof l);
    ESP_LOGI(TAG, "%s: %s (local %s)", what, u, l);
}

// esp_timer task: the SNTP callback runs in the lwIP thread, which must not wait on I2C.
// After an SNTP sync: logs the RTC drift (RTC minus the just-synced system clock), writes the
// system time to the RTC and logs the read-back.
static void rtc_write_cb(void *arg)
{
    (void)arg;
    if (!s_rtc_ok) {
        return;
    }
    time_t rtc;
    const time_t now = time(NULL);
    if (rtc_pcf85063_get(&rtc) == ESP_OK) {
        s_last_drift_s = (int)(rtc - now);
        ESP_LOGI(TAG, "RTC drift vs NTP: %+d s", s_last_drift_s);
    } else {
        ESP_LOGI(TAG, "RTC had no valid time before this sync");
    }
    if (rtc_pcf85063_set(time(NULL)) == ESP_OK && rtc_pcf85063_get(&rtc) == ESP_OK) {
        char u[32];
        net_services_format_utc(rtc, u, sizeof u);
        ESP_LOGI(TAG, "RTC set from SNTP; read back %s (%+d s vs system clock)", u, (int)(rtc - time(NULL)));
    }
}

// SNTP sync callback (tcpip thread): records the sync and starts the RTC write timer (1 ms) so
// the I2C work happens on the esp_timer task.
static void on_sntp_sync(struct timeval *tv)
{
    (void)tv;
    s_time_src = NET_TIME_SNTP;
    s_last_sync_us = esp_timer_get_time();
    s_last_sync_epoch = time(NULL);
    log_time("SNTP sync");
    esp_timer_start_once(s_rtc_write_timer, 1000);
}

// Run through esp_netif_tcpip_exec(), so esp_sntp_restart() executes in the lwIP tcpip thread.
static esp_err_t sntp_restart_in_tcpip(void *ctx)
{
    (void)ctx;
    esp_sntp_restart();
    return ESP_OK;
}

time_t net_services_last_sync_epoch(void)
{
    return s_last_sync_epoch;
}

int net_services_last_drift_s(void)
{
    return s_last_drift_s;
}

// ---- time zone ----

// Rough POSIX TZ check: 1..NET_TZ_MAX printable ASCII characters without spaces, starting with
// a letter (the zone name) or '<' (a quoted name such as "<+03>-3"). The rules themselves are
// not parsed here.
static bool tz_valid(const char *tz)
{
    const size_t n = tz ? strlen(tz) : 0;
    if (n == 0 || n > NET_TZ_MAX || !((tz[0] >= 'A' && tz[0] <= 'Z') || (tz[0] >= 'a' && tz[0] <= 'z') || tz[0] == '<')) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (tz[i] < 0x21 || tz[i] > 0x7E) {
            return false;
        }
    }
    return true;
}

// Makes localtime() and friends use s_tz.
static void tz_apply(void)
{
    setenv("TZ", s_tz, 1);
    tzset();
}

void net_services_tz_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        char buf[sizeof s_tz];
        size_t len = sizeof buf;
        if (nvs_get_str(h, NVS_KEY_TZ, buf, &len) == ESP_OK && tz_valid(buf)) {
            snprintf(s_tz, sizeof s_tz, "%s", buf);
        }
        nvs_close(h);
    }
    tz_apply();
    ESP_LOGI(TAG, "time zone %s", s_tz);
}

const char *net_services_tz(void)
{
    return s_tz;
}

// Saves to NVS first; the new zone is applied only if the save succeeded.
esp_err_t net_services_set_tz(const char *posix_tz)
{
    if (!tz_valid(posix_tz)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, NVS_KEY_TZ, posix_tz);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        return err;
    }
    snprintf(s_tz, sizeof s_tz, "%s", posix_tz);
    tz_apply();
    log_time("time zone changed");
    return ESP_OK;
}

net_time_source_t net_services_time_source(void)
{
    return s_time_src;
}

const char *net_services_time_source_name(net_time_source_t src)
{
    switch (src) {
    case NET_TIME_RTC: return "rtc";
    case NET_TIME_SNTP: return "sntp";
    default: return "none";
    }
}

int64_t net_services_last_sync_us(void)
{
    return s_last_sync_us;
}

bool net_services_rtc_present(void)
{
    return s_rtc_ok;
}

// ---- hostname ----

const char *net_services_hostname(void)
{
    return s_host;
}

// Saves to NVS first, then applies to DHCP (wifi_manager) and mDNS, and refreshes the display's
// network line through net_services_on_wifi().
esp_err_t net_services_set_hostname(const char *hostname)
{
    if (!wifi_manager_hostname_valid(hostname)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, NVS_KEY_HOST, hostname);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        return err;
    }
    snprintf(s_host, sizeof s_host, "%s", hostname);
    wifi_manager_set_hostname(s_host);
    if (s_mdns_up) {
        mdns_hostname_set(s_host);
    }
    ESP_LOGI(TAG, "hostname set to %s", s_host);
    wifi_mgr_status_t st;
    wifi_manager_get_status(&st);
    net_services_on_wifi(&st, NULL);
    return ESP_OK;
}

// ---- display ----

void net_services_on_wifi(const wifi_mgr_status_t *st, void *ctx)
{
    (void)ctx;
    // A new station IP: resync the clock now (lwIP's SNTP then repeats hourly).
    static bool s_had_ip;
    const bool has_ip = st->mode == WIFI_MGR_MODE_STA && st->sta_connected;
    if (has_ip && !s_had_ip && s_sntp_up) {
        ESP_LOGI(TAG, "station up: SNTP resync");
        esp_netif_tcpip_exec(sntp_restart_in_tcpip, NULL);
    }
    s_had_ip = has_ip;
    if (st->sta_probe) {
        return;  // brief station retry from the fallback soft-AP: keep showing the AP
    }
    // Network line for the display: station SSID and IP, the soft-AP, or nothing.
    display_net_t n = { .mode = DISPLAY_NET_NONE };
    if (st->mode == WIFI_MGR_MODE_STA && st->sta_connected) {
        n.mode = DISPLAY_NET_STA;
        snprintf(n.ssid, sizeof n.ssid, "%s", st->sta_ssid);
        snprintf(n.ip, sizeof n.ip, "%s", st->sta_ip);
    } else if (st->ap_active) {
        n.mode = DISPLAY_NET_AP;
        snprintf(n.ssid, sizeof n.ssid, "%s", st->ap_ssid);
        snprintf(n.ip, sizeof n.ip, "%s", st->ap_ip);
    }
    snprintf(n.host, sizeof n.host, "%s", s_host);
    // A station that is connecting ends with an IP or the fallback soft-AP within the
    // fallback timeout: hold the display meanwhile, so a connect costs one refresh, not two.
    static bool s_connecting;
    const bool connecting = (st->mode == WIFI_MGR_MODE_STA && !st->sta_connected && st->sta_ssid[0]) ||
                            (st->mode == WIFI_MGR_MODE_AP && !st->ap_active);
    if (connecting && !s_connecting) {
        display_svc_hold_for_network((CONFIG_WIFI_MGR_STA_TIMEOUT_S + 5) * 1000);
    }
    s_connecting = connecting;
    display_svc_set_network(&n);
}

// ---- start ----

// Loads the hostname, creates the RTC write timer and sets the system clock from the RTC when it
// holds a valid time. A missing RTC or an invalid RTC time is not an error (ESP_OK); only a timer
// creation failure is returned. On a board without an RTC (BOARD_HAS_RTC 0, the ESP32-S3-GEEK)
// it returns ESP_OK right after creating the timer: the clock then comes from SNTP only.
esp_err_t net_services_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        char buf[sizeof s_host];
        size_t len = sizeof buf;
        if (nvs_get_str(h, NVS_KEY_HOST, buf, &len) == ESP_OK && wifi_manager_hostname_valid(buf)) {
            snprintf(s_host, sizeof s_host, "%s", buf);
        }
        nvs_close(h);
    }
    wifi_manager_set_hostname(s_host);

    const esp_timer_create_args_t targs = { .callback = rtc_write_cb, .name = "rtc_write" };
    esp_err_t err = esp_timer_create(&targs, &s_rtc_write_timer);
    if (err != ESP_OK) {
        return err;
    }

#if BOARD_HAS_RTC
    err = rtc_pcf85063_init();
#else
    err = ESP_ERR_NOT_SUPPORTED;   // no RTC on this board: the clock comes from NTP only
    ESP_LOGI(TAG, "no RTC on this board: time from NTP only");
    return ESP_OK;
#endif
    s_rtc_ok = err == ESP_OK;
    if (!s_rtc_ok) {
        ESP_LOGW(TAG, "RTC not available: %s", esp_err_to_name(err));
        return ESP_OK;
    }
    time_t t;
    err = rtc_pcf85063_get(&t);
    if (err == ESP_OK) {
        const struct timeval tv = { .tv_sec = t };
        settimeofday(&tv, NULL);
        s_time_src = NET_TIME_RTC;
        log_time("clock set from RTC");
    } else {
        ESP_LOGW(TAG, "RTC time not valid (%s): waiting for SNTP", esp_err_to_name(err));
    }
    return ESP_OK;
}

// Adds a service with at most one TXT item (none if txt_key is NULL).
esp_err_t net_services_mdns_add(const char *type, const char *proto, uint16_t port,
                                const char *txt_key, const char *txt_value)
{
    if (!s_mdns_up) {
        return ESP_ERR_INVALID_STATE;
    }
    mdns_txt_item_t txt = { .key = txt_key, .value = txt_value };
    return mdns_service_add(NULL, type, proto, port, txt_key ? &txt : NULL, txt_key ? 1 : 0);
}

// Starts mDNS (hostname, instance name, _http and _mcp services) and SNTP; both are tried even if
// the first fails. Returns the mDNS error if any, otherwise the SNTP one.
esp_err_t net_services_start(void)
{
    esp_err_t err = mdns_init();
    if (err == ESP_OK) {
        s_mdns_up = true;
        mdns_hostname_set(s_host);
        mdns_instance_name_set(BOARD_DEVICE_NAME);
        net_services_mdns_add("_http", "_tcp", NET_HTTP_PORT, "path", "/");
        net_services_mdns_add("_mcp", "_tcp", NET_HTTP_PORT, "path", "/mcp");
        ESP_LOGI(TAG, "mDNS: %s.local, _http._tcp and _mcp._tcp on %d", s_host, NET_HTTP_PORT);
    } else {
        ESP_LOGE(TAG, "mDNS init failed: %s", esp_err_to_name(err));
    }

    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(SNTP_SERVER);
    cfg.sync_cb = on_sntp_sync;
    esp_err_t serr = esp_netif_sntp_init(&cfg);
    s_sntp_up = serr == ESP_OK;
    if (serr != ESP_OK) {
        ESP_LOGE(TAG, "SNTP init failed: %s", esp_err_to_name(serr));
    }
    return err != ESP_OK ? err : serr;
}

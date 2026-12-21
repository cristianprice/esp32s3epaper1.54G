#include "net_services.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "display_svc.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "mdns.h"
#include "nvs.h"
#include "rtc_pcf85063.h"
#include "sdkconfig.h"

static const char *TAG = "net";

#define NVS_NS        "net"
#define NVS_KEY_HOST  "host"
#define SNTP_SERVER   "pool.ntp.org"

static char s_host[WIFI_MGR_HOST_MAX + 1] = NET_DEFAULT_HOSTNAME;
static volatile net_time_source_t s_time_src = NET_TIME_NONE;
static volatile int64_t s_last_sync_us;
static bool s_rtc_ok;
static bool s_mdns_up;
static esp_timer_handle_t s_rtc_write_timer;

// ---- time ----

static void log_time(const char *what)
{
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    char buf[32];
    strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    ESP_LOGI(TAG, "%s: %s", what, buf);
}

// esp_timer task: the SNTP callback runs in the lwIP thread, which must not wait on I2C.
static void rtc_write_cb(void *arg)
{
    (void)arg;
    if (s_rtc_ok && rtc_pcf85063_set(time(NULL)) == ESP_OK) {
        ESP_LOGI(TAG, "RTC set from SNTP");
    }
}

static void on_sntp_sync(struct timeval *tv)
{
    (void)tv;
    s_time_src = NET_TIME_SNTP;
    s_last_sync_us = esp_timer_get_time();
    log_time("SNTP sync");
    esp_timer_start_once(s_rtc_write_timer, 1000);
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
    if (st->sta_probe) {
        return;  // brief station retry from the fallback soft-AP: keep showing the AP
    }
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

    err = rtc_pcf85063_init();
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

esp_err_t net_services_mdns_add(const char *type, const char *proto, uint16_t port,
                                const char *txt_key, const char *txt_value)
{
    if (!s_mdns_up) {
        return ESP_ERR_INVALID_STATE;
    }
    mdns_txt_item_t txt = { .key = txt_key, .value = txt_value };
    return mdns_service_add(NULL, type, proto, port, txt_key ? &txt : NULL, txt_key ? 1 : 0);
}

esp_err_t net_services_start(void)
{
    esp_err_t err = mdns_init();
    if (err == ESP_OK) {
        s_mdns_up = true;
        mdns_hostname_set(s_host);
        mdns_instance_name_set("SimStation-154G");
        net_services_mdns_add("_http", "_tcp", NET_HTTP_PORT, "path", "/");
        net_services_mdns_add("_mcp", "_tcp", NET_HTTP_PORT, "path", "/mcp");
        ESP_LOGI(TAG, "mDNS: %s.local, _http._tcp and _mcp._tcp on %d", s_host, NET_HTTP_PORT);
    } else {
        ESP_LOGE(TAG, "mDNS init failed: %s", esp_err_to_name(err));
    }

    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(SNTP_SERVER);
    cfg.sync_cb = on_sntp_sync;
    esp_err_t serr = esp_netif_sntp_init(&cfg);
    if (serr != ESP_OK) {
        ESP_LOGE(TAG, "SNTP init failed: %s", esp_err_to_name(serr));
    }
    return err != ESP_OK ? err : serr;
}

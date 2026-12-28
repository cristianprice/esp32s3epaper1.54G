/**
 * @file wifi_manager.c
 * @brief Wi-Fi state machine: STA or soft-AP (exclusive), persistence, fallback, scan.
 *
 * The station and the soft-AP never run together. The only exception is a
 * scan requested in soft-AP mode: the driver needs the station interface to
 * scan, so it is enabled for the duration of the scan (never connecting) and
 * removed again afterwards.
 *
 * Execution contexts:
 *   - Public API (any task): validates input, copies state under s_mtx, and
 *     posts requests to s_queue. Never talks to the radio directly.
 *   - Event handler (default event loop task): tracks link/IP/AP-client state
 *     from WIFI_EVENT / IP_EVENT and starts station (re)connects.
 *   - Manager task (wifi_task): performs every operation that reconfigures the
 *     radio (apply, fallback, scan, retry) one at a time, in request order.
 *   - esp_timer callbacks: only post requests to the manager task.
 *
 * Listener callbacks are always invoked without s_mtx held, so listeners may
 * call back into this API.
 *
 * Logging (tag "wifi_mgr"): state changes, applied configs, fallbacks and scan
 * summaries at INFO; every failed driver call (WIFI_CALL) at WARN with the
 * expression and line; requests and raw driver events at DEBUG. Passwords are
 * never logged.
 *
 * Memory: the manager task is created with xTaskCreate (internal-RAM stack) on purpose: it
 * writes the configuration to NVS (wifi_store_save), and flash writes need an internal stack.
 * Scan records are taken from PSRAM first so that the Wi-Fi driver keeps its internal RAM.
 *
 * Boards: the code is the same on every board; the soft-AP name prefix comes from each
 * board's sdkconfig.defaults (CONFIG_WIFI_MGR_AP_SSID: "SimStation-154G" / "SimStation-GEEK").
 */
#include "wifi_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "wifi_store.h"

static const char *TAG = "wifi_mgr";

/* ---- Station power save ----------------------------------------------------------------
 * Policy: modem sleep (WIFI_PS_MIN_MODEM) only on battery with no perf hold; otherwise none.
 * Holds (transfers, live listen) are a refcount; USB power is an independent override. One
 * mutex serialises the decision and the driver call, so concurrent callers cannot leave the
 * driver in a stale mode. s_ps_applied is -1 while unknown (driver not started, call failed). */
static StaticSemaphore_t s_ps_mtx_buf;
static SemaphoreHandle_t s_ps_mtx;
static portMUX_TYPE s_ps_init_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_perf_holds;
static bool s_ps_usb;
static int s_ps_applied = -1;

/** Takes the power-save mutex, creating it on first use (callers may run before start). */
static void ps_lock(void)
{
    portENTER_CRITICAL(&s_ps_init_mux);
    if (s_ps_mtx == NULL) {
        s_ps_mtx = xSemaphoreCreateMutexStatic(&s_ps_mtx_buf);
    }
    portEXIT_CRITICAL(&s_ps_init_mux);
    xSemaphoreTake(s_ps_mtx, portMAX_DELAY);
}

/** Applies the policy; call with the ps lock held. @p force: also when unchanged. */
static void ps_apply_locked(bool force)
{
    const wifi_ps_type_t want = (s_perf_holds > 0 || s_ps_usb) ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM;
    if (!force && s_ps_applied == (int)want) {
        return;
    }
    const esp_err_t err = esp_wifi_set_ps(want);
    s_ps_applied = err == ESP_OK ? (int)want : -1;
    ESP_LOGD(TAG, "power save %s (holds %d, usb %d): %s", want == WIFI_PS_NONE ? "off" : "min-modem",
             s_perf_holds, s_ps_usb, esp_err_to_name(err));
}

void wifi_manager_perf_hold(bool on)
{
    ps_lock();
    s_perf_holds += on ? 1 : -1;
    if (s_perf_holds < 0) {
        s_perf_holds = 0;
    }
    ps_apply_locked(false);
    xSemaphoreGive(s_ps_mtx);
}

void wifi_manager_set_usb_power(bool usb)
{
    ps_lock();
    const bool changed = s_ps_usb != usb;
    s_ps_usb = usb;
    ps_apply_locked(false);
    const int applied = s_ps_applied;
    xSemaphoreGive(s_ps_mtx);
    if (changed) {
        ESP_LOGI(TAG, "%s power: station power save %s", usb ? "USB" : "battery",
                 applied == WIFI_PS_NONE ? "off" : applied == WIFI_PS_MIN_MODEM ? "min-modem" : "pending");
    }
}

void wifi_manager_ps_info(wifi_mgr_ps_info_t *out)
{
    ps_lock();
    out->holds = s_perf_holds;
    out->usb = s_ps_usb;
    out->mode = s_ps_applied == WIFI_PS_NONE ? "none" : s_ps_applied == WIFI_PS_MIN_MODEM ? "min_modem" : "unknown";
    xSemaphoreGive(s_ps_mtx);
}

#define STA_RETRY_FAST_MS    2000   /**< Delay between the first reconnect attempts. */
#define STA_RETRY_FAST_COUNT 5      /**< Attempts at the fast rate before slowing down. */
#define STA_RETRY_SLOW_MS    30000  /**< Later attempts: rare, as each one disturbs AP clients. */
#define SCAN_TIMEOUT_MS      15000  /**< Safety net if WIFI_EVENT_SCAN_DONE never arrives. */
#define SCAN_MAX_RECORDS     32     /**< Raw records fetched from the driver. */
#define QUEUE_LEN            6
#define TASK_STACK           4096
#define TASK_PRIO            5

/** Evaluates a driver call and logs it at WARN if it fails; returns the error. */
#define WIFI_CALL(expr) wifi_call_log((expr), #expr, __LINE__)

/** @brief Work items for the manager task. */
typedef enum {
    REQ_APPLY,         /**< Reconfigure the radio with req.cfg (optionally persist). */
    REQ_SCAN,          /**< Start a scan; result delivered through s_scan_cb. */
    REQ_SCAN_DONE,     /**< Driver finished scanning: collect results. */
    REQ_SCAN_TIMEOUT,  /**< Scan took too long: abort and report ESP_ERR_TIMEOUT. */
    REQ_STA_RETRY,     /**< Retry timer fired: attempt to (re)connect. */
    REQ_STA_TIMEOUT,   /**< Connect timeout: switch to the soft-AP as fallback. */
    REQ_PROBE,         /**< Fallback soft-AP: try the station again. */
} req_type_t;

typedef struct {
    req_type_t type;
    bool persist;          /**< REQ_APPLY: save to NVS before applying. */
    uint32_t delay_ms;     /**< REQ_APPLY: wait before applying. */
    wifi_mgr_config_t cfg; /**< REQ_APPLY: new configuration. */
} req_t;

static const char *const REQ_NAMES[] = {
    "APPLY", "SCAN", "SCAN_DONE", "SCAN_TIMEOUT", "STA_RETRY", "STA_TIMEOUT", "PROBE",
};

/* ---- State (shared fields are protected by s_mtx) ---------------------- */

static SemaphoreHandle_t s_mtx;
static QueueHandle_t s_queue;
static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static esp_timer_handle_t s_retry_timer;    /**< Posts REQ_STA_RETRY. */
static esp_timer_handle_t s_timeout_timer;  /**< Posts REQ_STA_TIMEOUT. */
static esp_timer_handle_t s_scan_timer;     /**< Posts REQ_SCAN_TIMEOUT. */
static esp_timer_handle_t s_probe_timer;    /**< Posts REQ_PROBE (periodic while in fallback). */
static char s_hostname[WIFI_MGR_HOST_MAX + 1] = "esp32";
static bool s_started;

static wifi_mgr_config_t s_cfg;  /**< Desired configuration (last applied). */
static wifi_mgr_status_t s_st;   /**< Live status reported to listeners. */
static int s_retry_count;        /**< Consecutive failed station attempts. */

static wifi_mgr_status_cb_t s_status_cb;
static void *s_status_ctx;

static bool s_scan_busy;              /**< A scan is pending or running. */
static bool s_scan_restore_ap;        /**< Switch back to AP-only after the scan. */
static wifi_mgr_scan_cb_t s_scan_cb;
static void *s_scan_ctx;

/* ---- Small helpers ----------------------------------------------------- */

static esp_err_t wifi_call_log(esp_err_t err, const char *expr, int line)
{
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s -> %s (line %d)", expr, esp_err_to_name(err), line);
    }
    return err;
}

static bool mode_has_sta(wifi_mgr_mode_t m) { return m == WIFI_MGR_MODE_STA; }
static bool mode_has_ap(wifi_mgr_mode_t m) { return m == WIFI_MGR_MODE_AP; }
static bool mode_valid(wifi_mgr_mode_t m) { return m == WIFI_MGR_MODE_STA || m == WIFI_MGR_MODE_AP; }

static wifi_mode_t to_driver_mode(wifi_mgr_mode_t m)
{
    return m == WIFI_MGR_MODE_STA ? WIFI_MODE_STA : WIFI_MODE_AP;
}

const char *wifi_manager_mode_name(wifi_mgr_mode_t mode)
{
    switch (mode) {
    case WIFI_MGR_MODE_STA:
        return "sta";
    case WIFI_MGR_MODE_AP:
        return "ap";
    }
    return "?";
}

const char *wifi_manager_auth_name(wifi_auth_mode_t a)
{
    switch (a) {
    case WIFI_AUTH_OPEN: return "open";
    case WIFI_AUTH_WEP: return "wep";
    case WIFI_AUTH_WPA_PSK: return "wpa";
    case WIFI_AUTH_WPA2_PSK: return "wpa2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "wpa/wpa2";
    case WIFI_AUTH_WPA3_PSK: return "wpa3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "wpa2/wpa3";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "enterprise";
    default: return "other";
    }
}

bool wifi_manager_hostname_valid(const char *h)
{
    size_t n = h ? strlen(h) : 0;
    if (n == 0 || n > WIFI_MGR_HOST_MAX || h[0] == '-' || h[n - 1] == '-') {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = h[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

/** Logs lwIP's interface numbers (they change on each start: see wifi_manager.h). */
static void log_netif_index(const char *when)
{
    ESP_LOGI(TAG, "netif index (%s): sta=%d ap=%d", when,
             esp_netif_get_netif_impl_index(s_sta_netif), esp_netif_get_netif_impl_index(s_ap_netif));
}

/** True if @p s is NUL-terminated within @p cap bytes and its length is in [min, max]. */
static bool str_len_ok(const char *s, size_t cap, size_t min, size_t max)
{
    const char *nul = memchr(s, '\0', cap);
    if (!nul) {
        return false;
    }
    size_t len = (size_t)(nul - s);
    return len >= min && len <= max;
}

/** Bounded copy that always terminates (dst_cap includes the terminator). */
static void copy_str(char *dst, size_t dst_cap, const char *src)
{
    snprintf(dst, dst_cap, "%s", src);
}

/** Sends the current status snapshot to the listener (call without s_mtx). */
static void notify_status(void)
{
    wifi_mgr_status_t snap;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    snap = s_st;
    xSemaphoreGive(s_mtx);
    if (s_status_cb) {
        s_status_cb(&snap, s_status_ctx);
    }
}

static esp_err_t post(const req_t *req, TickType_t wait)
{
    return xQueueSend(s_queue, req, wait) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

/** esp_timer callback: forwards the request type stored in @p arg. */
static void timer_post_cb(void *arg)
{
    req_t req = {.type = (req_type_t)(intptr_t)arg};
    post(&req, 0);  /* queue full: drop; the next event/timer will try again */
}

/** Reads an interface MAC into "AA:BB:CC:DD:EE:FF" form. */
static void read_mac(wifi_interface_t ifx, uint8_t mac[6], char *out, size_t out_cap)
{
    if (esp_wifi_get_mac(ifx, mac) != ESP_OK) {
        esp_read_mac(mac, ifx == WIFI_IF_AP ? ESP_MAC_WIFI_SOFTAP : ESP_MAC_WIFI_STA);
    }
    snprintf(out, out_cap, MACSTR, MAC2STR(mac));
}

/* ---- First-boot defaults ----------------------------------------------- */

/** "<prefix>-XXXX", XXXX = last 4 hex digits of the station MAC. */
static void default_ap_ssid(char *out, size_t cap)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, cap, "%s-%02X%02X", CONFIG_WIFI_MGR_AP_SSID, mac[4], mac[5]);
}

/** Initial configuration: open soft-AP only. */
static void make_default_config(wifi_mgr_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = WIFI_MGR_MODE_AP;
    cfg->ap_channel = CONFIG_WIFI_MGR_AP_CHANNEL;
    default_ap_ssid(cfg->ap_ssid, sizeof(cfg->ap_ssid));
}

/* ---- Driver configuration (manager task only) -------------------------- */

static void set_ap_config(const wifi_mgr_config_t *cfg)
{
    wifi_config_t wc = {0};
    copy_str((char *)wc.ap.ssid, sizeof(wc.ap.ssid), cfg->ap_ssid);
    wc.ap.ssid_len = strlen(cfg->ap_ssid);
    wc.ap.channel = cfg->ap_channel ? cfg->ap_channel : CONFIG_WIFI_MGR_AP_CHANNEL;
    wc.ap.authmode = WIFI_AUTH_OPEN;  /* open by design (PLAN decision), no password */
    wc.ap.max_connection = CONFIG_WIFI_MGR_AP_MAX_CONN;
    wc.ap.pmf_cfg.required = false;
    WIFI_CALL(esp_wifi_set_config(WIFI_IF_AP, &wc));
}

static void set_sta_config(const wifi_mgr_config_t *cfg)
{
    wifi_config_t wc = {0};
    copy_str((char *)wc.sta.ssid, sizeof(wc.sta.ssid), cfg->sta_ssid);
    copy_str((char *)wc.sta.password, sizeof(wc.sta.password), cfg->sta_pass);
    /* No password: accept open networks. Otherwise refuse anything weaker than WPA2
     * (prevents a downgrade to an open/WEP network spoofing the same SSID). */
    wc.sta.threshold.authmode = cfg->sta_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;  /* also join WPA3-SAE networks */
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    wc.sta.pmf_cfg.capable = true;
    WIFI_CALL(esp_wifi_set_config(WIFI_IF_STA, &wc));
}

/** Schedules the next station attempt with fast-then-slow backoff. */
static void schedule_retry(void)
{
    uint64_t delay_ms = s_retry_count < STA_RETRY_FAST_COUNT ? STA_RETRY_FAST_MS : STA_RETRY_SLOW_MS;
    ESP_LOGI(TAG, "station retry #%d in %llu ms", s_retry_count + 1, (unsigned long long)delay_ms);
    esp_timer_stop(s_retry_timer);  /* restart if already armed */
    esp_timer_start_once(s_retry_timer, delay_ms * 1000);
}

/**
 * Applies @p cfg from scratch: stop the driver, set mode and interface
 * configs, start again. Connecting is triggered by WIFI_EVENT_STA_START.
 * @p probe: a retry of the saved station from the fallback soft-AP (keeps the
 * fallback flag, so a failure returns to the soft-AP).
 */
static void apply_config_ex(const wifi_mgr_config_t *cfg, bool probe)
{
    ESP_LOGI(TAG, "%s mode=%s sta='%s'%s ap='%s' ch%u", probe ? "probe" : "apply",
             wifi_manager_mode_name(cfg->mode), cfg->sta_ssid,
             cfg->sta_pass[0] ? " (password set)" : " (open)",
             mode_has_ap(cfg->mode) ? cfg->ap_ssid : "", (unsigned)cfg->ap_channel);

    esp_timer_stop(s_retry_timer);
    esp_timer_stop(s_timeout_timer);
    if (!probe) {
        esp_timer_stop(s_probe_timer);
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_cfg = *cfg;
    s_retry_count = 0;
    s_st.mode = cfg->mode;
    s_st.sta_fallback = probe;
    s_st.sta_probe = probe;
    s_st.sta_connected = false;
    s_st.sta_ip[0] = '\0';
    s_st.sta_netmask[0] = '\0';
    s_st.sta_gw[0] = '\0';
    s_st.sta_rssi = 0;
    s_st.sta_channel = 0;
    copy_str(s_st.sta_ssid, sizeof(s_st.sta_ssid), mode_has_sta(cfg->mode) ? cfg->sta_ssid : "");
    copy_str(s_st.ap_ssid, sizeof(s_st.ap_ssid), cfg->ap_ssid);
    xSemaphoreGive(s_mtx);

    esp_err_t stop_err = esp_wifi_stop();  /* ESP_ERR_WIFI_NOT_INIT/STARTED on the first apply */
    ESP_LOGD(TAG, "esp_wifi_stop -> %s", esp_err_to_name(stop_err));
    WIFI_CALL(esp_wifi_set_mode(to_driver_mode(cfg->mode)));
    if (mode_has_ap(cfg->mode)) {
        set_ap_config(cfg);
    }
    if (mode_has_sta(cfg->mode)) {
        set_sta_config(cfg);
    }
    WIFI_CALL(esp_wifi_start());
    ps_lock();
    ps_apply_locked(true);  /* the policy may have changed while the driver was stopped */
    xSemaphoreGive(s_ps_mtx);

    /* Station only: without an IP the device would be unreachable, so arm the fallback. */
    ESP_LOGI(TAG, "driver started (%s)", wifi_manager_mode_name(cfg->mode));
    if (cfg->mode == WIFI_MGR_MODE_STA) {
        ESP_LOGI(TAG, "soft-AP fallback armed: %d s", CONFIG_WIFI_MGR_STA_TIMEOUT_S);
        esp_timer_start_once(s_timeout_timer, (uint64_t)CONFIG_WIFI_MGR_STA_TIMEOUT_S * 1000000);
    }
    notify_status();
}

static void apply_config(const wifi_mgr_config_t *cfg)
{
    apply_config_ex(cfg, false);
}

/**
 * Station could not connect in time: replace it with the soft-AP, without
 * saving, so the device stays reachable. The saved STA config is kept, retried
 * every CONFIG_WIFI_MGR_PROBE_MIN minutes, on the next boot, or when the user
 * re-applies it.
 */
static void enter_fallback(void)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool needed = s_st.mode == WIFI_MGR_MODE_STA && !s_st.sta_connected;
    bool was_probe = s_st.sta_probe;
    wifi_mgr_config_t cfg = s_cfg;
    if (needed) {
        /* Switch the state first so the disconnect event does not schedule a retry. */
        s_st.mode = WIFI_MGR_MODE_AP;
        s_st.sta_fallback = true;
        s_st.sta_probe = false;
    }
    xSemaphoreGive(s_mtx);
    if (!needed) {
        return;
    }
    ESP_LOGW(TAG, "no IP after %d s, switching from station '%s' to soft-AP '%s'%s",
             CONFIG_WIFI_MGR_STA_TIMEOUT_S, cfg.sta_ssid, cfg.ap_ssid, was_probe ? " (probe)" : "");
    esp_timer_stop(s_retry_timer);
    WIFI_CALL(esp_wifi_disconnect());
    WIFI_CALL(esp_wifi_set_mode(WIFI_MODE_AP));
    set_ap_config(&cfg);
#if CONFIG_WIFI_MGR_PROBE_MIN > 0
    if (!esp_timer_is_active(s_probe_timer)) {
        esp_timer_start_periodic(s_probe_timer, (uint64_t)CONFIG_WIFI_MGR_PROBE_MIN * 60 * 1000000);
    }
#endif
    notify_status();
}

/** Fallback soft-AP: retry the saved station when nobody uses the hotspot. */
static void probe_station(void)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool go = s_st.sta_fallback && !s_st.sta_probe && s_st.ap_clients == 0 && !s_scan_busy &&
              s_cfg.mode == WIFI_MGR_MODE_STA && s_cfg.sta_ssid[0];
    bool stop = !s_st.sta_fallback;
    wifi_mgr_config_t cfg = s_cfg;
    xSemaphoreGive(s_mtx);
    if (stop) {
        esp_timer_stop(s_probe_timer);
    } else if (go) {
        apply_config_ex(&cfg, true);
    } else {
        ESP_LOGI(TAG, "probe skipped (soft-AP in use)");
    }
}

/* ---- Scanning (manager task only) -------------------------------------- */

/** Ends the current scan and hands the result to the requester. */
static void finish_scan(const wifi_mgr_ap_info_t *aps, size_t n, esp_err_t err)
{
    esp_timer_stop(s_scan_timer);

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    wifi_mgr_scan_cb_t cb = s_scan_cb;
    void *ctx = s_scan_ctx;
    bool restore_ap = s_scan_restore_ap;
    bool want_sta = mode_has_sta(s_st.mode) && s_st.sta_ssid[0] && !s_st.sta_connected;
    s_scan_cb = NULL;
    s_scan_busy = false;
    s_scan_restore_ap = false;
    xSemaphoreGive(s_mtx);

    /* Undo the temporary station interface, or resume connecting. */
    if (restore_ap) {
        WIFI_CALL(esp_wifi_set_mode(WIFI_MODE_AP));
    } else if (want_sta) {
        WIFI_CALL(esp_wifi_connect());
    }
    if (cb) {
        cb(aps, n, err, ctx);
    }
}

/** Starts a non-blocking scan; WIFI_EVENT_SCAN_DONE (or the scan timer) finishes it. */
static void start_scan(void)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    wifi_mgr_mode_t mode = s_st.mode;
    bool sta_connected = s_st.sta_connected;
    s_scan_restore_ap = (mode == WIFI_MGR_MODE_AP);
    xSemaphoreGive(s_mtx);

    if (mode == WIFI_MGR_MODE_AP) {
        /* Scanning needs the station interface: enable it (not connecting) for
         * the scan only; the AP stays up and finish_scan() returns to AP mode. */
        WIFI_CALL(esp_wifi_set_mode(WIFI_MODE_APSTA));
    } else if (!sta_connected) {
        /* A pending connect attempt makes scan_start fail with ESP_ERR_WIFI_STATE. */
        esp_timer_stop(s_retry_timer);
        WIFI_CALL(esp_wifi_disconnect());
    }

    wifi_scan_config_t sc = {.show_hidden = false};
    esp_err_t err = esp_wifi_scan_start(&sc, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan start failed: %s", esp_err_to_name(err));
        finish_scan(NULL, 0, err);
        return;
    }
    esp_timer_start_once(s_scan_timer, (uint64_t)SCAN_TIMEOUT_MS * 1000);
}

static int cmp_rssi_desc(const void *a, const void *b)
{
    return ((const wifi_mgr_ap_info_t *)b)->rssi - ((const wifi_mgr_ap_info_t *)a)->rssi;
}

/** Fetches records, drops hidden SSIDs, deduplicates by SSID (strongest wins), sorts. */
static void collect_scan(void)
{
    uint16_t n = SCAN_MAX_RECORDS;
    /* ~4.4 KB per scan: PSRAM first (plain calloc < 4 KB goes internal, which Wi-Fi needs). */
    wifi_ap_record_t *recs = heap_caps_calloc_prefer(n, sizeof(*recs), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    wifi_mgr_ap_info_t *out = heap_caps_calloc_prefer(n, sizeof(*out), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    if (!recs || !out) {
        WIFI_CALL(esp_wifi_clear_ap_list());  /* free the driver's copy anyway */
        free(recs);
        free(out);
        finish_scan(NULL, 0, ESP_ERR_NO_MEM);
        return;
    }
    esp_err_t err = esp_wifi_scan_get_ap_records(&n, recs);
    size_t count = 0;
    if (err == ESP_OK) {
        for (uint16_t i = 0; i < n; i++) {
            const char *ssid = (const char *)recs[i].ssid;
            if (!ssid[0]) {
                continue;
            }
            size_t j = 0;
            while (j < count && strcmp(out[j].ssid, ssid) != 0) {
                j++;
            }
            if (j == count) {
                count++;
            } else if (recs[i].rssi <= out[j].rssi) {
                continue;  /* keep the stronger duplicate */
            }
            copy_str(out[j].ssid, sizeof(out[j].ssid), ssid);
            out[j].rssi = recs[i].rssi;
            out[j].channel = recs[i].primary;
            out[j].auth = recs[i].authmode;
        }
        qsort(out, count, sizeof(*out), cmp_rssi_desc);
    }
    free(recs);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "scan: %u records, %u unique networks", (unsigned)n, (unsigned)count);
        for (size_t i = 0; i < count; i++) {
            ESP_LOGD(TAG, "  %-32s %4d dBm ch%2u auth %d", out[i].ssid, out[i].rssi,
                     (unsigned)out[i].channel, (int)out[i].auth);
        }
    } else {
        ESP_LOGW(TAG, "scan: reading records failed: %s", esp_err_to_name(err));
    }
    finish_scan(err == ESP_OK ? out : NULL, count, err);
    free(out);
}

/* ---- Manager task ------------------------------------------------------ */

/** Manager task: runs the queued requests one at a time, in order (see req_type_t). */
static void wifi_task(void *arg)
{
    req_t req;
    for (;;) {
        xQueueReceive(s_queue, &req, portMAX_DELAY);
        ESP_LOGD(TAG, "request %s (%u more queued)", REQ_NAMES[req.type],
                 (unsigned)uxQueueMessagesWaiting(s_queue));
        switch (req.type) {
        case REQ_APPLY:
            if (req.delay_ms) {
                vTaskDelay(pdMS_TO_TICKS(req.delay_ms));
            }
            if (req.persist) {
                esp_err_t err = wifi_store_save(&req.cfg);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "save failed: %s", esp_err_to_name(err));
                } else {
                    ESP_LOGI(TAG, "configuration saved to NVS");
                }
            }
            apply_config(&req.cfg);
            break;
        case REQ_SCAN:
            start_scan();
            break;
        case REQ_SCAN_DONE:
            if (s_scan_busy) {
                collect_scan();
            } else {
                WIFI_CALL(esp_wifi_clear_ap_list());  /* late result after a timeout */
            }
            break;
        case REQ_SCAN_TIMEOUT:
            if (s_scan_busy) {
                ESP_LOGW(TAG, "scan timed out after %d ms", SCAN_TIMEOUT_MS);
                WIFI_CALL(esp_wifi_scan_stop());
                finish_scan(NULL, 0, ESP_ERR_TIMEOUT);
            }
            break;
        case REQ_STA_RETRY: {
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            bool want = mode_has_sta(s_st.mode) && s_st.sta_ssid[0] && !s_st.sta_connected;
            bool scanning = s_scan_busy;
            xSemaphoreGive(s_mtx);
            ESP_LOGD(TAG, "retry: want=%d scanning=%d", want, scanning);
            if (want && !scanning) {
                s_retry_count++;
                esp_err_t err = esp_wifi_connect();
                if (err == ESP_ERR_WIFI_CONN) {
                    /* Already connecting (e.g. started by STA_START after a re-apply). */
                    ESP_LOGD(TAG, "retry skipped: connect already in progress");
                } else {
                    WIFI_CALL(err);
                }
            }
            /* While scanning, finish_scan() resumes connecting. */
            break;
        }
        case REQ_STA_TIMEOUT:
            enter_fallback();
            break;
        case REQ_PROBE:
            probe_station();
            break;
        }
    }
}

/* ---- Event handler (default event loop task) --------------------------- */

/** WIFI_EVENT handler: updates s_st, starts connects and retries, notifies on changes. */
static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    bool changed = false;
    req_t req;
    ESP_LOGD(TAG, "WIFI_EVENT %ld", (long)id);

    switch (id) {
    case WIFI_EVENT_STA_START: {
        log_netif_index("station started");
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        /* Not during a temporary scan-only station (saved mode is AP). */
        bool want = mode_has_sta(s_st.mode) && s_st.sta_ssid[0];
        xSemaphoreGive(s_mtx);
        if (want) {
            WIFI_CALL(esp_wifi_connect());
        }
        break;
    }

    case WIFI_EVENT_STA_DISCONNECTED: {
        const wifi_event_sta_disconnected_t *ev = data;
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        changed = s_st.sta_connected;
        s_st.sta_connected = false;
        s_st.sta_ip[0] = '\0';
        /* ASSOC_LEAVE: we left on purpose (stop/re-apply/fallback); the new
         * configuration starts its own connect, so no retry. */
        bool retry = mode_has_sta(s_st.mode) && s_st.sta_ssid[0] && !s_scan_busy &&
                     !(ev && ev->reason == WIFI_REASON_ASSOC_LEAVE);
        xSemaphoreGive(s_mtx);
        ESP_LOGI(TAG, "station disconnected (reason %d)", ev ? ev->reason : -1);
        if (retry) {
            schedule_retry();
            /* A link lost after it was up gets the same soft-AP fallback as a failed boot. */
            if (changed && !esp_timer_is_active(s_timeout_timer)) {
                esp_timer_start_once(s_timeout_timer, (uint64_t)CONFIG_WIFI_MGR_STA_TIMEOUT_S * 1000000);
            }
        }
        break;
    }

    case WIFI_EVENT_AP_START: {
        esp_netif_ip_info_t ip = {0};
        esp_netif_get_ip_info(s_ap_netif, &ip);
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        s_st.ap_active = true;
        s_st.ap_clients = 0;
        snprintf(s_st.ap_ip, sizeof(s_st.ap_ip), IPSTR, IP2STR(&ip.ip));
        xSemaphoreGive(s_mtx);
        ESP_LOGI(TAG, "open soft-AP '%s' up at " IPSTR, s_st.ap_ssid, IP2STR(&ip.ip));
        log_netif_index("soft-AP started");
        changed = true;
        break;
    }

    case WIFI_EVENT_AP_STOP:
        ESP_LOGI(TAG, "soft-AP stopped");
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        s_st.ap_active = false;
        s_st.ap_clients = 0;
        s_st.ap_ip[0] = '\0';
        xSemaphoreGive(s_mtx);
        changed = true;
        break;

    case WIFI_EVENT_AP_STACONNECTED:
    case WIFI_EVENT_AP_STADISCONNECTED:
        if (id == WIFI_EVENT_AP_STACONNECTED) {
            const wifi_event_ap_staconnected_t *ev = data;
            ESP_LOGI(TAG, "soft-AP client joined: " MACSTR, MAC2STR(ev->mac));
        } else {
            const wifi_event_ap_stadisconnected_t *ev = data;
            ESP_LOGI(TAG, "soft-AP client left: " MACSTR " (reason %d)", MAC2STR(ev->mac), ev->reason);
        }
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        if (id == WIFI_EVENT_AP_STACONNECTED) {
            s_st.ap_clients++;
        } else if (s_st.ap_clients > 0) {
            s_st.ap_clients--;
        }
        xSemaphoreGive(s_mtx);
        changed = true;
        break;

    case WIFI_EVENT_SCAN_DONE:
        /* Collecting results calls into the driver: do it in the manager task. */
        req = (req_t){.type = REQ_SCAN_DONE};
        post(&req, pdMS_TO_TICKS(100));
        break;

    default:
        break;
    }
    if (changed) {
        notify_status();
    }
}

/** IP_EVENT handler: an IP ends the fallback and probe timers and resets the retry count. */
static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        wifi_ap_record_t ap;
        bool have_ap = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
        int8_t rssi = have_ap ? ap.rssi : 0;
        esp_timer_stop(s_timeout_timer);
        esp_timer_stop(s_probe_timer);
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        s_st.sta_connected = true;
        s_st.sta_fallback = false;
        s_st.sta_probe = false;
        s_st.sta_rssi = rssi;
        s_st.sta_channel = have_ap ? ap.primary : 0;
        snprintf(s_st.sta_ip, sizeof(s_st.sta_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        snprintf(s_st.sta_netmask, sizeof(s_st.sta_netmask), IPSTR, IP2STR(&ev->ip_info.netmask));
        snprintf(s_st.sta_gw, sizeof(s_st.sta_gw), IPSTR, IP2STR(&ev->ip_info.gw));
        s_retry_count = 0;
        xSemaphoreGive(s_mtx);
        ESP_LOGI(TAG, "station got IP " IPSTR " (RSSI %d)", IP2STR(&ev->ip_info.ip), rssi);
        notify_status();
    } else if (id == IP_EVENT_STA_LOST_IP) {
        ESP_LOGW(TAG, "station lost its IP address");
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        s_st.sta_connected = false;
        s_st.sta_ip[0] = '\0';
        xSemaphoreGive(s_mtx);
        notify_status();
    }
}

/* ---- Public API -------------------------------------------------------- */

esp_err_t wifi_manager_set_hostname(const char *hostname)
{
    if (!wifi_manager_hostname_valid(hostname)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_mtx) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    copy_str(s_hostname, sizeof(s_hostname), hostname);
    copy_str(s_st.hostname, sizeof(s_st.hostname), hostname);
    if (s_mtx) {
        xSemaphoreGive(s_mtx);
    }
    /* Used by DHCP at the next lease (and sent with every DHCP request). */
    if (s_sta_netif) {
        WIFI_CALL(esp_netif_set_hostname(s_sta_netif, hostname));
    }
    if (s_ap_netif) {
        WIFI_CALL(esp_netif_set_hostname(s_ap_netif, hostname));
    }
    return ESP_OK;
}

esp_netif_t *wifi_manager_netif(bool sta)
{
    return sta ? s_sta_netif : s_ap_netif;
}

/* 0 (not connected) before wifi_manager_start() has created the mutex and started Wi-Fi. */
int wifi_manager_rssi(void)
{
    wifi_ap_record_t ap;
    if (!s_started || !s_mtx) {
        return 0;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool up = s_st.sta_connected;
    xSemaphoreGive(s_mtx);
    return up && esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

esp_err_t wifi_manager_start(bool force_ap, wifi_mgr_status_cb_t cb, void *user_ctx)
{
    if (s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    s_status_cb = cb;
    s_status_ctx = user_ctx;

    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {  /* already created is fine */
        return err;
    }
    /* Both interfaces exist for the whole run, whichever mode is active. */
    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    copy_str(s_st.hostname, sizeof(s_st.hostname), s_hostname);
    WIFI_CALL(esp_netif_set_hostname(s_sta_netif, s_hostname));
    WIFI_CALL(esp_netif_set_hostname(s_ap_netif, s_hostname));
    log_netif_index("created");

    s_mtx = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(QUEUE_LEN, sizeof(req_t));
    if (!s_mtx || !s_queue) {
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t retry_args = {
        .callback = timer_post_cb, .arg = (void *)(intptr_t)REQ_STA_RETRY, .name = "wifi_retry"};
    const esp_timer_create_args_t timeout_args = {
        .callback = timer_post_cb, .arg = (void *)(intptr_t)REQ_STA_TIMEOUT, .name = "wifi_fallback"};
    const esp_timer_create_args_t scan_args = {
        .callback = timer_post_cb, .arg = (void *)(intptr_t)REQ_SCAN_TIMEOUT, .name = "wifi_scan"};
    const esp_timer_create_args_t probe_args = {
        .callback = timer_post_cb, .arg = (void *)(intptr_t)REQ_PROBE, .name = "wifi_probe"};
    ESP_ERROR_CHECK(esp_timer_create(&retry_args, &s_retry_timer));
    ESP_ERROR_CHECK(esp_timer_create(&timeout_args, &s_timeout_timer));
    ESP_ERROR_CHECK(esp_timer_create(&scan_args, &s_scan_timer));
    ESP_ERROR_CHECK(esp_timer_create(&probe_args, &s_probe_timer));

    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&ic);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
        return err;
    }
    /* Credentials are persisted by wifi_store; keep the driver's copy in RAM only. */
    WIFI_CALL(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_ip_event, NULL));

    /* MACs never change at runtime: read them once (task not running yet, no lock needed). */
    uint8_t sta_mac[6] = {0}, ap_mac[6] = {0};
    read_mac(WIFI_IF_STA, sta_mac, s_st.sta_mac, sizeof(s_st.sta_mac));
    read_mac(WIFI_IF_AP, ap_mac, s_st.ap_mac, sizeof(s_st.ap_mac));
    ESP_LOGI(TAG, "MAC sta=%s ap=%s", s_st.sta_mac, s_st.ap_mac);

    wifi_mgr_config_t cfg;
    esp_err_t load_err = wifi_store_load(&cfg);
    if (load_err == ESP_OK && !mode_valid(cfg.mode)) {
        cfg.mode = cfg.sta_ssid[0] ? WIFI_MGR_MODE_STA : WIFI_MGR_MODE_AP;
    }
    if (load_err == ESP_OK) {
        ESP_LOGI(TAG, "loaded saved config: mode=%s sta='%s' ap='%s'",
                 wifi_manager_mode_name(cfg.mode), cfg.sta_ssid, cfg.ap_ssid);
        if (force_ap && cfg.sta_ssid[0]) {
            ESP_LOGW(TAG, "BOOT held: forgetting station '%s', starting the soft-AP", cfg.sta_ssid);
            cfg.mode = WIFI_MGR_MODE_AP;
            cfg.sta_ssid[0] = '\0';
            cfg.sta_pass[0] = '\0';
            WIFI_CALL(wifi_store_save(&cfg));
        }
    } else {
        make_default_config(&cfg);
        ESP_LOGI(TAG, "no saved config (%s): open soft-AP '%s'", esp_err_to_name(load_err), cfg.ap_ssid);
        WIFI_CALL(wifi_store_save(&cfg));
    }
    if (!cfg.ap_ssid[0]) {
        default_ap_ssid(cfg.ap_ssid, sizeof(cfg.ap_ssid));
    }

    if (xTaskCreate(wifi_task, "wifi_mgr", TASK_STACK, NULL, TASK_PRIO, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    req_t req = {.type = REQ_APPLY, .cfg = cfg};
    return post(&req, portMAX_DELAY);
}

void wifi_manager_get_status(wifi_mgr_status_t *out)
{
    if (!s_started) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_mtx);
}

void wifi_manager_get_config(wifi_mgr_config_t *out)
{
    if (!s_started) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mtx);
}

esp_err_t wifi_manager_configure(const wifi_mgr_config_t *cfg, bool persist, uint32_t delay_ms)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!cfg || !mode_valid(cfg->mode)) {
        ESP_LOGW(TAG, "configure rejected: invalid mode %d (station and soft-AP are exclusive)",
                 cfg ? (int)cfg->mode : -1);
        return ESP_ERR_INVALID_ARG;
    }
    req_t req = {.type = REQ_APPLY, .persist = persist, .delay_ms = delay_ms, .cfg = *cfg};
    wifi_mgr_config_t *c = &req.cfg;

    /* Hotspot fields left empty keep their current values. */
    wifi_mgr_config_t cur;
    wifi_manager_get_config(&cur);
    if (!c->ap_ssid[0]) {
        copy_str(c->ap_ssid, sizeof(c->ap_ssid), cur.ap_ssid);
    }
    if (!c->ap_ssid[0]) {
        default_ap_ssid(c->ap_ssid, sizeof(c->ap_ssid));
    }
    if (c->ap_channel == 0 || c->ap_channel > 13) {
        c->ap_channel = cur.ap_channel ? cur.ap_channel : CONFIG_WIFI_MGR_AP_CHANNEL;
    }

    if (!str_len_ok(c->sta_ssid, sizeof(c->sta_ssid), 0, WIFI_MGR_SSID_MAX) ||
        !str_len_ok(c->sta_pass, sizeof(c->sta_pass), 0, WIFI_MGR_PASS_MAX) ||
        !str_len_ok(c->ap_ssid, sizeof(c->ap_ssid), 0, WIFI_MGR_SSID_MAX)) {
        ESP_LOGW(TAG, "configure rejected: SSID or password too long / unterminated");
        return ESP_ERR_INVALID_ARG;
    }
    if (mode_has_sta(c->mode)) {
        size_t pl = strlen(c->sta_pass);
        if (!c->sta_ssid[0] || (pl > 0 && pl < WIFI_MGR_PASS_MIN)) {
            ESP_LOGW(TAG, "configure rejected: station needs an SSID and a password of 0 or >= %d chars",
                     WIFI_MGR_PASS_MIN);
            return ESP_ERR_INVALID_ARG;
        }
    }
    ESP_LOGI(TAG, "configure queued: mode=%s persist=%d delay=%lu ms", wifi_manager_mode_name(c->mode),
             persist, (unsigned long)delay_ms);
    esp_err_t err = post(&req, pdMS_TO_TICKS(100));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "configure dropped: request queue full");
    }
    return err;
}

esp_err_t wifi_manager_forget(uint32_t delay_ms)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    wifi_mgr_config_t cfg;
    wifi_manager_get_config(&cfg);
    cfg.sta_ssid[0] = '\0';
    cfg.sta_pass[0] = '\0';
    cfg.mode = WIFI_MGR_MODE_AP;
    return wifi_manager_configure(&cfg, true, delay_ms);
}

esp_err_t wifi_manager_scan(wifi_mgr_scan_cb_t cb, void *user_ctx)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_scan_busy) {
        xSemaphoreGive(s_mtx);
        ESP_LOGW(TAG, "scan rejected: already scanning");
        return ESP_ERR_INVALID_STATE;
    }
    s_scan_busy = true;
    s_scan_cb = cb;
    s_scan_ctx = user_ctx;
    xSemaphoreGive(s_mtx);

    req_t req = {.type = REQ_SCAN};
    ESP_LOGI(TAG, "scan requested");
    esp_err_t err = post(&req, pdMS_TO_TICKS(100));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan dropped: request queue full");
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        s_scan_busy = false;
        s_scan_cb = NULL;
        xSemaphoreGive(s_mtx);
    }
    return err;
}

/**
 * @file wifi_manager.h
 * @brief Wi-Fi manager: station (join a network) or open soft-AP (own hotspot), never both.
 *
 * Ported from esp32_mcp (ESP32-P4/esp_hosted parts removed, soft-AP made open).
 *
 * Boot policy (wifi_manager_start()):
 *   1. Load the saved configuration from NVS. Without one, start the open soft-AP
 *      "<CONFIG_WIFI_MGR_AP_SSID>-XXXX" (XXXX = last 4 hex digits of the station MAC).
 *   2. Saved station: join it. If no IP arrives within CONFIG_WIFI_MGR_STA_TIMEOUT_S, switch
 *      to the soft-AP for this boot (not saved). While in that fallback, the station is
 *      tried again every CONFIG_WIFI_MGR_PROBE_MIN minutes when no client is on the AP
 *      ("probe"), so the device rejoins a network that comes back later.
 *
 * Interfaces: both esp_netif objects (station "WIFI_STA_DEF", soft-AP "WIFI_AP_DEF") are
 * created once at boot and never destroyed. ESP-IDF adds the lwIP netif at
 * esp_netif_start() and removes it at stop, so lwIP's netif->num (netif_get_index()) grows
 * on every mode switch: it is NOT a stable interface index. Map interfaces by esp_netif
 * (wifi_manager_netif()), not by lwIP number.
 *
 * Threading: every function is safe from any task. Radio operations (configure, forget,
 * scan) are queued to an internal task and return immediately; results arrive through
 * callbacks, which run in that task without internal locks held.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"
#include "esp_wifi_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_MGR_SSID_MAX 32  /**< Max SSID length (802.11), excluding the terminator. */
#define WIFI_MGR_PASS_MAX 64  /**< Max WPA passphrase length, excluding the terminator. */
#define WIFI_MGR_PASS_MIN 8   /**< Min WPA2 passphrase length (0 = open network). */
#define WIFI_MGR_HOST_MAX 32  /**< Max hostname length. */

typedef enum {
    WIFI_MGR_MODE_STA,    /**< Station only: join an existing network. */
    WIFI_MGR_MODE_AP,     /**< Open soft-AP only. */
} wifi_mgr_mode_t;

/** @brief Persistent configuration (what the user asked for). */
typedef struct {
    wifi_mgr_mode_t mode;
    char sta_ssid[WIFI_MGR_SSID_MAX + 1];  /**< Network to join; empty = none saved. */
    char sta_pass[WIFI_MGR_PASS_MAX + 1];  /**< Empty for open networks. Never reported. */
    char ap_ssid[WIFI_MGR_SSID_MAX + 1];   /**< Own (open) hotspot name. */
    uint8_t ap_channel;                    /**< Soft-AP channel, 1..13. */
} wifi_mgr_config_t;

/** @brief Live state (what is actually running). */
typedef struct {
    wifi_mgr_mode_t mode;                  /**< Active mode (AP after a fallback even if STA is saved). */
    bool sta_connected;                    /**< Associated and IP obtained. */
    bool sta_fallback;                     /**< Station timed out; soft-AP runs for this boot. */
    bool sta_probe;                        /**< Fallback: station being retried, AP briefly down. */
    char sta_ssid[WIFI_MGR_SSID_MAX + 1];  /**< Configured network ("" if none). */
    char sta_ip[16];                       /**< Dotted IPv4, "" while not connected. */
    char sta_netmask[16];
    char sta_gw[16];
    int8_t sta_rssi;                       /**< dBm when the IP was obtained. */
    uint8_t sta_channel;
    char sta_mac[18];                      /**< "AA:BB:CC:DD:EE:FF" (always set). */
    bool ap_active;                        /**< Soft-AP is running. */
    char ap_ssid[WIFI_MGR_SSID_MAX + 1];
    char ap_ip[16];                        /**< Gateway address, normally 192.168.4.1. */
    char ap_mac[18];
    uint8_t ap_clients;
    char hostname[WIFI_MGR_HOST_MAX + 1];
} wifi_mgr_status_t;

/** @brief One scan result (deduplicated by SSID, strongest kept). */
typedef struct {
    char ssid[WIFI_MGR_SSID_MAX + 1];
    int8_t rssi;
    uint8_t channel;
    wifi_auth_mode_t auth;  /**< WIFI_AUTH_OPEN means no password is needed. */
} wifi_mgr_ap_info_t;

typedef void (*wifi_mgr_status_cb_t)(const wifi_mgr_status_t *st, void *user_ctx);
typedef void (*wifi_mgr_scan_cb_t)(const wifi_mgr_ap_info_t *aps, size_t count, esp_err_t err,
                                   void *user_ctx);

/** @brief True if @p h is 1..32 characters of [a-z0-9-], not starting or ending with '-'. */
bool wifi_manager_hostname_valid(const char *h);

/**
 * @brief Sets the DHCP hostname of both interfaces. May be called before
 * wifi_manager_start(); later calls apply at the next DHCP lease.
 */
esp_err_t wifi_manager_set_hostname(const char *hostname);

/**
 * @brief Starts netif, the Wi-Fi driver and the saved mode. NVS must be initialised.
 * @param force_ap Forget the saved station first (BOOT button held at start).
 */
esp_err_t wifi_manager_start(bool force_ap, wifi_mgr_status_cb_t cb, void *user_ctx);

/** @brief Copies the live status (all zero before wifi_manager_start()). Non-blocking. */
void wifi_manager_get_status(wifi_mgr_status_t *out);

/** @brief Current configuration (includes the station password: never report it). */
void wifi_manager_get_config(wifi_mgr_config_t *out);

/** @brief Current RSSI of the station link (dBm), or 0 when not connected. */
int wifi_manager_rssi(void);

/** @brief Station (`sta == true`) or soft-AP esp_netif; created at start, never destroyed. */
esp_netif_t *wifi_manager_netif(bool sta);

/**
 * @brief Validates and queues a new configuration, applied after @p delay_ms (gives an HTTP
 * reply time to leave first).
 * @return ESP_OK if queued, ESP_ERR_INVALID_ARG on bad input, ESP_ERR_INVALID_STATE before
 *         start, ESP_ERR_TIMEOUT if the queue is full.
 */
esp_err_t wifi_manager_configure(const wifi_mgr_config_t *cfg, bool persist, uint32_t delay_ms);

/** @brief Clears the saved station and switches to the soft-AP (saved). */
esp_err_t wifi_manager_forget(uint32_t delay_ms);

/**
 * @brief Starts an asynchronous scan. In soft-AP mode the station interface is enabled for
 * the scan only (the hotspot stays up).
 * @return ESP_ERR_INVALID_STATE if a scan is already running or before start.
 */
esp_err_t wifi_manager_scan(wifi_mgr_scan_cb_t cb, void *user_ctx);

/**
 * @brief Throughput hold for bulk transfers (SD up/downloads, FTP data). While at least one
 * hold is active the station runs without modem power save (WIFI_PS_NONE): much lower
 * latency and several times the TCP throughput, at the cost of more current. The default
 * power save (WIFI_PS_MIN_MODEM) returns when the last hold is released and the device is on
 * battery. Calls must pair.
 */
void wifi_manager_perf_hold(bool on);

/**
 * @brief Power-source override: on USB power the station never uses modem sleep (each DTIM
 * wake-up adds ~200 ms per round trip); on battery it uses WIFI_PS_MIN_MODEM unless a perf
 * hold is active. Safe to call before wifi_manager_start() and from any task.
 */
void wifi_manager_set_usb_power(bool usb);

/** @brief Current station power-save state (for /api/status). */
typedef struct {
    const char *mode;  /**< "none", "min_modem" or "unknown" (driver not started yet). */
    int holds;         /**< Active wifi_manager_perf_hold() holds. */
    bool usb;          /**< USB-power override active. */
} wifi_mgr_ps_info_t;
void wifi_manager_ps_info(wifi_mgr_ps_info_t *out);

/** @brief "sta" / "ap" ("?" if invalid). */
const char *wifi_manager_mode_name(wifi_mgr_mode_t mode);
/** @brief Short auth-mode name for UIs: "open", "wpa2", "wpa2/wpa3", ... ("other"). */
const char *wifi_manager_auth_name(wifi_auth_mode_t auth);

#ifdef __cplusplus
}
#endif

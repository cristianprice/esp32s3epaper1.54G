// Network-side services around wifi_manager: hostname (NVS), mDNS, SNTP and the PCF85063 RTC,
// and the Wi-Fi state shown on the display.
//
// Time: the system clock and the RTC keep UTC; local time follows the POSIX TZ string in NVS
// (default Europe/Bucharest, "EET-2EEST,M3.5.0/3,M10.5.0/4"). At boot the RTC is read (if its
// oscillator ran the whole time). SNTP (pool.ntp.org) syncs on every station (re)connect and
// then hourly; every sync is written back to the RTC and the RTC drift is logged.
#pragma once

#include "board.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"
#include "wifi_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NET_DEFAULT_HOSTNAME BOARD_HOSTNAME   // from the board profile (board.h)
#define NET_HTTP_PORT        8080
#define NET_DEFAULT_TZ       "EET-2EEST,M3.5.0/3,M10.5.0/4"   // Europe/Bucharest
#define NET_TZ_MAX           63

typedef enum {
    NET_TIME_NONE,   // not set: the clock counts from 1970
    NET_TIME_RTC,    // from the PCF85063 at boot
    NET_TIME_SNTP,   // synchronised over the network
} net_time_source_t;

// First thing after NVS init: applies the saved time zone (setenv TZ + tzset).
void net_services_tz_init(void);
const char *net_services_tz(void);
// Validates (1..63 printable chars, starts with a letter or '<'), applies and saves.
esp_err_t net_services_set_tz(const char *posix_tz);
// Unix time of the last SNTP sync (0 = never) and the RTC-minus-NTP drift seen then (s).
time_t net_services_last_sync_epoch(void);
int net_services_last_drift_s(void);
// "2026-12-21T15:40:00+02:00" for t in local time; "...Z" for UTC.
void net_services_format_local(time_t t, char *buf, size_t len);
void net_services_format_utc(time_t t, char *buf, size_t len);

// Before wifi_manager_start(), after board_i2c_init(): loads the hostname and hands it to
// wifi_manager, reads the RTC into the system clock.
esp_err_t net_services_init(void);

// After wifi_manager_start(): mDNS (hostname, _http._tcp and _mcp._tcp on 8080) and SNTP.
esp_err_t net_services_start(void);

// Wi-Fi status listener: pass to wifi_manager_start() (or call from the listener). Updates
// the display's network line.
void net_services_on_wifi(const wifi_mgr_status_t *st, void *ctx);

const char *net_services_hostname(void);
// Validates (wifi_manager_hostname_valid), saves to NVS, applies to DHCP and mDNS.
esp_err_t net_services_set_hostname(const char *hostname);

// Adds an mDNS service on this host (later phases: _ftp._tcp, _snmp._udp ...).
esp_err_t net_services_mdns_add(const char *type, const char *proto, uint16_t port,
                                const char *txt_key, const char *txt_value);

net_time_source_t net_services_time_source(void);
const char *net_services_time_source_name(net_time_source_t src);
// esp_timer time of the last SNTP sync, 0 = never.
int64_t net_services_last_sync_us(void);
// True if the RTC answered at init.
bool net_services_rtc_present(void);

#ifdef __cplusplus
}
#endif

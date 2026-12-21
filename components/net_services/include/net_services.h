// Network-side services around wifi_manager: hostname (NVS), mDNS, SNTP and the PCF85063 RTC,
// and the Wi-Fi state shown on the display.
//
// Time: the system clock runs in UTC. At boot the RTC is read (if its oscillator ran the whole
// time), then SNTP (pool.ntp.org) takes over once the station has an IP; every SNTP sync is
// written back to the RTC.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "wifi_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NET_DEFAULT_HOSTNAME "simstation-154g"
#define NET_HTTP_PORT        8080

typedef enum {
    NET_TIME_NONE,   // not set: the clock counts from 1970
    NET_TIME_RTC,    // from the PCF85063 at boot
    NET_TIME_SNTP,   // synchronised over the network
} net_time_source_t;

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

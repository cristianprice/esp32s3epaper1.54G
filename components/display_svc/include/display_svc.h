// Display service: owns the e-paper panel.
//
// One task renders the desired screen (toolbar + 200x190 image area, or the full-screen
// status page) into a PSRAM frame and refreshes the panel only when the rendered frame differs
// from what the panel shows (a hash of the last shown frame is kept in NVS, so a reboot does
// not redraw an unchanged screen). Requests never block: they update the desired state and
// wake the task through a depth-1, latest-wins queue.
//
// Redraw policy for automatic changes (toolbar content): not before 15 s after boot, and at
// least 60 s after the previous refresh. At boot, display_svc_hold_for_network() also holds
// automatic redraws until the network reaches a final state (station with an IP, or the
// soft-AP), so a boot costs one refresh instead of "no wifi" followed by the address.
// Entering soft-AP mode switches to the status screen automatically. User actions (status toggle, forced refresh) go at
// once, or right after a refresh in progress.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DISPLAY_NET_NONE,  // toolbar: "no wifi"
    DISPLAY_NET_STA,   // toolbar: IP
    DISPLAY_NET_AP,    // toolbar: "AP <ip>"
} display_net_mode_t;

typedef struct {
    display_net_mode_t mode;
    char ssid[33];
    char ip[16];
    char host[33];   // mDNS hostname without ".local"
} display_net_t;

typedef enum {
    DISPLAY_SCREEN_IMAGE,
    DISPLAY_SCREEN_STATUS,
} display_screen_t;

typedef struct {
    bool refreshing;
    display_screen_t screen;
    display_net_t net;
    int battery_pct;          // shown value (10 % steps), -1 = unknown
    bool usb;
    uint32_t refresh_count;   // since boot
    int64_t last_refresh_us;  // esp_timer time the last refresh finished, 0 = none
    esp_err_t last_err;
} display_state_t;

esp_err_t display_svc_start(void);

void display_svc_set_network(const display_net_t *net);
// Hold automatic redraws until set_network() reports STA or AP, or max_ms passes (called at
// boot and when a station starts connecting, before DISPLAY_NET_NONE is reported).
void display_svc_hold_for_network(uint32_t max_ms);
void display_svc_toggle_status(void);
void display_svc_show_status(bool on);
// Refresh now even if nothing changed.
void display_svc_refresh(void);
void display_svc_get_state(display_state_t *out);
// Power-off page: waits for a refresh in progress, draws a full-screen "Powered off" page
// and returns when the panel shows it (or after timeout_ms). The display task draws nothing
// afterwards. The page is not remembered as shown, so the next boot redraws the screen that
// was shown before (image or status).
esp_err_t display_svc_power_off_page(uint32_t timeout_ms);
// Renders the screen the panel should show now into fb (EPD_BUF_LEN bytes), without
// touching the panel. For previews.
void display_svc_render(uint8_t *fb);

#ifdef __cplusplus
}
#endif

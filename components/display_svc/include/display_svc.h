// Display service: owns the panel (e-paper or LCD, from the board profile).
//
// LCD boards (BOARD_DISPLAY_LCD): same screens and API, but the frame is RGB565 and pushed to
// the panel as soon as it changes (an update takes a few ms): no boot settle time, no minimum
// interval, no network hold, and only the chosen screen (not a frame hash) is kept in NVS.
// The e-paper policy below applies to the e-paper board only.
//
// One task renders the desired screen (toolbar + image area: e-paper 200x190, GEEK 240x119;
// or the full-screen status page) into a PSRAM frame and refreshes the panel only when the
// rendered frame differs from what the panel shows (a hash of the last shown frame is kept in
// NVS, so a reboot does not redraw an unchanged screen). Requests never block: they update the
// desired state and wake the task through a depth-1, latest-wins queue.
//
// Redraw policy for automatic changes (toolbar content): not before 15 s after boot, and at
// least 60 s after the previous refresh. At boot, display_svc_hold_for_network() also holds
// automatic redraws until the network reaches a final state (station with an IP, or the
// soft-AP), so a boot costs one refresh instead of "no wifi" followed by the address.
// Entering soft-AP mode switches to the status screen automatically. User actions (status
// toggle, forced refresh, a new image) go at once, or right after a refresh in progress.
//
// Image area: shows the current image, which is a file on the SD card (path + rotate, fit and
// dither options), a solid colour, or the placeholder. The choice is saved in NVS; at boot the
// file is decoded again (the panel is redrawn only if the result differs). The file on screen
// is busy-locked in sd_service (delete/rename/overwrite refused). A file missing at boot gives
// the placeholder with an "image missing" note.
//
// Image work (decode, dither, draw, PNG encode, SD writes) runs in the "disp_img" task, whose
// stack is in PSRAM (it never writes flash or NVS; the display task saves the settings). The
// display_svc_set_image/preview/draw/clear calls queue a job there and block until it is done
// (up to about 2 s for a 12 MP JPEG on the e-paper board); jobs run one at a time.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"
#include "gfx.h"
#include "image_codec.h"
#include "sd_service.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DISPLAY_TOOLBAR_H BOARD_TOOLBAR_H   // image area: rows TOOLBAR_H..GFX_H-1 (e-paper 10..199)
#define DISPLAY_IMAGES_DIR "/images"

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
    time_t last_refresh_time; // wall clock of the last refresh, 0 = none / clock not set
    esp_err_t last_err;
} display_state_t;

typedef enum {
    DISPLAY_IMG_NONE,    // placeholder (device name, "no image set")
    DISPLAY_IMG_FILE,    // a file on the SD card
    DISPLAY_IMG_COLOR,   // the whole image area in one colour (display_svc_clear)
} display_img_kind_t;

typedef struct {
    display_img_kind_t kind;
    char path[SD_VPATH_MAX];  // FILE: card path, e.g. "/images/cat.jpg"
    img_opts_t opts;          // FILE
    gfx_color_t color;        // COLOR
    bool loading;             // FILE: being decoded at boot
    bool missing;             // FILE: could not be shown at boot (placeholder with a note)
    char error[96];           // why, when missing
    img_info_t info;          // FILE: last decode (format, sizes, timing)
    time_t set_time;          // when it was chosen (0 = unknown, e.g. restored at boot)
} display_image_t;

// Result of an image call. png (dry runs, previews) is PSRAM: free it with image_codec_free().
typedef struct {
    uint8_t *png;
    size_t png_len;
    img_info_t info;
    char path[SD_VPATH_MAX];  // the file now shown (display_svc_draw: the generated file)
    char msg[160];            // error text
} display_result_t;

// Simple drawing operations for display_svc_draw(), in image-area coordinates (0..IMG_AREA_W-1 x
// 0..IMG_AREA_H-1, e-paper 200x190, GEEK LCD 240x119; anything outside is clipped). Colours are
// gfx_color_t (gfx_parse_color()).
typedef enum {
    DISPLAY_OP_CLEAR,  // whole area in `color`
    DISPLAY_OP_TEXT,   // `text` at (x, y) = top-left, font `size` 8/12/16/20/24, `bg` or -1
    DISPLAY_OP_RECT,   // (x, y, w, h), outline or `fill`
    DISPLAY_OP_LINE,   // (x, y) -> (x1, y1)
} display_op_type_t;

typedef struct {
    display_op_type_t type;
    int x, y, w, h, x1, y1;
    gfx_color_t color;
    int bg;
    bool fill;
    int size;
    const char *text;
} display_op_t;

// Allocates the PSRAM frames, initialises the panel (e-paper SPI bus, or the ST7789 LCD on the
// GEEK), restores the saved image choice and screen from NVS and starts the "display" and
// "disp_img" tasks. Call once at start-up; ESP_ERR_NO_MEM or the panel's init error on failure.
esp_err_t display_svc_start(void);

// Network state for the toolbar and the status screen (copied). Entering soft-AP mode switches
// to the status screen. Non-blocking; any task.
void display_svc_set_network(const display_net_t *net);
// Hold automatic redraws until set_network() reports STA or AP, or max_ms passes (called at
// boot and when a station starts connecting, before DISPLAY_NET_NONE is reported).
void display_svc_hold_for_network(uint32_t max_ms);
// Status screen on/off (a user action: drawn at once). Non-blocking; any task.
void display_svc_toggle_status(void);
void display_svc_show_status(bool on);
// Refresh now even if nothing changed.
void display_svc_refresh(void);
// Snapshots (copies) of the display state and of the current image choice; any task.
void display_svc_get_state(display_state_t *out);
void display_svc_get_image(display_image_t *out);
// Power-off page: waits for a refresh in progress, draws a full-screen "Powered off" page
// and returns when the panel shows it (or after timeout_ms). The display task draws nothing
// afterwards. The page is not remembered as shown, so the next boot redraws the screen that
// was shown before (image or status).
esp_err_t display_svc_power_off_page(uint32_t timeout_ms);

// Shows an image (and switches to the image screen):
//   data == NULL: the file `path` on the SD card;
//   data != NULL: the image in memory; unless dry_run it is first written to `path` (a new
//                 file; the caller picks a free name), and only if it decodes.
// dry_run: changes nothing and returns res->png, a PNG of the whole screen as it would look
// (toolbar + this image). Errors: ESP_ERR_NOT_FOUND (no such file), ESP_ERR_INVALID_STATE
// (file busy), ESP_ERR_INVALID_RESPONSE (no SD card), and the image_codec errors; res->msg
// says why.
esp_err_t display_svc_set_image(const char *path, const uint8_t *data, size_t len, const img_opts_t *opts,
                                bool dry_run, display_result_t *res);
// res->png: the screen as it is now (or as it will be after the refresh in progress).
esp_err_t display_svc_preview(display_result_t *res);
// Draws on a copy of the current image area. Unless dry_run the result is saved as
// /images/draw-YYYYMMDD-HHMMSS.png and shown (res->path). dry_run: res->png only.
esp_err_t display_svc_draw(const display_op_t *ops, size_t n, bool dry_run, display_result_t *res);
// Fills the image area with one colour (saved in NVS; no file).
esp_err_t display_svc_clear(gfx_color_t color, display_result_t *res);

// Cost of the last image job (for tuning and the API).
typedef struct {
    const char *kind;         // "set", "dry_run", "preview", "draw", "clear"; NULL = none yet
    esp_err_t err;
    uint32_t ms;
    size_t psram_peak_used;   // free PSRAM before the job minus the lowest free during it
    size_t psram_min_free;
    size_t internal_min_free; // lowest free internal heap during the job
} display_job_stats_t;
void display_svc_job_stats(display_job_stats_t *out);

#ifdef __cplusplus
}
#endif

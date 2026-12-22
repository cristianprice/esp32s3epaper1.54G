#include "display_svc.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include "epd_1in54g.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gfx.h"
#include "nvs.h"
#include "sys_info.h"

static const char *TAG = "display";

#define TOOLBAR_H        DISPLAY_TOOLBAR_H
#define AREA_BYTES       ((EPD_HEIGHT - TOOLBAR_H) * EPD_ROW_LEN)
#define BOOT_SETTLE_US   (15LL * 1000 * 1000)
#define MIN_INTERVAL_US  (60LL * 1000 * 1000)
#define BATT_CHECK_US    (5LL * 60 * 1000 * 1000)
#define BATT_HYST        2      // percent
#define IDLE_WAIT_MS     10000
#define COALESCE_MS      400
#define LOADING_POLL_MS  200
#define BOOT_SD_WAIT_MS  15000  // at boot, wait this long for the card before "image missing"
// The boot decode reads the card through sd_service's 16 KB internal DMA buffer; starting it
// after Wi-Fi's start-up peak keeps the two off the internal heap at the same time. Automatic
// redraws wait 15 s after boot anyway.
#define BOOT_DECODE_AFTER_US (8LL * 1000 * 1000)
#define IMG_TASK_STACK   16384  // PSRAM
#define READ_BUF         (32 * 1024)
#define NVS_NS           "display"

typedef struct {
    display_screen_t screen;
    display_net_t net;
    int batt_pct;   // 10 % steps, -1 unknown
    bool usb;
} model_t;

static QueueHandle_t s_wake;              // depth 1, latest wins
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static display_state_t s_state;           // guarded by s_mux
static bool s_user_pending, s_force_pending;
static int64_t s_hold_until_us;           // guarded by s_mux; 0 = no network hold

static bool s_power_off;                  // guarded by s_mux
static SemaphoreHandle_t s_power_off_done;
static uint8_t *s_frame;                  // composed screen, PSRAM (display task)
static uint32_t s_shown_hash;
static bool s_shown_known;

// Current image: s_img and the layer s_image (rows TOOLBAR_H..199 used), guarded by s_img_mtx.
static SemaphoreHandle_t s_img_mtx;
static display_image_t s_img;
static uint8_t *s_image;
static bool s_cfg_dirty;                  // s_img changed: the display task saves it to NVS

// Image task
typedef enum { JOB_SET, JOB_PREVIEW, JOB_DRAW, JOB_CLEAR } job_type_t;
typedef struct {
    job_type_t type;
    const char *path;
    const uint8_t *data;
    size_t len;
    img_opts_t opts;
    bool dry_run;
    const display_op_t *ops;
    size_t n_ops;
    epd_color_t color;
    display_result_t *res;
    esp_err_t err;
    SemaphoreHandle_t done;
} img_job_t;
static QueueHandle_t s_jobs;
// One job at a time from submit() to its completion (and the boot decode). A binary semaphore,
// not a mutex: no priority inheritance boosting a long decode. Callers wait for it
// at most JOB_GATE_WAIT_MS, so an HTTP handler is never stuck behind a queue of long decodes.
// Waiting for the gate rather than for `done` keeps the job (on the caller's stack) valid: once
// queued, a job is always waited for to the end.
static SemaphoreHandle_t s_job_gate;
#define JOB_GATE_WAIT_MS 30000
static display_job_stats_t s_job_stats;   // guarded by s_img_mtx
// Low-water marks while a job runs, sampled every 2 ms by an esp_timer (heap_caps' own local
// minimum monitor would hide these lows from the global minimum afterwards).
static esp_timer_handle_t s_sampler;
static volatile size_t s_ps_low, s_in_low;

static void sample_heaps(void *arg)
{
    (void)arg;
    const size_t ps = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    const size_t in = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (ps < s_ps_low) {
        s_ps_low = ps;
    }
    if (in < s_in_low) {
        s_in_low = in;
    }
}
static uint8_t *s_work;                   // image task: candidate layer, PSRAM
static uint8_t *s_pframe;                 // image task: preview frame, PSRAM

static void img_lock(void)
{
    xSemaphoreTake(s_img_mtx, portMAX_DELAY);
}

static void img_unlock(void)
{
    xSemaphoreGive(s_img_mtx);
}

// ---- requests ----

static void wake(bool user, bool force)
{
    portENTER_CRITICAL(&s_mux);
    s_user_pending |= user;
    s_force_pending |= force;
    portEXIT_CRITICAL(&s_mux);
    if (s_wake != NULL) {
        const uint8_t token = 1;
        xQueueOverwrite(s_wake, &token);
    }
}

void display_svc_set_network(const display_net_t *net)
{
    portENTER_CRITICAL(&s_mux);
    const bool enter_ap = net->mode == DISPLAY_NET_AP && s_state.net.mode != DISPLAY_NET_AP;
    s_state.net = *net;
    s_state.net.ssid[sizeof s_state.net.ssid - 1] = '\0';
    s_state.net.ip[sizeof s_state.net.ip - 1] = '\0';
    s_state.net.host[sizeof s_state.net.host - 1] = '\0';
    if (net->mode != DISPLAY_NET_NONE) {
        s_hold_until_us = 0;
    }
    if (enter_ap) {
        // PLAN 5: the status screen (SSID, URLs) is shown while in soft-AP mode. This is an
        // automatic change, so it still follows the redraw policy.
        s_state.screen = DISPLAY_SCREEN_STATUS;
    }
    portEXIT_CRITICAL(&s_mux);
    wake(false, false);
}

void display_svc_hold_for_network(uint32_t max_ms)
{
    portENTER_CRITICAL(&s_mux);
    s_hold_until_us = esp_timer_get_time() + (int64_t)max_ms * 1000;
    portEXIT_CRITICAL(&s_mux);
}

void display_svc_show_status(bool on)
{
    portENTER_CRITICAL(&s_mux);
    s_state.screen = on ? DISPLAY_SCREEN_STATUS : DISPLAY_SCREEN_IMAGE;
    portEXIT_CRITICAL(&s_mux);
    wake(true, false);
}

void display_svc_toggle_status(void)
{
    portENTER_CRITICAL(&s_mux);
    s_state.screen = s_state.screen == DISPLAY_SCREEN_STATUS ? DISPLAY_SCREEN_IMAGE : DISPLAY_SCREEN_STATUS;
    portEXIT_CRITICAL(&s_mux);
    wake(true, false);
}

void display_svc_refresh(void)
{
    wake(true, true);
}

void display_svc_get_state(display_state_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_state;
    portEXIT_CRITICAL(&s_mux);
}

void display_svc_get_image(display_image_t *out)
{
    img_lock();
    *out = s_img;
    img_unlock();
}

esp_err_t display_svc_power_off_page(uint32_t timeout_ms)
{
    if (s_power_off_done == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&s_mux);
    s_power_off = true;
    portEXIT_CRITICAL(&s_mux);
    wake(true, true);
    return xSemaphoreTake(s_power_off_done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

// ---- rendering ----

static void text_centered(uint8_t *fb, int y, const char *s, const sFONT *f, epd_color_t fg)
{
    gfx_text(fb, (EPD_WIDTH - gfx_text_width(s, f)) / 2, y, s, f, fg, GFX_TRANSPARENT);
}

static const char *fw_version(void)
{
    return esp_app_get_description()->version;
}

// Placeholder image area; with `missing` set, a note names the file that could not be shown.
static void render_placeholder(uint8_t *fb, const char *missing)
{
    epd_buf_fill(fb, EPD_WHITE);
    text_centered(fb, 36, "SimStation-154G", &Font16, EPD_BLACK);
    gfx_fill_rect(fb, 30, 56, 140, 2, EPD_RED);
    text_centered(fb, 66, "ESP32-S3-ePaper-1.54G", &Font12, EPD_BLACK);
    char line[48];
    snprintf(line, sizeof line, "fw %.24s", fw_version());
    text_centered(fb, 88, line, &Font12, EPD_BLACK);
    if (missing) {
        gfx_fill_rect(fb, 20, 116, 160, 26, EPD_RED);
        text_centered(fb, 123, "image missing", &Font12, EPD_WHITE);
        const char *base = strrchr(missing, '/');
        base = base ? base + 1 : missing;
        snprintf(line, sizeof line, "%.38s", base);
        text_centered(fb, 148, line, &Font8, EPD_BLACK);
    } else {
        gfx_fill_rect(fb, 20, 122, 160, 26, EPD_YELLOW);
        text_centered(fb, 129, "no image set", &Font12, EPD_BLACK);
    }
    text_centered(fb, 182, "PWR: status screen", &Font8, EPD_BLACK);
}

static void render_toolbar(uint8_t *fb, const model_t *m)
{
    epd_buf_fill_rect(fb, 0, 0, EPD_WIDTH, TOOLBAR_H, EPD_WHITE);
    gfx_hline(fb, 0, TOOLBAR_H - 1, EPD_WIDTH, EPD_BLACK);

    char left[24];
    switch (m->net.mode) {
    case DISPLAY_NET_STA:
        snprintf(left, sizeof left, "%s", m->net.ip);
        break;
    case DISPLAY_NET_AP:
        snprintf(left, sizeof left, "AP %s", m->net.ip);
        break;
    default:
        snprintf(left, sizeof left, "no wifi");
        break;
    }
    gfx_glyph(fb, 1, 1, m->net.mode == DISPLAY_NET_NONE ? GFX_GLYPH_WIFI_OFF : GFX_GLYPH_WIFI_ON, EPD_BLACK);
    gfx_text(fb, 11, 1, left, &Font8, EPD_BLACK, GFX_TRANSPARENT);

    char right[8] = "";
    if (m->usb) {
        snprintf(right, sizeof right, "USB");
    } else if (m->batt_pct >= 0) {
        snprintf(right, sizeof right, "%d%%", m->batt_pct);
    } else {
        return;
    }
    const int tx = EPD_WIDTH - 1 - gfx_text_width(right, &Font8);
    gfx_text(fb, tx, 1, right, &Font8, EPD_BLACK, GFX_TRANSPARENT);
    if (m->usb) {
        gfx_glyph(fb, tx - 9, 1, GFX_GLYPH_PLUG, EPD_BLACK);
    } else {
        gfx_glyph_battery(fb, tx - 9, 1, (m->batt_pct + 12) / 25, EPD_BLACK);
    }
}

// A value line: Font12 when it fits the width, otherwise Font8.
static void value_line(uint8_t *fb, int y, const char *s)
{
    const sFONT *f = gfx_text_width(s, &Font12) <= EPD_WIDTH - 8 ? &Font12 : &Font8;
    gfx_text(fb, 8, f == &Font12 ? y : y + 2, s, f, EPD_BLACK, GFX_TRANSPARENT);
}

static void render_status(uint8_t *fb, const model_t *m)
{
    char s[64];
    epd_buf_fill(fb, EPD_WHITE);
    gfx_fill_rect(fb, 0, 0, EPD_WIDTH, 22, EPD_BLACK);
    text_centered(fb, 3, "SimStation-154G", &Font16, EPD_WHITE);

    int y = 27;
    switch (m->net.mode) {
    case DISPLAY_NET_STA:
        snprintf(s, sizeof s, "Wi-Fi %.26s", m->net.ssid);
        break;
    case DISPLAY_NET_AP:
        snprintf(s, sizeof s, "AP %.26s", m->net.ssid);
        break;
    default:
        snprintf(s, sizeof s, "Wi-Fi: not connected");
        break;
    }
    gfx_text(fb, 2, y, s, &Font12, EPD_BLACK, GFX_TRANSPARENT);
    y += 14;

    if (m->net.mode == DISPLAY_NET_NONE) {
        y += 8;
        value_line(fb, y, "Web, MCP, FTP and SNMP");
        value_line(fb, y + 14, "start once Wi-Fi is up.");
    } else {
        snprintf(s, sizeof s, "IP %s", m->net.ip);
        gfx_text(fb, 2, y, s, &Font12, EPD_BLACK, GFX_TRANSPARENT);
        y += 16;
        gfx_text(fb, 2, y, "Web", &Font12, EPD_RED, GFX_TRANSPARENT);
        y += 12;
        snprintf(s, sizeof s, "http://%s:8080/", m->net.ip);
        value_line(fb, y, s);
        y += 14;
        gfx_text(fb, 2, y, "MCP", &Font12, EPD_RED, GFX_TRANSPARENT);
        y += 12;
        snprintf(s, sizeof s, "http://%s:8080/mcp", m->net.ip);
        value_line(fb, y, s);
        y += 14;
        snprintf(s, sizeof s, "ftp://%s/", m->net.ip);
        gfx_text(fb, 2, y, "FTP", &Font12, EPD_RED, GFX_TRANSPARENT);
        gfx_text(fb, 34, y + 2, s, &Font8, EPD_BLACK, GFX_TRANSPARENT);
        y += 14;
        snprintf(s, sizeof s, "udp %s:161", m->net.ip);
        gfx_text(fb, 2, y, "SNMP", &Font12, EPD_RED, GFX_TRANSPARENT);
        gfx_text(fb, 34, y + 2, s, &Font8, EPD_BLACK, GFX_TRANSPARENT);
        y += 14;
        if (m->net.host[0]) {
            snprintf(s, sizeof s, "%.32s.local", m->net.host);
            gfx_text(fb, 2, y, "Host", &Font12, EPD_RED, GFX_TRANSPARENT);
            gfx_text(fb, 34, y + 2, s, &Font8, EPD_BLACK, GFX_TRANSPARENT);
            y += 14;
        }
        if (m->net.mode == DISPLAY_NET_AP) {
            gfx_text(fb, 2, y, "Open network, no password", &Font8, EPD_BLACK, GFX_TRANSPARENT);
        }
    }

    if (m->usb) {
        snprintf(s, sizeof s, "Power: USB");
    } else if (m->batt_pct >= 0) {
        snprintf(s, sizeof s, "Battery: %d%%", m->batt_pct);
    } else {
        snprintf(s, sizeof s, "Battery: ?");
    }
    gfx_text(fb, 2, 162, s, &Font12, EPD_BLACK, GFX_TRANSPARENT);

    gfx_hline(fb, 0, 180, EPD_WIDTH, EPD_BLACK);
    snprintf(s, sizeof s, "fw %.30s", fw_version());
    gfx_text(fb, 2, 183, s, &Font8, EPD_BLACK, GFX_TRANSPARENT);
    gfx_text(fb, 2, 191, "PWR: back to image", &Font8, EPD_BLACK, GFX_TRANSPARENT);
}

static void render_power_off(uint8_t *fb)
{
    epd_buf_fill(fb, EPD_WHITE);
    gfx_fill_rect(fb, 0, 0, EPD_WIDTH, 22, EPD_BLACK);
    text_centered(fb, 3, "SimStation-154G", &Font16, EPD_WHITE);
    text_centered(fb, 62, "Powered off", &Font24, EPD_BLACK);
    gfx_fill_rect(fb, 30, 92, 140, 3, EPD_RED);
    gfx_fill_rect(fb, 14, 112, 172, 44, EPD_YELLOW);
    text_centered(fb, 118, "Press PWR", &Font16, EPD_BLACK);
    text_centered(fb, 137, "to turn on", &Font16, EPD_BLACK);
    gfx_hline(fb, 0, 180, EPD_WIDTH, EPD_BLACK);
    char s[48];
    snprintf(s, sizeof s, "fw %.30s", fw_version());
    gfx_text(fb, 2, 186, s, &Font8, EPD_BLACK, GFX_TRANSPARENT);
}

// Composes the screen of model m with the image layer (rows TOOLBAR_H.. of `layer`).
static void compose(uint8_t *fb, const model_t *m, const uint8_t *layer)
{
    if (m->screen == DISPLAY_SCREEN_STATUS) {
        render_status(fb, m);
        return;
    }
    memcpy(fb + TOOLBAR_H * EPD_ROW_LEN, layer + TOOLBAR_H * EPD_ROW_LEN, AREA_BYTES);
    render_toolbar(fb, m);
}

static model_t current_model(void)
{
    model_t m;
    portENTER_CRITICAL(&s_mux);
    m = (model_t){ .screen = s_state.screen, .net = s_state.net, .batt_pct = s_state.battery_pct, .usb = s_state.usb };
    portEXIT_CRITICAL(&s_mux);
    return m;
}

static uint32_t fnv1a(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    while (n--) {
        h = (h ^ *p++) * 16777619u;
    }
    return h;
}

// ---- persistence (display task only: NVS needs an internal stack) ----

static void load_shown(display_screen_t *screen)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t sc;
    // The screen is restored even when the hash is gone (power-off page or an interrupted
    // refresh): the panel content is then unknown and gets redrawn.
    if (nvs_get_u8(h, "screen", &sc) == ESP_OK) {
        *screen = sc ? DISPLAY_SCREEN_STATUS : DISPLAY_SCREEN_IMAGE;
        s_shown_known = nvs_get_u32(h, "hash", &s_shown_hash) == ESP_OK;
    }
    nvs_close(h);
}

static void save_shown(display_screen_t screen)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u32(h, "hash", s_shown_hash);
    nvs_set_u8(h, "screen", screen == DISPLAY_SCREEN_STATUS);
    nvs_commit(h);
    nvs_close(h);
}

static void forget_shown(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_erase_key(h, "hash");
    nvs_commit(h);
    nvs_close(h);
}

static void load_image_cfg(display_image_t *img)
{
    memset(img, 0, sizeof *img);
    img->opts = (img_opts_t)IMG_OPTS_DEFAULT;
    img->color = EPD_WHITE;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t kind = 0, fit = 0, dith = 0, color = EPD_WHITE;
    uint16_t rot = 0;
    size_t len = sizeof img->path;
    nvs_get_u8(h, "img_kind", &kind);
    nvs_get_u8(h, "img_fit", &fit);
    nvs_get_u8(h, "img_dith", &dith);
    nvs_get_u8(h, "img_color", &color);
    nvs_get_u16(h, "img_rot", &rot);
    if (kind == DISPLAY_IMG_FILE && nvs_get_str(h, "img_path", img->path, &len) != ESP_OK) {
        kind = DISPLAY_IMG_NONE;
    }
    nvs_close(h);
    img->kind = kind <= DISPLAY_IMG_COLOR ? (display_img_kind_t)kind : DISPLAY_IMG_NONE;
    img->opts.rotate = image_codec_valid_rotate(rot) ? rot : 0;
    img->opts.fit = fit <= IMG_FIT_STRETCH ? (img_fit_t)fit : IMG_FIT_FIT;
    img->opts.dither = dith <= IMG_DITHER_NONE ? (img_dither_t)dith : IMG_DITHER_FS;
    img->color = (epd_color_t)(color & 3);
}

static void save_image_cfg(const display_image_t *img)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u8(h, "img_kind", (uint8_t)img->kind);
    nvs_set_str(h, "img_path", img->kind == DISPLAY_IMG_FILE ? img->path : "");
    nvs_set_u16(h, "img_rot", img->opts.rotate);
    nvs_set_u8(h, "img_fit", (uint8_t)img->opts.fit);
    nvs_set_u8(h, "img_dith", (uint8_t)img->opts.dither);
    nvs_set_u8(h, "img_color", (uint8_t)img->color);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "image saved: %s", img->kind == DISPLAY_IMG_FILE ? img->path :
             img->kind == DISPLAY_IMG_COLOR ? "colour" : "none");
}

// ---- display task ----

static int batt_step(int shown, int pct)
{
    if (shown < 0) {
        return pct / 10 * 10;
    }
    while (shown < 100 && pct >= (shown + 10 + BATT_HYST < 100 ? shown + 10 + BATT_HYST : 100)) {
        shown += 10;
    }
    while (shown > 0 && pct < shown - BATT_HYST) {
        shown -= 10;
    }
    return shown;
}

static void display_task(void *arg)
{
    (void)arg;
    int batt_pct = -1;
    bool usb = false;
    int64_t next_batt = 0, last_refresh = 0;
    TickType_t wait = 0;
    display_image_t *cfg = heap_caps_malloc(sizeof *cfg, MALLOC_CAP_SPIRAM);  // NVS copy of s_img

    for (;;) {
        uint8_t token;
        if (xQueueReceive(s_wake, &token, wait) == pdTRUE) {
            // Coalesce bursts (a double press nets to no change and costs no refresh).
            vTaskDelay(pdMS_TO_TICKS(COALESCE_MS));
            xQueueReceive(s_wake, &token, 0);
        }
        const int64_t now = esp_timer_get_time();

        portENTER_CRITICAL(&s_mux);
        const bool power_off = s_power_off;
        portEXIT_CRITICAL(&s_mux);
        if (power_off) {
            ESP_LOGW(TAG, "power-off page");
            portENTER_CRITICAL(&s_mux);
            s_state.refreshing = true;
            portEXIT_CRITICAL(&s_mux);
            s_shown_known = false;
            forget_shown();
            render_power_off(s_frame);
            const esp_err_t err = epd_show(s_frame);
            ESP_LOGW(TAG, "power-off page shown: %s", esp_err_to_name(err));
            portENTER_CRITICAL(&s_mux);
            s_state.refreshing = false;
            s_state.last_err = err;
            portEXIT_CRITICAL(&s_mux);
            xSemaphoreGive(s_power_off_done);
            for (;;) {
                vTaskDelay(portMAX_DELAY);  // nothing more is drawn until power-off
            }
        }

        // A new image (or colour) was chosen: save it.
        img_lock();
        const bool dirty = s_cfg_dirty && cfg != NULL;
        if (dirty) {
            *cfg = s_img;
            s_cfg_dirty = false;
        }
        const bool loading = s_img.loading;
        img_unlock();
        if (dirty) {
            save_image_cfg(cfg);
        }

        sys_battery_t b;
        sys_info_battery(&b);
        if (b.valid) {
            usb = b.usb;
            if (batt_pct < 0 || now >= next_batt) {
                batt_pct = batt_step(batt_pct, b.percent);
                next_batt = now + BATT_CHECK_US;
            }
        }

        model_t m;
        bool user, force;
        int64_t hold_until;
        portENTER_CRITICAL(&s_mux);
        hold_until = s_hold_until_us;
        s_state.battery_pct = batt_pct;
        s_state.usb = usb;
        m = (model_t){ .screen = s_state.screen, .net = s_state.net, .batt_pct = batt_pct, .usb = usb };
        portEXIT_CRITICAL(&s_mux);

        if (loading && m.screen == DISPLAY_SCREEN_IMAGE) {
            // The image file is still being decoded at boot: nothing to compare yet.
            wait = pdMS_TO_TICKS(LOADING_POLL_MS);
            continue;
        }
        portENTER_CRITICAL(&s_mux);
        user = s_user_pending;
        force = s_force_pending;
        s_user_pending = s_force_pending = false;
        portEXIT_CRITICAL(&s_mux);

        img_lock();
        compose(s_frame, &m, s_image);
        img_unlock();
        const uint32_t hash = fnv1a(s_frame, EPD_BUF_LEN);
        wait = pdMS_TO_TICKS(IDLE_WAIT_MS);
        if (s_shown_known && hash == s_shown_hash && !force) {
            continue;
        }

        if (!user && !force) {
            // Automatic change: wait for boot to settle and the minimum interval.
            int64_t ready = BOOT_SETTLE_US;
            if (last_refresh != 0 && last_refresh + MIN_INTERVAL_US > ready) {
                ready = last_refresh + MIN_INTERVAL_US;
            }
            if (hold_until > ready) {
                ready = hold_until;  // Wi-Fi still connecting after boot
            }
            if (now < ready || !b.valid) {
                const int64_t ms = b.valid ? (ready - now) / 1000 + 1 : 1000;
                wait = pdMS_TO_TICKS(ms < IDLE_WAIT_MS ? ms : IDLE_WAIT_MS);
                continue;
            }
        }

        ESP_LOGI(TAG, "refresh: %s screen, %s (%s), battery %d%% usb=%d%s",
                 m.screen == DISPLAY_SCREEN_STATUS ? "status" : "image",
                 m.net.mode == DISPLAY_NET_NONE ? "no wifi" : m.net.mode == DISPLAY_NET_AP ? "AP" : "STA",
                 m.net.ip, m.batt_pct, m.usb, force ? " (forced)" : user ? " (user)" : "");
        portENTER_CRITICAL(&s_mux);
        s_state.refreshing = true;
        portEXIT_CRITICAL(&s_mux);

        // Until this refresh completes the panel content is unknown (a reset or an error
        // mid-refresh must not leave a stale "already shown" hash behind).
        s_shown_known = false;
        forget_shown();
        const int64_t t0 = esp_timer_get_time();
        const esp_err_t err = epd_show(s_frame);
        last_refresh = esp_timer_get_time();
        ESP_LOGI(TAG, "refresh done: %s in %lld ms", esp_err_to_name(err), (last_refresh - t0) / 1000);
        if (err == ESP_OK) {
            s_shown_hash = hash;
            s_shown_known = true;
            save_shown(m.screen);
        }
        const time_t wall = time(NULL);

        portENTER_CRITICAL(&s_mux);
        s_state.refreshing = false;
        s_state.last_err = err;
        s_state.last_refresh_us = last_refresh;
        s_state.last_refresh_time = wall > 1700000000 ? wall : 0;
        s_state.refresh_count++;
        portEXIT_CRITICAL(&s_mux);
        wait = 0; // re-evaluate at once: requests may have arrived during the refresh
    }
}

// ---- image task ----

typedef struct {
    sd_file_t *f;
    uint8_t *buf;
    size_t cap, len, pos;
} file_rd_t;

static int file_read(void *ctx, uint8_t *dst, size_t n)
{
    file_rd_t *r = ctx;
    size_t done = 0;
    while (done < n) {
        if (r->pos == r->len) {
            if (n - done >= r->cap) {
                // Big request (a whole JPEG): straight into the caller's buffer.
                const ssize_t k = sd_read(r->f, dst + done, n - done, NULL);
                if (k < 0) {
                    return done ? (int)done : -1;
                }
                done += (size_t)k;
                if (k == 0) {
                    break;
                }
                continue;
            }
            const ssize_t k = sd_read(r->f, r->buf, r->cap, NULL);
            if (k <= 0) {
                return done ? (int)done : (int)k;
            }
            r->len = (size_t)k;
            r->pos = 0;
        }
        size_t k = r->len - r->pos;
        if (k > n - done) {
            k = n - done;
        }
        memcpy(dst + done, r->buf + r->pos, k);
        r->pos += k;
        done += k;
    }
    return (int)done;
}

static esp_err_t sd_failure(esp_err_t err, const char *path, display_result_t *res)
{
    snprintf(res->msg, sizeof res->msg, "%s: %s", path, sd_err_str(err));
    return err;
}

// Decodes the file `path` into `layer` (rows TOOLBAR_H..).
static esp_err_t decode_file(const char *path, const img_opts_t *opts, uint8_t *layer, display_result_t *res)
{
    sd_entry_t st;
    esp_err_t err = sd_stat(path, &st);
    if (err != ESP_OK) {
        return sd_failure(err, path, res);
    }
    if (st.dir) {
        snprintf(res->msg, sizeof res->msg, "%s is a folder", path);
        return ESP_ERR_INVALID_ARG;
    }
    sd_file_t *f;
    err = sd_open(path, SD_OPEN_READ, &f);
    if (err != ESP_OK) {
        return sd_failure(err, path, res);
    }
    size_t cap = 0;
    file_rd_t rd = { .f = f, .buf = sd_buf_alloc(READ_BUF, &cap) };
    rd.cap = cap;
    if (rd.buf == NULL) {
        sd_close(f);
        snprintf(res->msg, sizeof res->msg, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    const img_reader_t in = { .read = file_read, .ctx = &rd, .size = (size_t)st.size };
    err = image_codec_render(&in, opts, layer, TOOLBAR_H, &res->info, res->msg, sizeof res->msg);
    sd_buf_free(rd.buf);
    sd_close(f);
    return err;
}

static esp_err_t write_file(const char *path, const uint8_t *data, size_t len, display_result_t *res)
{
    sd_entry_t st;
    if (sd_stat(path, &st) == ESP_OK) {
        snprintf(res->msg, sizeof res->msg, "%s already exists", path);
        return ESP_ERR_NOT_ALLOWED;
    }
    sd_file_t *f;
    esp_err_t err = sd_open(path, SD_OPEN_WRITE, &f);
    if (err != ESP_OK) {
        return sd_failure(err, path, res);
    }
    sd_reserve(f, len);
    size_t off = 0;
    while (err == ESP_OK && off < len) {
        const size_t k = len - off < 65536 ? len - off : 65536;
        if (sd_write(f, data + off, k, &err) != (ssize_t)k) {
            if (err == ESP_OK) {
                err = ESP_FAIL;
            }
            break;
        }
        off += k;
    }
    const esp_err_t cerr = sd_close(f);
    if (err == ESP_OK) {
        err = cerr;
    }
    if (err != ESP_OK) {
        sd_remove(path);
        return sd_failure(err, path, res);
    }
    return ESP_OK;
}

// Makes `layer` (rows TOOLBAR_H..) the shown image and switches to the image screen.
static esp_err_t commit(display_img_kind_t kind, const char *path, const img_opts_t *opts, epd_color_t color,
                        const uint8_t *layer, const img_info_t *info, display_result_t *res)
{
    char old[SD_VPATH_MAX] = "";
    img_lock();
    if (s_img.kind == DISPLAY_IMG_FILE && !s_img.missing && !s_img.loading) {
        strlcpy(old, s_img.path, sizeof old);
    }
    img_unlock();
    const bool same = kind == DISPLAY_IMG_FILE && old[0] && strcasecmp(old, path) == 0;
    if (kind == DISPLAY_IMG_FILE && !same) {
        const char *owner = NULL;
        const esp_err_t err = sd_file_lock(path, "display");
        if (err != ESP_OK) {
            sd_file_busy(path, &owner);
            snprintf(res->msg, sizeof res->msg, "%s is busy (%s)", path, owner ? owner : "in use");
            return err;
        }
    }
    img_lock();
    s_img.kind = kind;
    if (kind == DISPLAY_IMG_FILE) {
        strlcpy(s_img.path, path, sizeof s_img.path);
        s_img.opts = *opts;
        s_img.info = *info;
    } else {
        s_img.path[0] = '\0';
        memset(&s_img.info, 0, sizeof s_img.info);
    }
    s_img.color = color;
    s_img.missing = false;
    s_img.loading = false;
    s_img.error[0] = '\0';
    const time_t now = time(NULL);
    s_img.set_time = now > 1700000000 ? now : 0;
    memcpy(s_image + TOOLBAR_H * EPD_ROW_LEN, layer + TOOLBAR_H * EPD_ROW_LEN, AREA_BYTES);
    s_cfg_dirty = true;
    img_unlock();
    if (old[0] && !same) {
        sd_file_unlock(old);
    }
    portENTER_CRITICAL(&s_mux);
    s_state.screen = DISPLAY_SCREEN_IMAGE;
    portEXIT_CRITICAL(&s_mux);
    wake(true, false);
    if (kind == DISPLAY_IMG_FILE) {
        strlcpy(res->path, path, sizeof res->path);
    }
    return ESP_OK;
}

// res->png = the screen of model m with `layer`.
static esp_err_t preview_png(const model_t *m, const uint8_t *layer, display_result_t *res)
{
    compose(s_pframe, m, layer);
    const esp_err_t err = image_codec_encode_png(s_pframe, 0, EPD_HEIGHT, &res->png, &res->png_len);
    if (err != ESP_OK) {
        snprintf(res->msg, sizeof res->msg, "PNG encode failed: %s", esp_err_to_name(err));
    }
    return err;
}

static const sFONT *font_for(int size)
{
    switch (size) {
    case 8: return &Font8;
    case 16: return &Font16;
    case 20: return &Font20;
    case 24: return &Font24;
    default: return &Font12;
    }
}

static void draw_ops(uint8_t *fb, const display_op_t *ops, size_t n)
{
    const int oy = TOOLBAR_H;
    for (size_t i = 0; i < n; i++) {
        const display_op_t *o = &ops[i];
        switch (o->type) {
        case DISPLAY_OP_CLEAR:
            epd_buf_fill_rect(fb, 0, oy, EPD_WIDTH, EPD_HEIGHT - oy, o->color);
            break;
        case DISPLAY_OP_TEXT:
            if (o->text) {
                gfx_text(fb, o->x, o->y + oy, o->text, font_for(o->size), o->color, o->bg);
            }
            break;
        case DISPLAY_OP_RECT:
            if (o->fill) {
                gfx_fill_rect(fb, o->x, o->y + oy, o->w, o->h, o->color);
            } else {
                gfx_rect(fb, o->x, o->y + oy, o->w, o->h, o->color);
            }
            break;
        case DISPLAY_OP_LINE:
            gfx_line(fb, o->x, o->y + oy, o->x1, o->y1 + oy, o->color);
            break;
        }
    }
    // Rows above the image area may have been drawn on: they are never used.
}

// A free name /images/draw-YYYYMMDD-HHMMSS[-n].png
static void draw_path(char *out, size_t len)
{
    char stamp[24];
    const time_t now = time(NULL);
    if (now > 1700000000) {
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    } else {
        snprintf(stamp, sizeof stamp, "up%lld", (long long)(esp_timer_get_time() / 1000000));
    }
    for (int i = 0; i < 100; i++) {
        if (i == 0) {
            snprintf(out, len, DISPLAY_IMAGES_DIR "/draw-%s.png", stamp);
        } else {
            snprintf(out, len, DISPLAY_IMAGES_DIR "/draw-%s-%d.png", stamp, i);
        }
        sd_entry_t st;
        if (sd_stat(out, &st) != ESP_OK) {
            return;
        }
    }
}

static esp_err_t run_job(img_job_t *j)
{
    display_result_t *res = j->res;
    model_t m = current_model();
    esp_err_t err;
    switch (j->type) {
    case JOB_PREVIEW:
        img_lock();
        memcpy(s_work, s_image, EPD_BUF_LEN);
        img_unlock();
        return preview_png(&m, s_work, res);

    case JOB_SET: {
        if (j->data) {
            img_mem_ctx_t mc;
            img_reader_t in;
            image_codec_mem_reader(&in, &mc, j->data, j->len);
            err = image_codec_render(&in, &j->opts, s_work, TOOLBAR_H, &res->info, res->msg, sizeof res->msg);
        } else {
            err = decode_file(j->path, &j->opts, s_work, res);
        }
        if (err != ESP_OK) {
            return err;
        }
        if (j->dry_run) {
            m.screen = DISPLAY_SCREEN_IMAGE;
            return preview_png(&m, s_work, res);
        }
        if (j->data) {
            err = write_file(j->path, j->data, j->len, res);
            if (err != ESP_OK) {
                return err;
            }
        }
        return commit(DISPLAY_IMG_FILE, j->path, &j->opts, EPD_WHITE, s_work, &res->info, res);
    }

    case JOB_DRAW: {
        img_lock();
        memcpy(s_work, s_image, EPD_BUF_LEN);
        img_unlock();
        draw_ops(s_work, j->ops, j->n_ops);
        if (j->dry_run) {
            m.screen = DISPLAY_SCREEN_IMAGE;
            return preview_png(&m, s_work, res);
        }
        uint8_t *png = NULL;
        size_t len = 0;
        err = image_codec_encode_png(s_work, TOOLBAR_H, EPD_HEIGHT - TOOLBAR_H, &png, &len);
        if (err != ESP_OK) {
            snprintf(res->msg, sizeof res->msg, "PNG encode failed: %s", esp_err_to_name(err));
            return err;
        }
        char path[SD_VPATH_MAX];
        draw_path(path, sizeof path);
        err = write_file(path, png, len, res);
        image_codec_free(png);
        if (err != ESP_OK) {
            return err;
        }
        // Shown 1:1 without dithering, so decoding the file at boot gives the same pixels.
        const img_opts_t o = { .rotate = 0, .fit = IMG_FIT_STRETCH, .dither = IMG_DITHER_NONE };
        res->info = (img_info_t){ .format = IMG_FMT_PNG, .width = EPD_WIDTH, .height = EPD_HEIGHT - TOOLBAR_H,
                                  .decoded_w = EPD_WIDTH, .decoded_h = EPD_HEIGHT - TOOLBAR_H, .scale_den = 1 };
        return commit(DISPLAY_IMG_FILE, path, &o, EPD_WHITE, s_work, &res->info, res);
    }

    case JOB_CLEAR:
        epd_buf_fill_rect(s_work, 0, TOOLBAR_H, EPD_WIDTH, EPD_HEIGHT - TOOLBAR_H, j->color);
        return commit(DISPLAY_IMG_COLOR, "", NULL, j->color, s_work, NULL, res);
    }
    return ESP_ERR_INVALID_ARG;
}

// Runs one queued job if one arrives within `wait`.
static void serve_jobs(TickType_t wait)
{
    img_job_t *j;
    if (xQueueReceive(s_jobs, &j, wait) != pdTRUE) {
        return;
    }
    // Memory low-water marks of this job alone.
    const size_t ps0 = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    s_ps_low = SIZE_MAX;
    s_in_low = SIZE_MAX;
    sample_heaps(NULL);
    if (s_sampler) {
        esp_timer_start_periodic(s_sampler, 2000);
    }
    const int64_t t0 = esp_timer_get_time();
    j->err = run_job(j);
    const uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    if (s_sampler) {
        esp_timer_stop(s_sampler);
    }
    sample_heaps(NULL);
    const size_t ps_min = s_ps_low;
    const size_t in_min = s_in_low;
    static const char *const KIND[] = { "set", "preview", "draw", "clear" };
    img_lock();
    s_job_stats = (display_job_stats_t){
        .kind = j->type == JOB_SET && j->dry_run ? "dry_run" : KIND[j->type], .err = j->err, .ms = ms,
        .psram_peak_used = ps0 > ps_min ? ps0 - ps_min : 0, .psram_min_free = ps_min,
        .internal_min_free = in_min };
    img_unlock();
    ESP_LOGI(TAG, "%s job: %s in %lu ms; PSRAM peak use %u KB (min free %u KB), internal min free %u B (sampled)",
             s_job_stats.kind, esp_err_to_name(j->err), (unsigned long)ms, (unsigned)(s_job_stats.psram_peak_used / 1024),
             (unsigned)(ps_min / 1024), (unsigned)in_min);
    xSemaphoreGive(j->done);
}

static bool still_loading(void)
{
    img_lock();
    const bool l = s_img.loading;
    img_unlock();
    return l;
}

// At boot: decode the saved image file (waiting for the card), or draw the colour / placeholder.
// Requests (previews, a new image) are served meanwhile; a new image cancels the boot decode.
static void boot_load(void)
{
    img_lock();
    const display_image_t cur = s_img;
    img_unlock();
    if (cur.kind == DISPLAY_IMG_COLOR) {
        img_lock();
        epd_buf_fill_rect(s_image, 0, TOOLBAR_H, EPD_WIDTH, EPD_HEIGHT - TOOLBAR_H, cur.color);
        img_unlock();
        return;
    }
    if (cur.kind != DISPLAY_IMG_FILE) {
        return;
    }
    while (esp_timer_get_time() < BOOT_DECODE_AFTER_US && still_loading()) {
        serve_jobs(pdMS_TO_TICKS(100));
    }
    const int64_t sd_deadline = esp_timer_get_time() + (int64_t)BOOT_SD_WAIT_MS * 1000;
    while (!sd_is_mounted() && esp_timer_get_time() < sd_deadline && still_loading()) {
        serve_jobs(pdMS_TO_TICKS(100));
    }
    if (!still_loading()) {
        ESP_LOGI(TAG, "boot image replaced before it was decoded");
        return;
    }
    // Hold the job gate for the decode, serving the job of a caller that holds it meanwhile.
    while (xSemaphoreTake(s_job_gate, 0) != pdTRUE) {
        serve_jobs(pdMS_TO_TICKS(20));
    }
    if (!still_loading()) {  // a job served meanwhile chose a new image
        xSemaphoreGive(s_job_gate);
        ESP_LOGI(TAG, "boot image replaced before it was decoded");
        return;
    }
    display_result_t *res = heap_caps_calloc(1, sizeof *res, MALLOC_CAP_SPIRAM);
    esp_err_t err = ESP_ERR_NO_MEM;
    if (res) {
        err = sd_is_mounted() ? decode_file(cur.path, &cur.opts, s_work, res) : ESP_ERR_INVALID_RESPONSE;
        if (err == ESP_ERR_INVALID_RESPONSE && res->msg[0] == '\0') {
            snprintf(res->msg, sizeof res->msg, "no SD card");
        }
    }
    xSemaphoreGive(s_job_gate);
    img_lock();
    if (!s_img.loading) {
        // A new image was set while this decode ran (a job cannot run meanwhile, but stay safe).
        img_unlock();
        heap_caps_free(res);
        return;
    }
    if (err == ESP_OK && sd_file_lock(cur.path, "display") != ESP_OK) {
        ESP_LOGW(TAG, "%s: could not lock it", cur.path);
    }
    if (err == ESP_OK) {
        memcpy(s_image + TOOLBAR_H * EPD_ROW_LEN, s_work + TOOLBAR_H * EPD_ROW_LEN, AREA_BYTES);
        s_img.info = res->info;
    } else {
        render_placeholder(s_image, cur.path);
        s_img.missing = true;
        strlcpy(s_img.error, res ? res->msg : "out of memory", sizeof s_img.error);
    }
    s_img.loading = false;
    img_unlock();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "image %s restored", cur.path);
    } else {
        ESP_LOGW(TAG, "image %s missing: %s", cur.path, res ? res->msg : "out of memory");
    }
    heap_caps_free(res);
    wake(false, false);
}

static void img_task(void *arg)
{
    (void)arg;
    boot_load();
    for (;;) {
        serve_jobs(portMAX_DELAY);
    }
}

static esp_err_t submit(img_job_t *j)
{
    memset(j->res, 0, sizeof *j->res);
    if (s_jobs == NULL) {
        snprintf(j->res->msg, sizeof j->res->msg, "display not started");
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_job_gate, pdMS_TO_TICKS(JOB_GATE_WAIT_MS)) != pdTRUE) {
        snprintf(j->res->msg, sizeof j->res->msg, "display busy: waited %d s for other image jobs, retry",
                 JOB_GATE_WAIT_MS / 1000);
        return ESP_ERR_TIMEOUT;
    }
    j->done = xSemaphoreCreateBinary();
    if (j->done == NULL) {
        xSemaphoreGive(s_job_gate);
        return ESP_ERR_NO_MEM;
    }
    xQueueSend(s_jobs, &j, portMAX_DELAY);  // the gate allows one job: the queue has room
    xSemaphoreTake(j->done, portMAX_DELAY);
    vSemaphoreDelete(j->done);
    xSemaphoreGive(s_job_gate);
    return j->err;
}

esp_err_t display_svc_set_image(const char *path, const uint8_t *data, size_t len, const img_opts_t *opts,
                                bool dry_run, display_result_t *res)
{
    if ((path == NULL && (data == NULL || !dry_run)) || opts == NULL) {
        memset(res, 0, sizeof *res);
        snprintf(res->msg, sizeof res->msg, "a path is required");
        return ESP_ERR_INVALID_ARG;
    }
    img_job_t j = { .type = JOB_SET, .path = path, .data = data, .len = len, .opts = *opts,
                    .dry_run = dry_run, .res = res };
    return submit(&j);
}

void display_svc_job_stats(display_job_stats_t *out)
{
    img_lock();
    *out = s_job_stats;
    img_unlock();
}

esp_err_t display_svc_preview(display_result_t *res)
{
    img_job_t j = { .type = JOB_PREVIEW, .res = res };
    return submit(&j);
}

esp_err_t display_svc_draw(const display_op_t *ops, size_t n, bool dry_run, display_result_t *res)
{
    img_job_t j = { .type = JOB_DRAW, .ops = ops, .n_ops = n, .dry_run = dry_run, .res = res };
    return submit(&j);
}

esp_err_t display_svc_clear(epd_color_t color, display_result_t *res)
{
    img_job_t j = { .type = JOB_CLEAR, .color = color, .res = res };
    return submit(&j);
}

esp_err_t display_svc_start(void)
{
    s_frame = heap_caps_malloc(EPD_BUF_LEN, MALLOC_CAP_SPIRAM);
    s_image = heap_caps_malloc(EPD_BUF_LEN, MALLOC_CAP_SPIRAM);
    s_work = heap_caps_malloc(EPD_BUF_LEN, MALLOC_CAP_SPIRAM);
    s_pframe = heap_caps_malloc(EPD_BUF_LEN, MALLOC_CAP_SPIRAM);
    s_wake = xQueueCreate(1, sizeof(uint8_t));
    s_jobs = xQueueCreate(4, sizeof(img_job_t *));
    s_power_off_done = xSemaphoreCreateBinary();
    s_img_mtx = xSemaphoreCreateMutex();
    s_job_gate = xSemaphoreCreateBinary();
    if (s_job_gate) {
        xSemaphoreGive(s_job_gate);  // free
    }
    if (s_frame == NULL || s_image == NULL || s_work == NULL || s_pframe == NULL || s_wake == NULL ||
        s_jobs == NULL || s_power_off_done == NULL || s_img_mtx == NULL || s_job_gate == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = epd_bus_init();
    if (err != ESP_OK) {
        return err;
    }
    load_image_cfg(&s_img);
    render_placeholder(s_image, NULL);
    s_img.loading = s_img.kind == DISPLAY_IMG_FILE;

    display_screen_t screen = DISPLAY_SCREEN_STATUS; // first boot shows the status screen
    load_shown(&screen);
    s_state.screen = screen;
    s_state.battery_pct = -1;
    ESP_LOGI(TAG, "panel shows %s (hash %08lx); image: %s", s_shown_known ? (screen == DISPLAY_SCREEN_STATUS ? "status" : "image") : "unknown content",
             (unsigned long)s_shown_hash, s_img.kind == DISPLAY_IMG_FILE ? s_img.path :
             s_img.kind == DISPLAY_IMG_COLOR ? "colour" : "none");

    const esp_timer_create_args_t ta = { .callback = sample_heaps, .name = "img_mem" };
    if (esp_timer_create(&ta, &s_sampler) != ESP_OK) {
        s_sampler = NULL;  // job statistics without the sampled lows
    }
    if (xTaskCreatePinnedToCoreWithCaps(img_task, "disp_img", IMG_TASK_STACK, NULL, 2, NULL, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return xTaskCreate(display_task, "display", 4096, NULL, 3, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

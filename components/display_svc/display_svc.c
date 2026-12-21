#include "display_svc.h"

#include <stdio.h>
#include <string.h>
#include "epd_1in54g.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gfx.h"
#include "nvs.h"
#include "sys_info.h"

static const char *TAG = "display";

#define TOOLBAR_H        10
#define BOOT_SETTLE_US   (15LL * 1000 * 1000)
#define MIN_INTERVAL_US  (60LL * 1000 * 1000)
#define BATT_CHECK_US    (5LL * 60 * 1000 * 1000)
#define BATT_HYST        2      // percent
#define IDLE_WAIT_MS     10000
#define COALESCE_MS      400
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
static uint8_t *s_frame;                  // composed screen, PSRAM
static uint8_t *s_image;                  // image layer (rows TOOLBAR_H..199 used), PSRAM
static uint32_t s_shown_hash;
static bool s_shown_known;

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

static void render_placeholder(uint8_t *fb)
{
    epd_buf_fill(fb, EPD_WHITE);
    text_centered(fb, 36, "SimStation-154G", &Font16, EPD_BLACK);
    gfx_fill_rect(fb, 30, 56, 140, 2, EPD_RED);
    text_centered(fb, 66, "ESP32-S3-ePaper-1.54G", &Font12, EPD_BLACK);
    char line[40];
    snprintf(line, sizeof line, "fw %.24s", fw_version());
    text_centered(fb, 88, line, &Font12, EPD_BLACK);
    gfx_fill_rect(fb, 20, 122, 160, 26, EPD_YELLOW);
    text_centered(fb, 129, "no image set", &Font12, EPD_BLACK);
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
        y += 28 + 50;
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

static void render(uint8_t *fb, const model_t *m)
{
    if (m->screen == DISPLAY_SCREEN_STATUS) {
        render_status(fb, m);
        return;
    }
    memcpy(fb + TOOLBAR_H * EPD_ROW_LEN, s_image + TOOLBAR_H * EPD_ROW_LEN,
           (EPD_HEIGHT - TOOLBAR_H) * EPD_ROW_LEN);
    render_toolbar(fb, m);
}

void display_svc_render(uint8_t *fb)
{
    model_t m;
    portENTER_CRITICAL(&s_mux);
    m = (model_t){ .screen = s_state.screen, .net = s_state.net,
                   .batt_pct = s_state.battery_pct, .usb = s_state.usb };
    portEXIT_CRITICAL(&s_mux);
    render(fb, &m);
}

static uint32_t fnv1a(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    while (n--) {
        h = (h ^ *p++) * 16777619u;
    }
    return h;
}

// ---- persistence ----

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

// ---- task ----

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
        user = s_user_pending;
        force = s_force_pending;
        s_user_pending = s_force_pending = false;
        portEXIT_CRITICAL(&s_mux);

        render(s_frame, &m);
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

        portENTER_CRITICAL(&s_mux);
        s_state.refreshing = false;
        s_state.last_err = err;
        s_state.last_refresh_us = last_refresh;
        s_state.refresh_count++;
        portEXIT_CRITICAL(&s_mux);
        wait = 0; // re-evaluate at once: requests may have arrived during the refresh
    }
}

esp_err_t display_svc_start(void)
{
    s_frame = heap_caps_malloc(EPD_BUF_LEN, MALLOC_CAP_SPIRAM);
    s_image = heap_caps_malloc(EPD_BUF_LEN, MALLOC_CAP_SPIRAM);
    s_wake = xQueueCreate(1, sizeof(uint8_t));
    s_power_off_done = xSemaphoreCreateBinary();
    if (s_frame == NULL || s_image == NULL || s_wake == NULL || s_power_off_done == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = epd_bus_init();
    if (err != ESP_OK) {
        return err;
    }
    render_placeholder(s_image);

    display_screen_t screen = DISPLAY_SCREEN_STATUS; // first boot shows the status screen
    load_shown(&screen);
    s_state.screen = screen;
    s_state.battery_pct = -1;
    ESP_LOGI(TAG, "panel shows %s (hash %08lx)", s_shown_known ? (screen == DISPLAY_SCREEN_STATUS ? "status" : "image") : "unknown content",
             (unsigned long)s_shown_hash);

    return xTaskCreate(display_task, "display", 4096, NULL, 3, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

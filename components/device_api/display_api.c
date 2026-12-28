// Display: functions shared by REST and MCP (state JSON, options, upload names, draw
// operations) and the /api/display REST routes.
//
//   GET  /api/display            state, current image, last refresh, cost of the last image job
//   POST /api/display/image      JSON {path, rotate, fit, dither, dry_run}  (a file on the card)
//                                or a raw image body (?name=&rotate=&fit=&dither=&dry_run=1),
//                                saved to /images/ first; dry_run answers image/png
//   GET  /api/display/preview    image/png of the whole screen as it is (or will be)
//   POST /api/display/clear      {"color": "white"}
//   POST /api/display/draw       {"ops": [...], "dry_run": false}
//   POST /api/display/status     (rest.c) status screen on/off
//
// All routes exist on every board; the board decides what they draw. E-paper (epaper154g):
// 200x190 image area, 4 colours, dithered, a refresh takes about 20 s. LCD (GEEK): 240x119
// image area below a 16 px toolbar, RGB565 full colour, dither is accepted and ignored,
// colours also take #rrggbb (gfx_parse_color()), and the screen updates at once. The largest
// upload is IMG_MAX_FILE_BYTES (BOARD_IMG_MAX_FILE_BYTES: 4 MB e-paper, 256 KB on the GEEK).
//
// Image jobs run in display_svc's "disp_img" task (PSRAM stack) one at a time; a caller
// waits at most about 30 s for its turn, then gets 503 with Retry-After (hardening M5).
// Result structs and draw-op arrays are allocated in PSRAM.
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "board.h"
#include "device_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "http_server.h"
#include "net_services.h"

static const char *TAG = "display_api";

// Most draw operations accepted in one request.
#define MAX_OPS 64

bool api_display_parse_color(const char *s, gfx_color_t *out)
{
    return gfx_parse_color(s, out);
}

const char *api_display_color_name(gfx_color_t c, char *buf, size_t len)
{
    return gfx_color_name(c, buf, len);
}

// ESP_ERR_TIMEOUT (image task busy), NO_MEM and INVALID_RESPONSE (card gone) are 503, so
// clients retry; INVALID_SIZE (file too big) is 413, NOT_SUPPORTED (not JPEG/PNG/BMP) 415.
const char *api_display_http_status(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_ARG: return "400 Bad Request";
    case ESP_ERR_NOT_FOUND: return "404 Not Found";
    case ESP_ERR_INVALID_STATE:
    case ESP_ERR_NOT_ALLOWED: return "409 Conflict";
    case ESP_ERR_INVALID_SIZE: return "413 Payload Too Large";
    case ESP_ERR_NOT_SUPPORTED: return "415 Unsupported Media Type";
    case ESP_ERR_INVALID_RESPONSE:
    case ESP_ERR_TIMEOUT:
    case ESP_ERR_NO_MEM: return "503 Service Unavailable";
    default: return "500 Internal Server Error";
    }
}

// ---- JSON ----

// Local time string, or null when t is 0 (unknown or clock not set).
static void add_time(cJSON *o, const char *key, time_t t)
{
    if (t == 0) {
        cJSON_AddNullToObject(o, key);
        return;
    }
    char buf[40];
    net_services_format_local(t, buf, sizeof buf);
    cJSON_AddStringToObject(o, key, buf);
}

// Source image facts and timings; the decoded size only when the JPEG decoder scaled down.
static cJSON *info_json(const img_info_t *in)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "format", image_codec_format_name(in->format));
    cJSON_AddNumberToObject(o, "width", in->width);
    cJSON_AddNumberToObject(o, "height", in->height);
    if (in->scale_den > 1) {
        cJSON_AddNumberToObject(o, "decoded_width", in->decoded_w);
        cJSON_AddNumberToObject(o, "decoded_height", in->decoded_h);
        cJSON_AddNumberToObject(o, "decoder_scale", 1.0 / in->scale_den);
    }
    cJSON_AddNumberToObject(o, "decode_ms", in->decode_ms);
    cJSON_AddNumberToObject(o, "render_ms", in->total_ms);
    return o;
}

static void add_opts(cJSON *o, const img_opts_t *op)
{
    cJSON_AddNumberToObject(o, "rotate", op->rotate);
    cJSON_AddStringToObject(o, "fit", image_codec_fit_name(op->fit));
    cJSON_AddStringToObject(o, "dither", image_codec_dither_name(op->dither));
}

// display_image_t holds a path and an error text, so it goes to PSRAM, not the caller's stack.
cJSON *api_display_json(void)
{
    display_state_t s;
    display_svc_get_state(&s);
    display_image_t *img = heap_caps_malloc(sizeof *img, MALLOC_CAP_SPIRAM);
    if (img == NULL) {
        return NULL;
    }
    display_svc_get_image(img);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "refreshing", s.refreshing);
    cJSON_AddStringToObject(o, "screen", s.screen == DISPLAY_SCREEN_STATUS ? "status" : "image");

    cJSON *im = cJSON_AddObjectToObject(o, "image");
    switch (img->kind) {
    case DISPLAY_IMG_FILE:
        cJSON_AddStringToObject(im, "kind", "file");
        cJSON_AddStringToObject(im, "path", img->path);
        add_opts(im, &img->opts);
        if (img->loading) {
            cJSON_AddBoolToObject(im, "loading", true);
        } else if (img->missing) {
            cJSON_AddBoolToObject(im, "missing", true);
            cJSON_AddStringToObject(im, "error", img->error);
        } else {
            cJSON_AddItemToObject(im, "source", info_json(&img->info));
        }
        break;
    case DISPLAY_IMG_COLOR:
        cJSON_AddStringToObject(im, "kind", "color");
        char cbuf[8];
        cJSON_AddStringToObject(im, "color", api_display_color_name(img->color, cbuf, sizeof cbuf));
        break;
    default:
        cJSON_AddStringToObject(im, "kind", "none");
        break;
    }
    add_time(im, "set_at", img->set_time);
    heap_caps_free(img);

    cJSON *tb = cJSON_AddObjectToObject(o, "toolbar");
    const char *mode = s.net.mode == DISPLAY_NET_STA ? "sta" : s.net.mode == DISPLAY_NET_AP ? "ap" : "none";
    cJSON_AddStringToObject(tb, "network", mode);
    cJSON_AddStringToObject(tb, "ip", s.net.ip);
    if (s.battery_pct >= 0) {
        cJSON_AddNumberToObject(tb, "battery_pct", s.battery_pct);
    } else {
        cJSON_AddNullToObject(tb, "battery_pct");
    }
    cJSON_AddBoolToObject(tb, "usb", s.usb);
    cJSON_AddNumberToObject(o, "refresh_count", s.refresh_count);
    if (s.last_refresh_us) {
        cJSON_AddNumberToObject(o, "last_refresh_s_ago",
                                (double)((esp_timer_get_time() - s.last_refresh_us) / 1000000));
    }
    add_time(o, "last_refresh", s.last_refresh_time);
    cJSON_AddStringToObject(o, "last_error", esp_err_to_name(s.last_err));

    display_job_stats_t js;
    display_svc_job_stats(&js);
    if (js.kind) {
        cJSON *j = cJSON_AddObjectToObject(o, "last_job");
        cJSON_AddStringToObject(j, "kind", js.kind);
        cJSON_AddStringToObject(j, "result", esp_err_to_name(js.err));
        cJSON_AddNumberToObject(j, "ms", js.ms);
        cJSON_AddNumberToObject(j, "psram_peak_used", (double)js.psram_peak_used);
        cJSON_AddNumberToObject(j, "psram_min_free", (double)js.psram_min_free);
        cJSON_AddNumberToObject(j, "internal_min_free", (double)js.internal_min_free);
    }
    return o;
}

// Result of an image/clear/draw job: the state plus the file now shown.
cJSON *api_display_result_json(const display_result_t *res)
{
    cJSON *o = api_display_json();
    if (o == NULL) {
        return NULL;
    }
    if (res->path[0]) {
        cJSON_AddStringToObject(o, "shown", res->path);
    }
    if (BOARD_REFRESH_S > 0) {
        char note[128];
        snprintf(note, sizeof note, "The panel refresh takes about %d s; GET /api/display/preview "
                 "(MCP display_get_image) shows the result now.", BOARD_REFRESH_S);
        cJSON_AddStringToObject(o, "note", note);
    } else {
        cJSON_AddStringToObject(o, "note", "The display shows the result at once; GET /api/display/preview "
                                           "(MCP display_get_image) returns it as PNG.");
    }
    return o;
}

void api_display_status(int on)
{
    if (on < 0) {
        display_svc_toggle_status();
    } else {
        display_svc_show_status(on != 0);
    }
}

// ---- options, names, operations ----

// Reads rotate/fit/dither from one object; absent keys keep the value in *out.
static esp_err_t opts_from(const cJSON *in, img_opts_t *out, char *msg, size_t len)
{
    const cJSON *r = cJSON_GetObjectItem(in, "rotate");
    if (r) {
        if (!cJSON_IsNumber(r) || !image_codec_valid_rotate(r->valueint)) {
            snprintf(msg, len, "rotate must be 0, 90, 180 or 270");
            return ESP_ERR_INVALID_ARG;
        }
        out->rotate = (uint16_t)r->valueint;
    }
    const cJSON *f = cJSON_GetObjectItem(in, "fit");
    if (f && (!cJSON_IsString(f) || !image_codec_parse_fit(f->valuestring, &out->fit))) {
        snprintf(msg, len, "fit must be fit (letterbox), fill (crop) or stretch");
        return ESP_ERR_INVALID_ARG;
    }
    const cJSON *d = cJSON_GetObjectItem(in, "dither");
    if (d && (!cJSON_IsString(d) || !image_codec_parse_dither(d->valuestring, &out->dither))) {
        snprintf(msg, len, "dither must be floyd-steinberg or none");
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

// Defaults, then top-level keys, then a nested "options" object (which wins).
esp_err_t api_display_opts(const cJSON *in, img_opts_t *out, char *msg, size_t len)
{
    *out = (img_opts_t)IMG_OPTS_DEFAULT;
    esp_err_t err = opts_from(in, out, msg, len);
    const cJSON *nested = cJSON_GetObjectItem(in, "options");
    if (err == ESP_OK && cJSON_IsObject(nested)) {
        err = opts_from(nested, out, msg, len);
    }
    return err;
}

static const char *ext_for(img_format_t f)
{
    return f == IMG_FMT_JPEG ? "jpg" : f == IMG_FMT_PNG ? "png" : "bmp";
}

// The name is reduced to its last path component and to [A-Za-z0-9._-] (at most 48 chars),
// so an upload cannot escape /images. Without a usable name: a timestamp when the clock is
// set (after 2023), else seconds since boot. Gives up after 1000 taken names.
esp_err_t api_display_upload_path(const char *name, img_format_t fmt, char *out, size_t len)
{
    char base[64] = "";
    if (name && *name) {
        const char *b = strrchr(name, '/');
        b = b ? b + 1 : name;
        const char *bs = strrchr(b, '\\');
        b = bs ? bs + 1 : b;
        size_t n = 0;
        for (; *b && n < 48; b++) {
            const char c = *b;
            base[n++] = isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' ? c : '_';
        }
        base[n] = '\0';
        char *dot = strrchr(base, '.');
        if (dot) {
            *dot = '\0';  // the extension follows the content
        }
        while (n > 0 && (base[strlen(base) - 1] == '.' || base[strlen(base) - 1] == '_')) {
            base[strlen(base) - 1] = '\0';
            n--;
        }
    }
    if (base[0] == '\0' || base[0] == '.') {
        const time_t now = time(NULL);
        if (now > 1700000000) {
            struct tm tm;
            localtime_r(&now, &tm);
            strftime(base, sizeof base, "upload-%Y%m%d-%H%M%S", &tm);
        } else {
            snprintf(base, sizeof base, "upload-up%lld", (long long)(esp_timer_get_time() / 1000000));
        }
    }
    sd_mkdir(DISPLAY_IMAGES_DIR, true);
    for (int i = 0; i < 1000; i++) {
        if (i == 0) {
            snprintf(out, len, DISPLAY_IMAGES_DIR "/%s.%s", base, ext_for(fmt));
        } else {
            snprintf(out, len, DISPLAY_IMAGES_DIR "/%s-%d.%s", base, i, ext_for(fmt));
        }
        sd_entry_t st;
        const esp_err_t err = sd_stat(out, &st);
        if (err == ESP_ERR_NOT_FOUND) {
            return ESP_OK;
        }
        if (err != ESP_OK) {
            return err;   // no card
        }
    }
    return ESP_ERR_NOT_ALLOWED;
}

// The format is sniffed from the bytes, not taken from the name or Content-Type.
esp_err_t api_display_set_data(const uint8_t *data, size_t len, const char *name, const img_opts_t *o,
                               bool dry_run, display_result_t *res)
{
    const img_format_t fmt = image_codec_sniff(data, len);
    if (fmt == IMG_FMT_UNKNOWN) {
        memset(res, 0, sizeof *res);
        snprintf(res->msg, sizeof res->msg, "not a JPEG, PNG or BMP image");
        return ESP_ERR_NOT_SUPPORTED;
    }
    char path[SD_VPATH_MAX] = "";
    if (!dry_run) {
        const esp_err_t err = api_display_upload_path(name, fmt, path, sizeof path);
        if (err != ESP_OK) {
            memset(res, 0, sizeof *res);
            snprintf(res->msg, sizeof res->msg, "cannot save to %s: %s", DISPLAY_IMAGES_DIR, sd_err_str(err));
            return err;
        }
    }
    return display_svc_set_image(dry_run ? NULL : path, data, len, o, dry_run, res);
}

// The path is normalised (no '..'); the card root is not a file.
esp_err_t api_display_set_path(const char *path, const img_opts_t *o, bool dry_run, display_result_t *res)
{
    char v[SD_VPATH_MAX];
    if (path == NULL || sd_path_normalize(path, v, sizeof v) != ESP_OK || strcmp(v, "/") == 0) {
        memset(res, 0, sizeof *res);
        snprintf(res->msg, sizeof res->msg, "invalid path (a file on the card such as /images/a.jpg)");
        return ESP_ERR_INVALID_ARG;
    }
    return display_svc_set_image(v, NULL, 0, o, dry_run, res);
}

// Integer field or def, clamped to -1000..1000 so drawing code never sees huge values.
static int num(const cJSON *o, const char *k, int def)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    if (!cJSON_IsNumber(v)) {
        return def;
    }
    const double d = v->valuedouble;
    return d < -1000 ? -1000 : d > 1000 ? 1000 : (int)d;
}

esp_err_t api_display_parse_ops(const cJSON *arr, display_op_t **out, size_t *n, char *msg, size_t len)
{
    *out = NULL;
    *n = 0;
    const int count = cJSON_GetArraySize(arr);
    if (!cJSON_IsArray(arr) || count < 1 || count > MAX_OPS) {
        snprintf(msg, len, "ops must be an array of 1..%d operations", MAX_OPS);
        return ESP_ERR_INVALID_ARG;
    }
    display_op_t *ops = heap_caps_calloc((size_t)count, sizeof *ops, MALLOC_CAP_SPIRAM);
    if (ops == NULL) {
        snprintf(msg, len, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    int i = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        display_op_t *o = &ops[i];
        const char *op = cJSON_GetStringValue(cJSON_GetObjectItem(it, "op"));
        const char *col = cJSON_GetStringValue(cJSON_GetObjectItem(it, "color"));
        o->color = GFX_BLACK;
        o->bg = -1;
        if (!cJSON_IsObject(it) || op == NULL) {
            snprintf(msg, len, "ops[%d]: an object with \"op\" (clear, text, rect, line) is required", i);
            goto bad;
        }
        if (col && !api_display_parse_color(col, &o->color)) {
            snprintf(msg, len, "ops[%d]: color must be " GFX_COLORS_HELP, i);
            goto bad;
        }
        o->x = num(it, "x", 0);
        o->y = num(it, "y", 0);
        if (strcmp(op, "clear") == 0) {
            o->type = DISPLAY_OP_CLEAR;
            if (col == NULL) {
                o->color = GFX_WHITE;
            }
        } else if (strcmp(op, "text") == 0) {
            o->type = DISPLAY_OP_TEXT;
            o->text = cJSON_GetStringValue(cJSON_GetObjectItem(it, "text"));
            o->size = num(it, "size", 12);
            const char *bg = cJSON_GetStringValue(cJSON_GetObjectItem(it, "bg"));
            gfx_color_t bgc;
            if (bg && api_display_parse_color(bg, &bgc)) {
                o->bg = bgc;
            }
            if (o->text == NULL || (o->size != 8 && o->size != 12 && o->size != 16 && o->size != 20 && o->size != 24)) {
                snprintf(msg, len, "ops[%d]: text needs \"text\" and size 8, 12, 16, 20 or 24", i);
                goto bad;
            }
        } else if (strcmp(op, "rect") == 0) {
            o->type = DISPLAY_OP_RECT;
            o->w = num(it, "w", 0);
            o->h = num(it, "h", 0);
            o->fill = cJSON_IsTrue(cJSON_GetObjectItem(it, "fill"));
            if (o->w <= 0 || o->h <= 0) {
                snprintf(msg, len, "ops[%d]: rect needs w and h > 0", i);
                goto bad;
            }
        } else if (strcmp(op, "line") == 0) {
            o->type = DISPLAY_OP_LINE;
            o->x1 = num(it, "x1", o->x);
            o->y1 = num(it, "y1", o->y);
        } else {
            snprintf(msg, len, "ops[%d]: unknown op '%s' (clear, text, rect, line)", i, op);
            goto bad;
        }
        i++;
    }
    *out = ops;
    *n = (size_t)count;
    return ESP_OK;
bad:
    heap_caps_free(ops);
    return ESP_ERR_INVALID_ARG;
}

// ---- REST ----

// Zeroed result in PSRAM; on failure a 503 has already been sent.
static display_result_t *new_result(httpd_req_t *req)
{
    display_result_t *res = heap_caps_calloc(1, sizeof *res, MALLOC_CAP_SPIRAM);
    if (res == NULL) {
        http_send_error(req, "503 Service Unavailable", "out of memory");
    }
    return res;
}

// Sends res->png (a preview) and frees it; X-Image-Info describes the source image.
static esp_err_t send_png(httpd_req_t *req, display_result_t *res)
{
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    char info[96] = "";
    if (res->info.format != IMG_FMT_UNKNOWN) {
        snprintf(info, sizeof info, "%s %dx%d, decoded %dx%d, %lu ms", image_codec_format_name(res->info.format),
                 res->info.width, res->info.height, res->info.decoded_w, res->info.decoded_h,
                 (unsigned long)res->info.total_ms);
        httpd_resp_set_hdr(req, "X-Image-Info", info);
    }
    const esp_err_t err = httpd_resp_send(req, (const char *)res->png, (ssize_t)res->png_len);
    image_codec_free(res->png);
    res->png = NULL;
    return err;
}

// Error -> status line from api_display_http_status(); success -> PNG (dry runs, preview) or
// the result JSON. Frees res in every case.
static esp_err_t send_result(httpd_req_t *req, esp_err_t err, display_result_t *res, bool png)
{
    esp_err_t r;
    if (err != ESP_OK) {
        if (err == ESP_ERR_TIMEOUT) {
            httpd_resp_set_hdr(req, "Retry-After", "5");
        }
        r = http_send_error(req, api_display_http_status(err), "%s", res->msg[0] ? res->msg : esp_err_to_name(err));
    } else if (png) {
        r = send_png(req, res);
    } else {
        cJSON *o = api_display_result_json(res);
        r = o ? http_send_json(req, NULL, o) : http_send_error(req, "500 Internal Server Error", "out of memory");
    }
    image_codec_free(res->png);
    heap_caps_free(res);
    return r;
}

// ?key=1 or ?key=true.
static bool query_bool(httpd_req_t *req, const char *key)
{
    char v[8];
    return http_query_str(req, key, v, sizeof v) && (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0);
}

// Runs in an http_server worker (PSRAM stack: no flash writes here; the display task saves the
// settings). JSON body = a file on the card; anything else = the image itself.
static esp_err_t post_image_async(httpd_req_t *req)
{
    char ctype[48] = "";
    httpd_req_get_hdr_value_str(req, "Content-Type", ctype, sizeof ctype);
    char msg[160];
    display_result_t *res;
    esp_err_t err;
    if (strncasecmp(ctype, "application/json", 16) == 0) {
        cJSON *in = http_recv_json(req);
        if (in == NULL) {
            return ESP_OK;  // error sent
        }
        img_opts_t o;
        const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(in, "path"));
        const bool dry = cJSON_IsTrue(cJSON_GetObjectItem(in, "dry_run"));
        if (api_display_opts(in, &o, msg, sizeof msg) != ESP_OK || path == NULL) {
            cJSON_Delete(in);
            return http_send_error(req, "400 Bad Request", "%s",
                                   path ? msg : "\"path\" (a file on the card) is required; or send the image itself as the body");
        }
        res = new_result(req);
        if (res == NULL) {
            cJSON_Delete(in);
            return ESP_OK;
        }
        err = api_display_set_path(path, &o, dry, res);
        cJSON_Delete(in);
        return send_result(req, err, res, dry && err == ESP_OK);
    }

    // Raw image body; options in the query.
    img_opts_t o = IMG_OPTS_DEFAULT;
    long rot;
    char fit[16] = "", dith[24] = "", name[80] = "";
    if (http_query_int(req, "rotate", &rot)) {
        if (!image_codec_valid_rotate((int)rot)) {
            return http_send_error(req, "400 Bad Request", "rotate must be 0, 90, 180 or 270");
        }
        o.rotate = (uint16_t)rot;
    }
    if ((http_query_str(req, "fit", fit, sizeof fit) && !image_codec_parse_fit(fit, &o.fit)) ||
        (http_query_str(req, "dither", dith, sizeof dith) && !image_codec_parse_dither(dith, &o.dither))) {
        return http_send_error(req, "400 Bad Request", "fit: fit|fill|stretch, dither: floyd-steinberg|none");
    }
    http_query_str(req, "name", name, sizeof name);
    const bool dry = query_bool(req, "dry_run");
    if (req->content_len == 0) {
        return http_send_error(req, "400 Bad Request",
                               "send the image (JPEG, PNG or BMP) as the body, or JSON {\"path\": ...}");
    }
    char *body;
    size_t len;
    if (http_recv_body(req, IMG_MAX_FILE_BYTES, &body, &len) != ESP_OK) {
        return ESP_FAIL;  // answered (413/503) or the connection broke; the body was not read
    }
    res = new_result(req);
    if (res == NULL) {
        http_psram_free(body);
        return ESP_OK;
    }
    err = api_display_set_data((const uint8_t *)body, len, name, &o, dry, res);
    http_psram_free(body);
    return send_result(req, err, res, dry && err == ESP_OK);
}

// POST /api/display/image: handed to an async worker so a large body does not hold httpd.
static esp_err_t post_image(httpd_req_t *req)
{
    return http_run_async(req, post_image_async);
}

// GET /api/display/preview: image/png of the whole screen, toolbar included.
static esp_err_t get_preview(httpd_req_t *req)
{
    display_result_t *res = new_result(req);
    if (res == NULL) {
        return ESP_OK;
    }
    const esp_err_t err = display_svc_preview(res);
    return send_result(req, err, res, err == ESP_OK);
}

// POST /api/display/clear {"color"}: fills the image area (default white); saved in NVS, no file.
static esp_err_t post_clear(httpd_req_t *req)
{
    cJSON *in = http_recv_json(req);
    if (in == NULL) {
        return ESP_OK;
    }
    gfx_color_t c = GFX_WHITE;
    const char *col = cJSON_GetStringValue(cJSON_GetObjectItem(in, "color"));
    const bool ok = col == NULL || api_display_parse_color(col, &c);
    cJSON_Delete(in);
    if (!ok) {
        return http_send_error(req, "400 Bad Request", "color must be " GFX_COLORS_HELP);
    }
    display_result_t *res = new_result(req);
    if (res == NULL) {
        return ESP_OK;
    }
    return send_result(req, display_svc_clear(c, res), res, false);
}

// POST /api/display/draw {"ops": [...], "dry_run"}: draws on a copy of the image area and
// shows it as /images/draw-*.png; dry_run answers a PNG preview and leaves the screen alone.
static esp_err_t post_draw(httpd_req_t *req)
{
    cJSON *in = http_recv_json(req);
    if (in == NULL) {
        return ESP_OK;
    }
    char msg[160];
    display_op_t *ops;
    size_t n;
    if (api_display_parse_ops(cJSON_GetObjectItem(in, "ops"), &ops, &n, msg, sizeof msg) != ESP_OK) {
        cJSON_Delete(in);
        return http_send_error(req, "400 Bad Request", "%s", msg);
    }
    const bool dry = cJSON_IsTrue(cJSON_GetObjectItem(in, "dry_run"));
    display_result_t *res = new_result(req);
    esp_err_t r = ESP_OK;
    if (res) {
        const esp_err_t err = display_svc_draw(ops, n, dry, res);
        r = send_result(req, err, res, dry && err == ESP_OK);
    }
    heap_caps_free(ops);
    cJSON_Delete(in);
    return r;
}

esp_err_t device_api_register_display_rest(void)
{
    static const struct {
        const char *uri;
        httpd_method_t method;
        esp_err_t (*fn)(httpd_req_t *);
    } routes[] = {
        { "/api/display/image", HTTP_POST, post_image },
        { "/api/display/preview", HTTP_GET, get_preview },
        { "/api/display/clear", HTTP_POST, post_clear },
        { "/api/display/draw", HTTP_POST, post_draw },
    };
    esp_err_t first = ESP_OK;
    for (size_t i = 0; i < sizeof routes / sizeof routes[0]; i++) {
        const esp_err_t err = http_server_route(routes[i].uri, routes[i].method, routes[i].fn);
        if (first == ESP_OK) {
            first = err;
        }
    }
    ESP_LOGD(TAG, "display routes: %s", esp_err_to_name(first));
    return first;
}

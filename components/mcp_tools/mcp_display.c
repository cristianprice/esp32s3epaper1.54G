// Display MCP tools: status, set image (SD path or base64 data, with a dry-run preview),
// get the screen as PNG, draw text and shapes, clear, status screen. Thin wrappers over
// device_api / display_svc, like the REST routes.
//
// Tool handlers run in the MCP server's request task (one call at a time, see mcp_tools.h);
// the image calls (set_image, get_image, draw, clear) block until display_svc's disp_img task
// has finished the job. Results and the decoded base64 data are PSRAM. Per board: the D_*
// strings below give the e-paper or LCD (GEEK) wording, sizes and colour schemas in the tool
// descriptions.
#include <stdio.h>
#include <string.h>
#include "board.h"
#include "device_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "mbedtls/base64.h"
#include "mcp_tools.h"
#include "sdkconfig.h"

static const char *TAG = "mcp_display";

// Board-specific wording (e-paper: 4 colours, slow refresh; LCD: RGB565, instant updates).
// Sizes and times come from board.h (BOARD_DISP_W/H, BOARD_TOOLBAR_H, BOARD_IMG_AREA_H,
// BOARD_REFRESH_S); the base64 size limit of display_set_image is computed at registration
// (data_max_kb()). Runtime texts use board_caps().
#define D_STR_(x)      #x
#define D_STR(x)       D_STR_(x)
_Static_assert(BOARD_IMG_AREA_H == BOARD_DISP_H - BOARD_TOOLBAR_H, "BOARD_IMG_AREA_H out of date");
#define D_SCREEN       D_STR(BOARD_DISP_W) "x" D_STR(BOARD_DISP_H)
#define D_AREA_SIZE    D_STR(BOARD_DISP_W) "x" D_STR(BOARD_IMG_AREA_H)
#if BOARD_DISPLAY_EPD
#define D_PANEL        "E-paper"
#define D_AREA         D_AREA_SIZE " image area below the " D_STR(BOARD_TOOLBAR_H) " px toolbar"
#define D_COLOURS      "black, white, yellow, red"
#define D_DITHERED     ", dithered to black/white/yellow/red"
#define D_REFRESH      " (about " D_STR(BOARD_REFRESH_S) " s)"
#define D_STATUS_NOTE  "A refresh of the colour e-paper takes about " D_STR(BOARD_REFRESH_S) " s."
#define D_DITHER_DESC  "floyd-steinberg for photos; none (nearest colour) for flat graphics and text"
#define D_COLOR_SCHEMA "{\"type\":\"string\",\"enum\":[\"black\",\"white\",\"yellow\",\"red\"]}"
#define D_CLEAR_SCHEMA "{\"type\":\"string\",\"enum\":[\"white\",\"black\",\"yellow\",\"red\"],\"default\":\"white\"}"
#else
#define D_PANEL        "LCD"
#define D_AREA         D_AREA_SIZE " image area below the " D_STR(BOARD_TOOLBAR_H) " px toolbar, in full colour (RGB565, no dithering)"
#define D_COLOURS      "named (black, white, yellow, red, green, blue, cyan, orange, grey) or #rrggbb"
#define D_DITHERED     ""
#define D_REFRESH      " (instant)"
#define D_STATUS_NOTE  "The LCD updates at once."
#define D_DITHER_DESC  "accepted for compatibility and ignored: this board shows images in full colour"
#define D_COLOR_SCHEMA "{\"type\":\"string\",\"description\":\"black, white, yellow, red, green, blue, cyan, orange, grey or #rrggbb\"}"
#define D_CLEAR_SCHEMA "{\"type\":\"string\",\"default\":\"white\",\"description\":\"black, white, yellow, red, green, blue, cyan, orange, grey or #rrggbb\"}"
#endif

// Largest image file `data` can carry, in KB: the base64 text (4 chars per 3 bytes) must fit
// in one MCP request (CONFIG_MCP_MAX_BODY_KB), and the file in the image decoder's input limit
// (BOARD_IMG_MAX_FILE_BYTES). GEEK: 144 KB; e-paper: 1536 KB.
static unsigned data_max_kb(void)
{
    unsigned kb = (unsigned)CONFIG_MCP_MAX_BODY_KB * 3u / 4u;
    const unsigned file_kb = (unsigned)(BOARD_IMG_MAX_FILE_BYTES / 1024u);
    return kb < file_kb ? kb : file_kb;
}

// "in the panel's 4 colours (black,white,yellow,red)" or "in full colour (RGB565)".
static void colour_phrase(char *out, size_t len)
{
    const board_caps_t *b = board_caps();
    if (!strcmp(b->display_colors, "rgb565")) {
        snprintf(out, len, "in full colour (RGB565)");
    } else {
        snprintf(out, len, "in the panel's colours (%s)", b->display_colors);
    }
}

// display_result_t is large (paths, message, PNG pointer): allocated in PSRAM, not on the stack.
static display_result_t *new_result(void)
{
    return heap_caps_calloc(1, sizeof(display_result_t), MALLOC_CAP_SPIRAM);
}

static void free_result(display_result_t *r)
{
    if (r) {
        image_codec_free(r->png);
        heap_caps_free(r);
    }
}

// The result of an image call: a PNG (dry run / get) as image content plus a text summary,
// or the display state as JSON.
static esp_err_t finish(mcp_result_t *res, esp_err_t err, display_result_t *r, bool png, const char *what)
{
    if (err != ESP_OK) {
        mcp_result_error(res, "%s", r->msg[0] ? r->msg : esp_err_to_name(err));
    } else if (png) {
        if (mcp_result_image(res, "image/png", r->png, r->png_len) != ESP_OK) {
            mcp_result_error(res, "out of memory encoding the preview");
        } else {
            const board_caps_t *b = board_caps();
            char col[64];
            colour_phrase(col, sizeof col);
            if (r->info.format != IMG_FMT_UNKNOWN) {
                mcp_result_text(res, "%s: %dx%d PNG of the whole screen (%d px toolbar + %dx%d image area) %s. "
                                "Source %s %dx%d, decoded at %dx%d, rendered in %lu ms.",
                                what, b->display_w, b->display_h, b->toolbar_h, b->display_w,
                                b->display_h - b->toolbar_h, col, image_codec_format_name(r->info.format),
                                r->info.width, r->info.height, r->info.decoded_w, r->info.decoded_h,
                                (unsigned long)r->info.total_ms);
            } else {
                mcp_result_text(res, "%s: %dx%d PNG of the whole screen %s.", what, b->display_w, b->display_h, col);
            }
        }
    } else {
        cJSON *o = api_display_result_json(r);
        if (o == NULL) {
            mcp_result_error(res, "out of memory");
        } else {
            mcp_result_json(res, o);
        }
    }
    free_result(r);
    return ESP_OK;
}

static esp_err_t t_display_status(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    cJSON *o = api_display_json();
    if (o == NULL) {
        return mcp_result_error(res, "out of memory");
    }
    mcp_result_json(res, o);
    return ESP_OK;
}

// Exactly one of path / data. data is base64 (a "data:...;base64," URL prefix is skipped) and
// is decoded into a PSRAM buffer of slen / 4 * 3 + 3 bytes, enough for any valid input.
static esp_err_t t_display_set_image(const cJSON *args, mcp_result_t *res)
{
    const char *path = mcp_arg_str(args, "path", NULL);
    const char *data = mcp_arg_str(args, "data", NULL);
    const bool dry = mcp_arg_bool(args, "dry_run", false);
    if ((path == NULL) == (data == NULL)) {
        return mcp_result_error(res, "Pass either 'path' (an image on the SD card, e.g. /images/cat.jpg) or 'data' "
                                     "(base64 JPEG/PNG/BMP, a file of up to %u KB).", data_max_kb());
    }
    char msg[160];
    img_opts_t o;
    if (api_display_opts(args, &o, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    display_result_t *r = new_result();
    if (r == NULL) {
        return mcp_result_error(res, "out of memory");
    }
    esp_err_t err;
    if (path) {
        err = api_display_set_path(path, &o, dry, r);
    } else {
        // Skip a data: URL prefix if the client sent one.
        const char *comma = strncmp(data, "data:", 5) == 0 ? strchr(data, ',') : NULL;
        if (comma) {
            data = comma + 1;
        }
        const size_t slen = strlen(data);
        size_t olen = 0;
        uint8_t *bin = heap_caps_malloc(slen / 4 * 3 + 3, MALLOC_CAP_SPIRAM);
        if (bin == NULL) {
            free_result(r);
            return mcp_result_error(res, "out of memory for %u B of base64", (unsigned)slen);
        }
        if (mbedtls_base64_decode(bin, slen / 4 * 3 + 3, &olen, (const unsigned char *)data, slen) != 0 || olen == 0) {
            heap_caps_free(bin);
            free_result(r);
            return mcp_result_error(res, "'data' is not valid base64");
        }
        err = api_display_set_data(bin, olen, mcp_arg_str(args, "name", NULL), &o, dry, r);
        heap_caps_free(bin);
    }
    ESP_LOGI(TAG, "set_image %s%s: %s", path ? path : "(data)", dry ? " dry run" : "", esp_err_to_name(err));
    return finish(res, err, r, dry, "Dry run (the panel is unchanged)");
}

static esp_err_t t_display_get_image(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    display_result_t *r = new_result();
    if (r == NULL) {
        return mcp_result_error(res, "out of memory");
    }
    return finish(res, display_svc_preview(r), r, true, "The screen as it is now (or will be after the refresh in progress)");
}

static esp_err_t t_display_draw(const cJSON *args, mcp_result_t *res)
{
    char msg[160];
    display_op_t *ops;
    size_t n;
    if (api_display_parse_ops(cJSON_GetObjectItem(args, "ops"), &ops, &n, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    const bool dry = mcp_arg_bool(args, "dry_run", false);
    display_result_t *r = new_result();
    if (r == NULL) {
        heap_caps_free(ops);
        return mcp_result_error(res, "out of memory");
    }
    const esp_err_t err = display_svc_draw(ops, n, dry, r);
    heap_caps_free(ops);
    return finish(res, err, r, dry, "Dry run of the drawing (the panel is unchanged)");
}

static esp_err_t t_display_clear(const cJSON *args, mcp_result_t *res)
{
    gfx_color_t c = GFX_WHITE;
    const char *col = mcp_arg_str(args, "color", "white");
    if (!api_display_parse_color(col, &c)) {
        return mcp_result_error(res, "color must be " GFX_COLORS_HELP);
    }
    display_result_t *r = new_result();
    if (r == NULL) {
        return mcp_result_error(res, "out of memory");
    }
    return finish(res, display_svc_clear(c, r), r, false, "");
}

// on defaults to true when absent or not a boolean.
static esp_err_t t_display_show_status(const cJSON *args, mcp_result_t *res)
{
    const cJSON *on = cJSON_GetObjectItem(args, "on");
    api_display_status(cJSON_IsBool(on) ? cJSON_IsTrue(on) : 1);
    cJSON *o = api_display_json();
    if (o == NULL) {
        return mcp_result_error(res, "out of memory");
    }
    cJSON_AddStringToObject(o, "note", D_STATUS_NOTE);
    mcp_result_json(res, o);
    return ESP_OK;
}

// JSON schema properties of the image options of display_set_image: rotate, fit, dither.
#define OPTS_SCHEMA                                                                                              \
    "\"rotate\":{\"type\":\"integer\",\"enum\":[0,90,180,270],\"default\":0,\"description\":\"clockwise, before fitting\"}," \
    "\"fit\":{\"type\":\"string\",\"enum\":[\"fit\",\"fill\",\"stretch\"],\"default\":\"fit\","                   \
    "\"description\":\"fit: whole image, white bars; fill: cover the area, crop the overflow; stretch: distort\"}," \
    "\"dither\":{\"type\":\"string\",\"enum\":[\"floyd-steinberg\",\"none\"],\"default\":\"floyd-steinberg\","     \
    "\"description\":\"" D_DITHER_DESC "\"}"

// Tool table: name, description (board wording from the D_* macros), input JSON schema, handler.
// Not const: display_set_image's description is formatted with data_max_kb() at registration.
static mcp_tool_t TOOLS[] = {
    { "display_status",
      D_PANEL " state: shown screen (image or status), current image (SD path, rotate/fit/dither, source format "
      "and size, or a solid colour), whether a refresh" D_REFRESH " is running, last refresh time, toolbar "
      "contents (network, IP, battery or USB) and the cost of the last image job (ms, PSRAM).",
      "{\"type\":\"object\",\"properties\":{}}", t_display_status },
    { "display_set_image",
      "Shows a JPEG (baseline; progressive is refused), PNG or BMP in the " D_AREA D_DITHERED ". "
      "Source: `path` of a file on the SD card, or `data` = base64 "
      "of the file (up to %u KB; it is saved as /images/<name or upload-time>.<ext> first). "
      "dry_run=true changes nothing and returns a PNG of how the whole screen would look: use it to check "
      "rotation, fit and dithering before committing. Without dry_run the panel refreshes" D_REFRESH "; the file "
      "on screen is locked against delete/rename until another image is chosen.",
      "{\"type\":\"object\",\"properties\":{"
      "\"path\":{\"type\":\"string\",\"description\":\"image on the SD card, e.g. /images/cat.jpg\"},"
      "\"data\":{\"type\":\"string\",\"description\":\"base64 image file (instead of path)\"},"
      "\"name\":{\"type\":\"string\",\"description\":\"file name for data saved under /images\"},"
      OPTS_SCHEMA ","
      "\"dry_run\":{\"type\":\"boolean\",\"default\":false}}}",
      t_display_set_image },
    { "display_get_image",
      "Returns a " D_SCREEN " PNG of the whole screen as it is now (or will be once the running refresh ends): "
      "toolbar plus image area, or the status page, in the panel's colours.",
      "{\"type\":\"object\",\"properties\":{}}", t_display_get_image },
    { "display_draw",
      "Draws text and shapes on the current image area (" D_AREA_SIZE ", origin top-left below the toolbar; colours "
      D_COLOURS ") and shows the result, saved as /images/draw-<time>.png so it survives a reboot. "
      "Ops run in order: {op:\"clear\",color}, {op:\"text\",x,y,text,size:8|12|16|20|24,color,bg?}, "
      "{op:\"rect\",x,y,w,h,color,fill?}, {op:\"line\",x,y,x1,y1,color}. Text is ASCII, no wrapping; size 12 is "
      "7 px per character, 16 is 11, 24 is 17. dry_run=true returns the PNG preview only.",
      "{\"type\":\"object\",\"properties\":{"
      "\"ops\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":64,\"items\":{\"type\":\"object\",\"properties\":{"
      "\"op\":{\"type\":\"string\",\"enum\":[\"clear\",\"text\",\"rect\",\"line\"]},"
      "\"x\":{\"type\":\"integer\"},\"y\":{\"type\":\"integer\"},\"w\":{\"type\":\"integer\"},\"h\":{\"type\":\"integer\"},"
      "\"x1\":{\"type\":\"integer\"},\"y1\":{\"type\":\"integer\"},\"text\":{\"type\":\"string\"},"
      "\"size\":{\"type\":\"integer\",\"enum\":[8,12,16,20,24]},"
      "\"color\":" D_COLOR_SCHEMA ","
      "\"bg\":" D_COLOR_SCHEMA ","
      "\"fill\":{\"type\":\"boolean\"}},\"required\":[\"op\"]}},"
      "\"dry_run\":{\"type\":\"boolean\",\"default\":false}},\"required\":[\"ops\"]}",
      t_display_draw },
    { "display_clear",
      "Fills the image area with one colour (the toolbar stays) and refreshes the panel" D_REFRESH ".",
      "{\"type\":\"object\",\"properties\":{\"color\":" D_CLEAR_SCHEMA "}}",
      t_display_clear },
    { "display_show_status",
      "Shows (on=true, default) or leaves (on=false) the full-screen status page with SSID, IP, URLs and "
      "hostname. Returns at once; the panel refresh" D_REFRESH ".",
      "{\"type\":\"object\",\"properties\":{\"on\":{\"type\":\"boolean\",\"default\":true}}}",
      t_display_show_status },
};

esp_err_t mcp_tools_register_display(void)
{
    // display_set_image (TOOLS[1]): its description template holds one %u, the data limit;
    // the formatted copy lives as long as the registry (PSRAM, once at boot).
    const char *tmpl = TOOLS[1].description;
    const size_t n = strlen(tmpl) + 16;
    char *d = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (d == NULL) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(d, n, tmpl, data_max_kb());
    TOOLS[1].description = d;
    const esp_err_t err = mcp_tools_register_array(TOOLS, sizeof TOOLS / sizeof TOOLS[0]);
    ESP_LOGI(TAG, "%u display tools registered (%s)", (unsigned)(sizeof TOOLS / sizeof TOOLS[0]), esp_err_to_name(err));
    return err;
}

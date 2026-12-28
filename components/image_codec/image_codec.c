// Image pipeline: decoders (JPEG, PNG, BMP) -> crop + box filter -> bilinear + rotation ->
// dither -> 2bpp (e-paper) or straight to RGB565 (LCD, BOARD_DISPLAY_LCD); PNG encoder for
// frame rows (2-bit palette or 8-bit RGB). See image_codec.h.
//
// Memory: every working buffer (file copy, decoded picture, intermediate image, rows) is PSRAM
// (MALLOC_CAP_SPIRAM); esp_new_jpeg's own allocations are redirected to PSRAM too (see the
// __wrap_ functions and linker.lf), because internal RAM is the scarce resource. On 2 MB PSRAM
// boards (BOARD_PSRAM_SMALL) the JPEG is decoded to RGB565 and the intermediate image is kept
// at most the target size; callers reserve the shared budget (board_psram_take) around a job.
// Threading: no shared state; display_svc runs one job at a time in its image task.
#include "image_codec.h"

#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#if BOARD_DISPLAY_EPD
#include "epd_1in54g.h"
#endif
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "png.h"

static const char *TAG = "image_codec";

const uint8_t IMG_PALETTE[4][3] = {
    { IMG_PAL_BLACK }, { IMG_PAL_WHITE }, { IMG_PAL_YELLOW }, { IMG_PAL_RED },
};

// ---- small helpers ----

static void *ps_alloc(size_t n)
{
    return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void *ps_calloc(size_t n, size_t sz)
{
    return heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void image_codec_free(void *p)
{
    heap_caps_free(p);
}

// Formats the human-readable reason into msg (if given) and returns err, so error paths are
// one line: return fail(msg, ml, ESP_ERR_..., "...").
static esp_err_t fail(char *msg, size_t len, esp_err_t err, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static esp_err_t fail(char *msg, size_t len, esp_err_t err, const char *fmt, ...)
{
    if (msg && len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, len, fmt, ap);
        va_end(ap);
    }
    return err;
}

// img_reader_t.read over a memory buffer: copies up to n bytes, 0 at the end.
static int mem_read(void *ctx, uint8_t *buf, size_t n)
{
    img_mem_ctx_t *m = ctx;
    const size_t left = m->len - m->pos;
    if (n > left) {
        n = left;
    }
    memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return (int)n;
}

void image_codec_mem_reader(img_reader_t *r, img_mem_ctx_t *ctx, const uint8_t *data, size_t len)
{
    *ctx = (img_mem_ctx_t){ .data = data, .len = len, .pos = 0 };
    *r = (img_reader_t){ .read = mem_read, .ctx = ctx, .size = len, .mem = data };
}

// Reads exactly n bytes (false on a short read or an error).
static bool read_full(const img_reader_t *in, void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n > 0) {
        const int r = in->read(in->ctx, p, n);
        if (r <= 0) {
            return false;
        }
        p += r;
        n -= (size_t)r;
    }
    return true;
}

// Discards n bytes of a stream that cannot seek (through a small stack buffer).
static bool skip_bytes(const img_reader_t *in, size_t n)
{
    uint8_t tmp[256];
    while (n > 0) {
        const size_t k = n < sizeof tmp ? n : sizeof tmp;
        if (!read_full(in, tmp, k)) {
            return false;
        }
        n -= k;
    }
    return true;
}

// By magic bytes only: JPEG SOI + marker (FF D8 FF), the 8-byte PNG signature, BMP "BM".
img_format_t image_codec_sniff(const uint8_t *h, size_t n)
{
    if (n >= 3 && h[0] == 0xFF && h[1] == 0xD8 && h[2] == 0xFF) {
        return IMG_FMT_JPEG;
    }
    if (n >= 8 && memcmp(h, "\x89PNG\r\n\x1a\n", 8) == 0) {
        return IMG_FMT_PNG;
    }
    if (n >= 2 && h[0] == 'B' && h[1] == 'M') {
        return IMG_FMT_BMP;
    }
    return IMG_FMT_UNKNOWN;
}

const char *image_codec_format_name(img_format_t f)
{
    switch (f) {
    case IMG_FMT_JPEG: return "jpeg";
    case IMG_FMT_PNG: return "png";
    case IMG_FMT_BMP: return "bmp";
    default: return "unknown";
    }
}

const char *image_codec_fit_name(img_fit_t f)
{
    return f == IMG_FIT_FILL ? "fill" : f == IMG_FIT_STRETCH ? "stretch" : "fit";
}

const char *image_codec_dither_name(img_dither_t d)
{
    return d == IMG_DITHER_NONE ? "none" : "floyd-steinberg";
}

bool image_codec_parse_fit(const char *s, img_fit_t *out)
{
    if (s == NULL || *s == '\0') {
        return true;
    }
    if (strcasecmp(s, "fit") == 0 || strcasecmp(s, "contain") == 0) {
        *out = IMG_FIT_FIT;
    } else if (strcasecmp(s, "fill") == 0 || strcasecmp(s, "cover") == 0 || strcasecmp(s, "crop") == 0) {
        *out = IMG_FIT_FILL;
    } else if (strcasecmp(s, "stretch") == 0) {
        *out = IMG_FIT_STRETCH;
    } else {
        return false;
    }
    return true;
}

bool image_codec_parse_dither(const char *s, img_dither_t *out)
{
    if (s == NULL || *s == '\0') {
        return true;
    }
    if (strcasecmp(s, "floyd-steinberg") == 0 || strcasecmp(s, "fs") == 0 || strcasecmp(s, "floyd") == 0) {
        *out = IMG_DITHER_FS;
    } else if (strcasecmp(s, "none") == 0 || strcasecmp(s, "nearest") == 0) {
        *out = IMG_DITHER_NONE;
    } else {
        return false;
    }
    return true;
}

bool image_codec_valid_rotate(int deg)
{
    return deg == 0 || deg == 90 || deg == 180 || deg == 270;
}

// ---- geometry and the row sink ----
//
// The decoder delivers rows of an image of dw x dh pixels (the original W0 x H0, or smaller
// when the JPEG decoder scaled it). The used rectangle is computed in original pixels (so the
// aspect ratio is exact even when the scaled size was rounded), mapped to delivered pixels,
// box-filtered by integer factors into the intermediate image (1..2x the target; at most the
// target size on BOARD_PSRAM_SMALL boards), and resampled bilinearly into the target
// rectangle of the canvas at the end.

typedef struct {
    int cw, ch;                 // canvas in source orientation (IMG_AREA_W x IMG_AREA_H, swapped for 90/270)
    int tx, ty, tw, th;         // target rectangle inside the canvas
    double rx, ry, rw, rh;      // used source rectangle, original pixels
} geom_t;

typedef struct {
    img_opts_t opts;
    geom_t g;
    int src_w, src_h;           // delivered size
    int sx0, sy0, sw, sh;       // used rectangle, delivered pixels
    int kx, ky, iw, ih;         // box factors, intermediate size
    uint8_t *inter;             // iw*ih*3
    uint32_t *acc;              // iw*3
    int cur_oy, acc_rows;
} sink_t;

// Plans the scaling for an original W0 x H0 picture: FIT shrinks the target rectangle to the
// picture's aspect ratio and centres it (letterbox), FILL keeps the whole canvas as target and
// crops the source to the canvas aspect ratio (centred), STRETCH maps all onto all.
static void geom_plan(geom_t *g, int W0, int H0, const img_opts_t *o)
{
    const bool swap = o->rotate == 90 || o->rotate == 270;
    g->cw = swap ? IMG_AREA_H : IMG_AREA_W;
    g->ch = swap ? IMG_AREA_W : IMG_AREA_H;
    g->rx = g->ry = 0;
    g->rw = W0;
    g->rh = H0;
    g->tx = g->ty = 0;
    g->tw = g->cw;
    g->th = g->ch;
    if (o->fit == IMG_FIT_FIT) {
        const double s = fmin((double)g->cw / W0, (double)g->ch / H0);
        g->tw = (int)lround(W0 * s);
        g->th = (int)lround(H0 * s);
        g->tw = g->tw < 1 ? 1 : g->tw > g->cw ? g->cw : g->tw;
        g->th = g->th < 1 ? 1 : g->th > g->ch ? g->ch : g->th;
        g->tx = (g->cw - g->tw) / 2;
        g->ty = (g->ch - g->th) / 2;
    } else if (o->fit == IMG_FIT_FILL) {
        const double s = fmax((double)g->cw / W0, (double)g->ch / H0);
        g->rw = fmin(W0, g->cw / s);
        g->rh = fmin(H0, g->ch / s);
        g->rx = (W0 - g->rw) / 2;
        g->ry = (H0 - g->rh) / 2;
    }
}

// Smallest ratio of used source pixels to target pixels (original pixels).
static double geom_ratio(const geom_t *g)
{
    return fmin(g->rw / g->tw, g->rh / g->th);
}

// Maps the planned rectangle onto the delivered pixels (dw x dh), chooses the integer box
// factors kx, ky and allocates the intermediate image (PSRAM, white) and one accumulator row.
static esp_err_t sink_init(sink_t *s, const img_opts_t *o, int W0, int H0, int dw, int dh, char *msg, size_t ml)
{
    memset(s, 0, sizeof *s);
    s->opts = *o;
    geom_plan(&s->g, W0, H0, o);
    s->src_w = dw;
    s->src_h = dh;
    const double fx = (double)dw / W0, fy = (double)dh / H0;
    s->sx0 = (int)floor(s->g.rx * fx);
    s->sy0 = (int)floor(s->g.ry * fy);
    s->sw = (int)lround(s->g.rw * fx);
    s->sh = (int)lround(s->g.rh * fy);
    if (s->sw < 1) s->sw = 1;
    if (s->sh < 1) s->sh = 1;
    if (s->sx0 + s->sw > dw) s->sx0 = dw - s->sw;
    if (s->sy0 + s->sh > dh) s->sy0 = dh - s->sh;
    if (s->sx0 < 0) { s->sx0 = 0; s->sw = dw; }
    if (s->sy0 < 0) { s->sy0 = 0; s->sh = dh; }
#if BOARD_PSRAM_SMALL
    // 2 MB PSRAM: box-filter to at most the target size (bilinear then scales up by < 2x), so
    // the intermediate RGB888 copy is at most the target area (240x119x3 = 86 KB), not 1..2x
    // the target in each direction (up to 4x the area).
    s->kx = (s->sw + s->g.tw - 1) / s->g.tw;
    s->ky = (s->sh + s->g.th - 1) / s->g.th;
#else
    s->kx = s->sw / s->g.tw;
    s->ky = s->sh / s->g.th;
#endif
    if (s->kx < 1) s->kx = 1;
    if (s->ky < 1) s->ky = 1;
    s->iw = s->sw / s->kx;
    s->ih = s->sh / s->ky;
    s->inter = ps_alloc((size_t)s->iw * s->ih * 3);
    s->acc = ps_calloc((size_t)s->iw * 3, sizeof(uint32_t));
    s->cur_oy = -1;
    if (s->inter == NULL || s->acc == NULL) {
        return fail(msg, ml, ESP_ERR_NO_MEM, "out of memory for a %dx%d intermediate image", s->iw, s->ih);
    }
    // Rows the decoder never delivers stay white.
    memset(s->inter, 0xFF, (size_t)s->iw * s->ih * 3);
    return ESP_OK;
}

static void sink_free(sink_t *s)
{
    image_codec_free(s->inter);
    image_codec_free(s->acc);
    s->inter = NULL;
    s->acc = NULL;
}

// Writes the accumulated rows as one averaged intermediate row (rounded) and clears the sums.
static void sink_flush(sink_t *s)
{
    if (s->acc_rows == 0 || s->cur_oy < 0) {
        return;
    }
    const uint32_t div = (uint32_t)s->acc_rows * (uint32_t)s->kx;
    uint8_t *o = s->inter + (size_t)s->cur_oy * s->iw * 3;
    for (int i = 0; i < s->iw * 3; i++) {
        o[i] = (uint8_t)((s->acc[i] + div / 2) / div);
        s->acc[i] = 0;
    }
    s->acc_rows = 0;
}

// One delivered row (RGB888, src_w pixels) at row index y; rows may come top-down or bottom-up.
static void sink_row(sink_t *s, int y, const uint8_t *rgb)
{
    if (y < s->sy0 || y >= s->sy0 + s->ky * s->ih) {
        return;
    }
    const int oy = (y - s->sy0) / s->ky;
    if (oy != s->cur_oy) {
        sink_flush(s);
        s->cur_oy = oy;
    }
    const uint8_t *p = rgb + (size_t)s->sx0 * 3;
    uint32_t *a = s->acc;
    if (s->kx == 1) {
        for (int i = 0; i < s->iw * 3; i++) {
            a[i] += p[i];
        }
    } else {
        for (int ix = 0; ix < s->iw; ix++) {
            uint32_t r = 0, g = 0, b = 0;
            for (int k = 0; k < s->kx; k++, p += 3) {
                r += p[0];
                g += p[1];
                b += p[2];
            }
            a[0] += r;
            a[1] += g;
            a[2] += b;
            a += 3;
        }
    }
    s->acc_rows++;
}

static inline int clamp255(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

#if BOARD_DISPLAY_EPD
// Index of the closest of the four panel colours (IMG_PALETTE, epd_color_t order).
static int nearest(int r, int g, int b)
{
    int best = 0, bestd = INT32_MAX;
    for (int i = 0; i < 4; i++) {
        const int dr = r - IMG_PALETTE[i][0], dg = g - IMG_PALETTE[i][1], db = b - IMG_PALETTE[i][2];
        // Weighted RGB distance (green counts most, blue least), close to perceived difference.
        const int d = 3 * dr * dr + 4 * dg * dg + 2 * db * db;
        if (d < bestd) {
            bestd = d;
            best = i;
        }
    }
    return best;
}
#endif

// Samples the intermediate image for output pixel (X, Y) of the IMG_AREA_W x IMG_AREA_H area.
// (X, Y) is first rotated back into the canvas in source orientation (u, v); outside the target
// rectangle it is letterbox white, inside it is bilinear between the four nearest intermediate
// pixels (pixel centres aligned, edges clamped).
static void sample(const sink_t *s, int X, int Y, int *rgb)
{
    const geom_t *g = &s->g;
    int u, v;
    switch (s->opts.rotate) {
    case 90:  u = Y;              v = g->ch - 1 - X; break;
    case 180: u = g->cw - 1 - X;  v = g->ch - 1 - Y; break;
    case 270: u = g->cw - 1 - Y;  v = X;             break;
    default:  u = X;              v = Y;             break;
    }
    u -= g->tx;
    v -= g->ty;
    if (u < 0 || v < 0 || u >= g->tw || v >= g->th) {
        rgb[0] = rgb[1] = rgb[2] = 255;   // letterbox
        return;
    }
    float fx = (u + 0.5f) * s->iw / g->tw - 0.5f;
    float fy = (v + 0.5f) * s->ih / g->th - 0.5f;
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    int x0 = (int)fx, y0 = (int)fy;
    if (x0 > s->iw - 1) x0 = s->iw - 1;
    if (y0 > s->ih - 1) y0 = s->ih - 1;
    const int x1 = x0 + 1 < s->iw ? x0 + 1 : x0;
    const int y1 = y0 + 1 < s->ih ? y0 + 1 : y0;
    const float ax = fx - x0, ay = fy - y0;
    const uint8_t *p00 = s->inter + ((size_t)y0 * s->iw + x0) * 3;
    const uint8_t *p01 = s->inter + ((size_t)y0 * s->iw + x1) * 3;
    const uint8_t *p10 = s->inter + ((size_t)y1 * s->iw + x0) * 3;
    const uint8_t *p11 = s->inter + ((size_t)y1 * s->iw + x1) * 3;
    for (int c = 0; c < 3; c++) {
        const float top = p00[c] + (p01[c] - p00[c]) * ax;
        const float bot = p10[c] + (p11[c] - p10[c]) * ax;
        rgb[c] = (int)lroundf(top + (bot - top) * ay);
    }
}

// Both sink_finish() variants walk the output area in display orientation and call sample()
// per pixel; only the output format differs.
#if BOARD_DISPLAY_LCD
// Resamples and rotates into RGB565 frame rows y0 ... (full colour, no dithering)
static esp_err_t sink_finish(sink_t *s, uint8_t *fb, int y0, char *msg, size_t ml)
{
    (void)msg;
    (void)ml;
    sink_flush(s);
    for (int Y = 0; Y < IMG_AREA_H; Y++) {
        uint16_t *row = (uint16_t *)fb + (size_t)(y0 + Y) * BOARD_DISP_W;
        for (int X = 0; X < IMG_AREA_W; X++) {
            int px[3];
            sample(s, X, Y, px);
            const int r = clamp255(px[0]), g = clamp255(px[1]), b = clamp255(px[2]);
            row[X] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }
    return ESP_OK;
}
#else
// Resamples, rotates, dithers and packs into fb rows y0 ...
// Floyd-Steinberg: two error rows (current and next) with one pixel of padding on each side so
// the 7/16, 3/16, 5/16, 1/16 neighbours need no bounds checks; errors are kept x16 in int16_t
// and divided when applied. IMG_DITHER_NONE maps each pixel to the nearest colour only.
static esp_err_t sink_finish(sink_t *s, uint8_t *fb, int y0, char *msg, size_t ml)
{
    sink_flush(s);
    const int W = IMG_AREA_W;
    int16_t *err = ps_calloc((size_t)2 * (W + 2) * 3, sizeof(int16_t));
    if (err == NULL) {
        return fail(msg, ml, ESP_ERR_NO_MEM, "out of memory for dithering");
    }
    int16_t *cur = err, *nxt = err + (W + 2) * 3;
    const bool fs = s->opts.dither == IMG_DITHER_FS;
    for (int Y = 0; Y < IMG_AREA_H; Y++) {
        for (int X = 0; X < W; X++) {
            int px[3];
            sample(s, X, Y, px);
            int16_t *e = cur + (X + 1) * 3;
            int v[3];
            for (int c = 0; c < 3; c++) {
                v[c] = fs ? clamp255(px[c] + e[c] / 16) : px[c];
            }
            const int idx = nearest(v[0], v[1], v[2]);
            epd_buf_set_pixel(fb, X, y0 + Y, (epd_color_t)idx);
            if (fs) {
                int16_t *n = nxt + (X + 1) * 3;
                for (int c = 0; c < 3; c++) {
                    const int q = v[c] - IMG_PALETTE[idx][c];   // error, distributed in 1/16
                    e[c + 3] += (int16_t)(q * 7);
                    n[c - 3] += (int16_t)(q * 3);
                    n[c] += (int16_t)(q * 5);
                    n[c + 3] += (int16_t)(q * 1);
                }
            }
        }
        int16_t *t = cur;
        cur = nxt;
        nxt = t;
        memset(nxt, 0, (size_t)(W + 2) * 3 * sizeof(int16_t));
    }
    image_codec_free(err);
    return ESP_OK;
}
#endif

// ---- JPEG ----

// esp_new_jpeg allocates its working buffers with jpeg_calloc_inner() and
// jpeg_calloc_align_inner(), which prefer internal RAM (about 10 KB for a small picture, tens of
// KB for a wide one). Internal RAM is the scarce resource here, so the linker redirects them
// (-Wl,--wrap, see CMakeLists.txt) to these PSRAM-first versions.
void *__wrap_jpeg_calloc_inner(size_t size);
void *__wrap_jpeg_calloc_align_inner(size_t size, int aligned);

void *__wrap_jpeg_calloc_inner(size_t size)
{
    return heap_caps_calloc_prefer(1, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

void *__wrap_jpeg_calloc_align_inner(size_t size, int aligned)
{
    void *p = heap_caps_aligned_calloc((size_t)aligned, 1, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_aligned_calloc((size_t)aligned, 1, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

typedef struct {
    int w, h, comps;
    int sof;    // 0xC0.. marker
} jpeg_hdr_t;

// Walks the markers up to the first frame header.
// JPEG marker syntax (ITU-T T.81 B.1): FF xx, optional FF fill bytes; SOI, RSTn and TEM have no
// length, every other marker is followed by a 2-byte big-endian length that includes itself.
// A frame header is SOF0..SOF15 except DHT (C4), JPG (C8) and DAC (CC); its payload is
// precision, height, width, component count. Only SOF0 (baseline) and SOF1 (extended
// sequential, Huffman) are accepted. The scan stops at SOS or EOI.
static esp_err_t jpeg_scan(const uint8_t *d, size_t n, jpeg_hdr_t *h, char *msg, size_t ml)
{
    size_t i = 2;
    while (i + 4 <= n) {
        if (d[i] != 0xFF) {
            return fail(msg, ml, ESP_ERR_INVALID_ARG, "corrupt JPEG (bad marker at byte %u)", (unsigned)i);
        }
        const uint8_t m = d[i + 1];
        if (m == 0xFF) {
            i++;
            continue;
        }
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) {
            i += 2;
            continue;
        }
        const size_t len = ((size_t)d[i + 2] << 8) | d[i + 3];
        if (len < 2 || i + 2 + len > n) {
            break;
        }
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            if (len < 8) {
                break;
            }
            h->sof = m;
            h->h = (d[i + 5] << 8) | d[i + 6];
            h->w = (d[i + 7] << 8) | d[i + 8];
            h->comps = d[i + 9];
            if (m == 0xC2 || m == 0xC6 || m == 0xCA || m == 0xCE) {
                return fail(msg, ml, ESP_ERR_NOT_SUPPORTED,
                            "progressive JPEG not supported; re-encode as baseline");
            }
            if (m != 0xC0 && m != 0xC1) {
                return fail(msg, ml, ESP_ERR_NOT_SUPPORTED,
                            "JPEG variant SOF%d (lossless or arithmetic coding) not supported; re-encode as baseline",
                            m - 0xC0);
            }
            if (h->w == 0 || h->h == 0) {
                return fail(msg, ml, ESP_ERR_NOT_SUPPORTED, "JPEG without a height in its header not supported");
            }
            return ESP_OK;
        }
        if (m == 0xDA || m == 0xD9) {
            break;
        }
        i += 2 + len;
    }
    return fail(msg, ml, ESP_ERR_INVALID_ARG, "corrupt or truncated JPEG (no frame header)");
}

// Whole-file JPEG decode: size checks, header scan, pick the decoder's scaling, decode into one
// PSRAM buffer, then feed its rows to the sink (expanding RGB565 to RGB888 on small boards).
static esp_err_t decode_jpeg(const img_reader_t *in, const img_opts_t *o, sink_t *s, img_info_t *info,
                             char *msg, size_t ml)
{
    if (in->size == 0 || in->size > IMG_MAX_FILE_BYTES) {
        return fail(msg, ml, ESP_ERR_INVALID_SIZE, "JPEG file of %u B too large (max %u KB)",
                    (unsigned)in->size, (unsigned)(IMG_MAX_FILE_BYTES >> 10));
    }
    // The decoder needs the whole file in memory: use the caller's copy when there is one.
    uint8_t *own = NULL;
    const uint8_t *data = in->mem;
    if (data == NULL) {
        own = ps_alloc(in->size);
        if (own == NULL) {
            return fail(msg, ml, ESP_ERR_NO_MEM, "out of memory for a %u B JPEG", (unsigned)in->size);
        }
        data = own;
    }
    esp_err_t err;
    uint8_t *out = NULL;
    jpeg_dec_handle_t dec = NULL;
    if (own && !read_full(in, own, in->size)) {
        err = fail(msg, ml, ESP_ERR_INVALID_ARG, "could not read the JPEG data");
        goto done;
    }
    jpeg_hdr_t h = { 0 };
    err = jpeg_scan(data, in->size, &h, msg, ml);
    if (err != ESP_OK) {
        goto done;
    }
    info->width = h.w;
    info->height = h.h;
    if ((uint64_t)h.w * h.h > IMG_MAX_PIXELS) {
        err = fail(msg, ml, ESP_ERR_INVALID_SIZE, "JPEG %dx%d too large (max %u MP)", h.w, h.h,
                   (unsigned)(IMG_MAX_PIXELS / 1000000));
        goto done;
    }

    // Let the decoder scale by 1/2, 1/4 or 1/8 while the used part stays at least
    // BOARD_IMG_JPEG_MIN_RATIO times the target (e-paper: 2x, room for the box filter; the GEEK
    // with 2 MB of PSRAM: 1x, the smallest decode that still covers the target).
    geom_t g;
    geom_plan(&g, h.w, h.h, o);
    const double ratio = geom_ratio(&g);
    int den = 8;
    while (den > 1 && ratio < (double)den * BOARD_IMG_JPEG_MIN_RATIO) {
        den /= 2;
    }
    int dw = h.w, dh = h.h;
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    // 2 MB PSRAM boards decode to RGB565 (a third less memory for the decoded picture) and
    // expand each row to RGB888 for the sink; the others decode straight to RGB888.
#if BOARD_PSRAM_SMALL
    const int bpp = 2;
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
#else
    const int bpp = 3;
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB888;
#endif
    while (den > 1) {
        // Multiples of 8, rounded up: the decoder refuses ratios below 1/8.
        dw = ((h.w + den - 1) / den + 7) & ~7;
        dh = ((h.h + den - 1) / den + 7) & ~7;
        if (dw <= h.w && dh <= h.h) {
            cfg.scale.width = (uint16_t)dw;
            cfg.scale.height = (uint16_t)dh;
            break;
        }
        den /= 2;
        dw = h.w;
        dh = h.h;
    }
    if ((uint64_t)dw * dh * bpp > IMG_MAX_DECODED) {
        err = fail(msg, ml, ESP_ERR_INVALID_SIZE,
                   "JPEG %dx%d too large to decode for this layout (%dx%d after 1/%d scaling, max %u KB decoded)",
                   h.w, h.h, dw, dh, den, (unsigned)(IMG_MAX_DECODED >> 10));
        goto done;
    }
    info->scale_den = den;
    info->decoded_w = dw;
    info->decoded_h = dh;

    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) {
        err = fail(msg, ml, ESP_ERR_NO_MEM, "JPEG decoder could not start");
        goto done;
    }
    jpeg_dec_io_t io = { .inbuf = (uint8_t *)data, .inbuf_len = (int)in->size };
    jpeg_dec_header_info_t hi;
    jpeg_error_t je = jpeg_dec_parse_header(dec, &io, &hi);
    if (je != JPEG_ERR_OK) {
        err = fail(msg, ml, je == JPEG_ERR_UNSUPPORT_FMT || je == JPEG_ERR_UNSUPPORT_STD ? ESP_ERR_NOT_SUPPORTED
                                                                                        : ESP_ERR_INVALID_ARG,
                   "JPEG header not accepted by the decoder (error %d)", (int)je);
        goto done;
    }
    int outlen = 0;
    if (jpeg_dec_get_outbuf_len(dec, &outlen) != JPEG_ERR_OK || outlen < dw * dh * bpp) {
        err = fail(msg, ml, ESP_ERR_INVALID_ARG, "JPEG decoder output size %d does not match %dx%d", outlen, dw, dh);
        goto done;
    }
    out = heap_caps_aligned_alloc(16, (size_t)outlen, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (out == NULL) {
        err = fail(msg, ml, ESP_ERR_NO_MEM, "out of memory for the decoded JPEG (%d B)", outlen);
        goto done;
    }
    io.outbuf = out;
    je = jpeg_dec_process(dec, &io);
    if (je != JPEG_ERR_OK) {
        err = fail(msg, ml, ESP_ERR_INVALID_ARG, "JPEG decode failed (error %d: %s)", (int)je,
                   je == JPEG_ERR_NO_MORE_DATA ? "truncated" : je == JPEG_ERR_BAD_DATA ? "damaged data" : "decoder");
        goto done;
    }
    err = sink_init(s, o, h.w, h.h, dw, dh, msg, ml);
#if BOARD_PSRAM_SMALL
    uint8_t *rgb = err == ESP_OK ? ps_alloc((size_t)dw * 3) : NULL;
    if (err == ESP_OK && rgb == NULL) {
        err = fail(msg, ml, ESP_ERR_NO_MEM, "out of memory");
    }
    if (err == ESP_OK) {
        for (int y = 0; y < dh; y++) {
            const uint16_t *src = (const uint16_t *)(out + (size_t)y * dw * 2);
            uint8_t *d = rgb;
            for (int x = 0; x < dw; x++, d += 3) {
                const unsigned c = src[x], r = c >> 11, g = (c >> 5) & 0x3F, b = c & 0x1F;
                d[0] = (uint8_t)((r << 3) | (r >> 2));
                d[1] = (uint8_t)((g << 2) | (g >> 4));
                d[2] = (uint8_t)((b << 3) | (b >> 2));
            }
            sink_row(s, y, rgb);
        }
    }
    image_codec_free(rgb);
#else
    if (err == ESP_OK) {
        for (int y = 0; y < dh; y++) {
            sink_row(s, y, out + (size_t)y * dw * 3);
        }
    }
#endif

done:
    if (dec) {
        jpeg_dec_close(dec);
    }
    heap_caps_free(out);
    image_codec_free(own);
    return err;
}

// ---- PNG ----

typedef struct {
    const img_reader_t *in;
    char *msg;
    size_t ml;
    // Buffers, freed after a longjmp too
    uint8_t *row, *rgb, *image;
    png_bytep *rows;
} png_ctx_t;

// libpng error callback: keeps the first message and longjmps back to decode_png()'s setjmp
// (libpng errors must not return).
static void png_err_fn(png_structp png, png_const_charp text)
{
    png_ctx_t *c = png_get_error_ptr(png);
    if (c->msg && c->ml && c->msg[0] == '\0') {
        snprintf(c->msg, c->ml, "PNG decode failed: %s", text);
    }
    png_longjmp(png, 1);
}

static void png_warn_fn(png_structp png, png_const_charp text)
{
    (void)png;
    ESP_LOGD(TAG, "libpng: %s", text);
}

// libpng input callback over the img_reader_t; a short read is a libpng error (longjmp).
static void png_read_fn(png_structp png, png_bytep data, size_t len)
{
    png_ctx_t *c = png_get_io_ptr(png);
    if (!read_full(c->in, data, len)) {
        png_error(png, "truncated file");
    }
}

// RGB, or RGBA composited over white -> RGB888
static void png_to_rgb(const uint8_t *src, uint8_t *dst, int w, int ch)
{
    if (ch == 3) {
        memcpy(dst, src, (size_t)w * 3);
        return;
    }
    for (int x = 0; x < w; x++, src += 4, dst += 3) {
        const unsigned a = src[3];
        for (int c = 0; c < 3; c++) {
            dst[c] = (uint8_t)((src[c] * a + 255u * (255u - a) + 127u) / 255u);
        }
    }
}

// The state that must survive png_longjmp lives in *c (heap) or is volatile.
// libpng transformations normalise every PNG to 8-bit RGB or RGBA: 16-bit scaled down,
// palette and grey expanded, tRNS turned into alpha. Non-interlaced files are read row by row;
// interlaced ones are read whole (png_read_image), hence IMG_MAX_INTERLACED.
static esp_err_t decode_png(const img_reader_t *in, const img_opts_t *o, sink_t *s, img_info_t *info,
                            char *msg, size_t ml)
{
    png_ctx_t *c = ps_calloc(1, sizeof *c);
    if (c == NULL) {
        return fail(msg, ml, ESP_ERR_NO_MEM, "out of memory");
    }
    c->in = in;
    c->msg = msg;
    c->ml = ml;
    volatile esp_err_t err = ESP_ERR_INVALID_ARG;
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, c, png_err_fn, png_warn_fn);
    png_infop pi = png ? png_create_info_struct(png) : NULL;
    if (png == NULL || pi == NULL) {
        png_destroy_read_struct(png ? &png : NULL, NULL, NULL);
        image_codec_free(c);
        return fail(msg, ml, ESP_ERR_NO_MEM, "out of memory for the PNG decoder");
    }
    if (setjmp(png_jmpbuf(png))) {
        goto done;
    }
    png_set_read_fn(png, c, png_read_fn);
    png_read_info(png, pi);
    png_uint_32 w, h;
    int depth, ctype, interlace;
    png_get_IHDR(png, pi, &w, &h, &depth, &ctype, &interlace, NULL, NULL);
    info->width = info->decoded_w = (int)w;
    info->height = info->decoded_h = (int)h;
    if (w > IMG_MAX_DIM || h > IMG_MAX_DIM || (uint64_t)w * h > IMG_MAX_PIXELS_ROWS) {
        err = fail(msg, ml, ESP_ERR_INVALID_SIZE, "PNG %lux%lu too large (max %u MP, %d px per side); scale it down",
                   (unsigned long)w, (unsigned long)h, (unsigned)(IMG_MAX_PIXELS_ROWS / 1000000), IMG_MAX_DIM);
        goto done;
    }
    if (depth == 16) {
        png_set_scale_16(png);
    }
    if (ctype == PNG_COLOR_TYPE_PALETTE) {
        png_set_palette_to_rgb(png);
    }
    if (ctype == PNG_COLOR_TYPE_GRAY && depth < 8) {
        png_set_expand_gray_1_2_4_to_8(png);
    }
    if (png_get_valid(png, pi, PNG_INFO_tRNS)) {
        png_set_tRNS_to_alpha(png);
    }
    if (ctype == PNG_COLOR_TYPE_GRAY || ctype == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }
    const int passes = png_set_interlace_handling(png);
    png_read_update_info(png, pi);
    const int ch = png_get_channels(png, pi);
    const size_t rowbytes = png_get_rowbytes(png, pi);
    if ((ch != 3 && ch != 4) || rowbytes != (size_t)w * ch) {
        err = fail(msg, ml, ESP_ERR_NOT_SUPPORTED, "PNG layout not supported (%d channels)", ch);
        goto done;
    }
    if (passes > 1 && (uint64_t)w * h > IMG_MAX_INTERLACED) {
        err = fail(msg, ml, ESP_ERR_INVALID_SIZE,
                   "interlaced PNG %lux%lu too large (max %u pixels); save it non-interlaced",
                   (unsigned long)w, (unsigned long)h, (unsigned)IMG_MAX_INTERLACED);
        goto done;
    }
    const esp_err_t se = sink_init(s, o, (int)w, (int)h, (int)w, (int)h, msg, ml);
    if (se != ESP_OK) {
        err = se;
        goto done;
    }
    c->rgb = ps_alloc((size_t)w * 3);
    if (c->rgb == NULL) {
        err = fail(msg, ml, ESP_ERR_NO_MEM, "out of memory");
        goto done;
    }
    if (passes > 1) {
        // Interlaced: rows are complete only after the last pass.
        c->image = ps_alloc(rowbytes * h);
        c->rows = ps_alloc(sizeof(png_bytep) * h);
        if (c->image == NULL || c->rows == NULL) {
            err = fail(msg, ml, ESP_ERR_NO_MEM, "out of memory for an interlaced PNG");
            goto done;
        }
        for (png_uint_32 y = 0; y < h; y++) {
            c->rows[y] = c->image + y * rowbytes;
        }
        png_read_image(png, c->rows);
        for (png_uint_32 y = 0; y < h; y++) {
            png_to_rgb(c->rows[y], c->rgb, (int)w, ch);
            sink_row(s, (int)y, c->rgb);
        }
    } else {
        c->row = ps_alloc(rowbytes);
        if (c->row == NULL) {
            err = fail(msg, ml, ESP_ERR_NO_MEM, "out of memory");
            goto done;
        }
        for (png_uint_32 y = 0; y < h; y++) {
            png_read_row(png, c->row, NULL);
            png_to_rgb(c->row, c->rgb, (int)w, ch);
            sink_row(s, (int)y, c->rgb);
        }
    }
    err = ESP_OK;

done:
    png_destroy_read_struct(&png, &pi, NULL);
    image_codec_free(c->row);
    image_codec_free(c->rgb);
    image_codec_free(c->image);
    image_codec_free(c->rows);
    image_codec_free(c);
    if (err == ESP_ERR_INVALID_ARG && msg && ml && msg[0] == '\0') {
        snprintf(msg, ml, "corrupt PNG");
    }
    return err;
}

// ---- BMP ----

// BMP fields are little-endian.
static uint32_t le32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

// BMP: 14-byte file header (pixel data offset at 10), then a DIB header of 40..124 bytes
// (BITMAPINFOHEADER and its V4/V5 extensions): width at 4, height at 8 (negative = top-down),
// bpp at 14, compression at 16, palette size at 32. Rows are padded to 4 bytes and read in
// file order (bottom-up unless the height is negative). 32-bit bit fields are accepted only
// with the standard BGRX masks.
static esp_err_t decode_bmp(const img_reader_t *in, const img_opts_t *o, sink_t *s, img_info_t *info,
                            char *msg, size_t ml)
{
    uint8_t hdr[14 + 124];
    if (!read_full(in, hdr, 18)) {
        return fail(msg, ml, ESP_ERR_INVALID_ARG, "truncated BMP header");
    }
    const uint32_t off = le32(hdr + 10);
    const uint32_t dib = le32(hdr + 14);
    if (dib == 12) {
        return fail(msg, ml, ESP_ERR_NOT_SUPPORTED, "OS/2 BMP (12-byte header) not supported");
    }
    if (dib < 40 || dib > 124 || !read_full(in, hdr + 18, dib - 4)) {
        return fail(msg, ml, ESP_ERR_INVALID_ARG, "corrupt BMP header");
    }
    const uint8_t *d = hdr + 14;
    const int32_t w = (int32_t)le32(d + 4);
    int32_t h = (int32_t)le32(d + 8);
    const uint16_t bpp = le16(d + 14);
    const uint32_t comp = le32(d + 16);
    uint32_t colors = le32(d + 32);
    size_t pos = 14 + dib;
    const bool topdown = h < 0;
    if (h < 0) {
        h = -h;
    }
    info->width = info->decoded_w = w;
    info->height = info->decoded_h = h;
    if (w <= 0 || h <= 0 || w > IMG_MAX_DIM || h > IMG_MAX_DIM || (uint64_t)w * h > IMG_MAX_PIXELS_ROWS) {
        return fail(msg, ml, w <= 0 || h <= 0 ? ESP_ERR_INVALID_ARG : ESP_ERR_INVALID_SIZE,
                    "BMP %ldx%ld: bad or too large size (max %u MP)", (long)w, (long)h,
                    (unsigned)(IMG_MAX_PIXELS_ROWS / 1000000));
    }
    uint32_t masks[3] = { 0x00FF0000, 0x0000FF00, 0x000000FF };
    if (comp == 3 /* BI_BITFIELDS */) {
        if (dib >= 52) {
            masks[0] = le32(d + 40);
            masks[1] = le32(d + 44);
            masks[2] = le32(d + 48);
        } else {
            uint8_t m[12];
            if (!read_full(in, m, 12)) {
                return fail(msg, ml, ESP_ERR_INVALID_ARG, "truncated BMP");
            }
            pos += 12;
            masks[0] = le32(m);
            masks[1] = le32(m + 4);
            masks[2] = le32(m + 8);
        }
        if (bpp != 32 || masks[0] != 0x00FF0000 || masks[1] != 0x0000FF00 || masks[2] != 0x000000FF) {
            return fail(msg, ml, ESP_ERR_NOT_SUPPORTED,
                        "BMP bit fields (%u bpp, %08lx/%08lx/%08lx) not supported; save it as 24-bit",
                        bpp, (unsigned long)masks[0], (unsigned long)masks[1], (unsigned long)masks[2]);
        }
    } else if (comp != 0 /* BI_RGB */) {
        return fail(msg, ml, ESP_ERR_NOT_SUPPORTED,
                    "compressed BMP (type %lu, RLE) not supported; save it uncompressed", (unsigned long)comp);
    }
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 24 && bpp != 32) {
        return fail(msg, ml, ESP_ERR_NOT_SUPPORTED, "%u-bit BMP not supported (1, 4, 8, 24 and 32 are)", bpp);
    }
    uint8_t pal[256][3];
    if (bpp <= 8) {
        if (colors == 0 || colors > (1u << bpp)) {
            colors = 1u << bpp;
        }
        memset(pal, 0, sizeof pal);
        for (uint32_t i = 0; i < colors; i++) {
            uint8_t q[4];
            if (!read_full(in, q, 4)) {
                return fail(msg, ml, ESP_ERR_INVALID_ARG, "truncated BMP palette");
            }
            pal[i][0] = q[2];
            pal[i][1] = q[1];
            pal[i][2] = q[0];
        }
        pos += (size_t)colors * 4;
    }
    if (off < pos || !skip_bytes(in, off - pos)) {
        return fail(msg, ml, ESP_ERR_INVALID_ARG, "corrupt BMP (pixel data offset %lu)", (unsigned long)off);
    }
    esp_err_t err = sink_init(s, o, w, h, w, h, msg, ml);
    if (err != ESP_OK) {
        return err;
    }
    const size_t rowbytes = (((size_t)w * bpp + 31) / 32) * 4;
    uint8_t *row = ps_alloc(rowbytes);
    uint8_t *rgb = ps_alloc((size_t)w * 3);
    if (row == NULL || rgb == NULL) {
        err = fail(msg, ml, ESP_ERR_NO_MEM, "out of memory");
        goto done;
    }
    for (int32_t i = 0; i < h; i++) {
        const int y = topdown ? i : h - 1 - i;
        if (!read_full(in, row, rowbytes)) {
            err = fail(msg, ml, ESP_ERR_INVALID_ARG, "truncated BMP (row %ld of %ld)", (long)i, (long)h);
            goto done;
        }
        uint8_t *q = rgb;
        if (bpp >= 24) {
            const int step = bpp / 8;
            for (int32_t x = 0; x < w; x++, q += 3) {
                const uint8_t *p = row + (size_t)x * step;
                q[0] = p[2];
                q[1] = p[1];
                q[2] = p[0];
            }
        } else {
            const int per = 8 / bpp;
            const uint8_t mask = (uint8_t)((1u << bpp) - 1);
            for (int32_t x = 0; x < w; x++, q += 3) {
                const uint8_t byte = row[x / per];
                const int shift = 8 - bpp * (x % per + 1);
                memcpy(q, pal[(byte >> shift) & mask], 3);
            }
        }
        sink_row(s, y, rgb);
    }
done:
    image_codec_free(row);
    image_codec_free(rgb);
    return err;
}

// ---- render ----

// Reader wrapper that first replays the sniffed header bytes.
typedef struct {
    const img_reader_t *in;
    uint8_t head[16];
    size_t hlen, hpos;
} replay_t;

static int replay_read(void *ctx, uint8_t *buf, size_t n)
{
    replay_t *r = ctx;
    if (r->hpos < r->hlen) {
        size_t k = r->hlen - r->hpos;
        if (k > n) {
            k = n;
        }
        memcpy(buf, r->head + r->hpos, k);
        r->hpos += k;
        return (int)k;
    }
    return r->in->read(r->in->ctx, buf, n);
}

// Reads up to 16 bytes to sniff the format, then decodes through a replay reader so the
// decoder still sees the stream from byte 0. The frame buffer is written only by
// sink_finish(), after a successful decode, so on error fb is untouched.
esp_err_t image_codec_render(const img_reader_t *in, const img_opts_t *opts, uint8_t *fb, int y0,
                             img_info_t *info, char *msg, size_t ml)
{
    img_info_t dummy;
    if (info == NULL) {
        info = &dummy;
    }
    memset(info, 0, sizeof *info);
    info->scale_den = 1;
    if (msg && ml) {
        msg[0] = '\0';
    }
    if (!image_codec_valid_rotate(opts->rotate)) {
        return fail(msg, ml, ESP_ERR_INVALID_ARG, "rotate must be 0, 90, 180 or 270");
    }
    if (y0 < 0 || y0 + IMG_AREA_H > BOARD_DISP_H) {
        return fail(msg, ml, ESP_ERR_INVALID_ARG, "image area row %d out of range (0..%d)", y0,
                    BOARD_DISP_H - IMG_AREA_H);
    }
    const int64_t t0 = esp_timer_get_time();
    replay_t rp = { .in = in };
    while (rp.hlen < sizeof rp.head) {
        const int r = in->read(in->ctx, rp.head + rp.hlen, sizeof rp.head - rp.hlen);
        if (r <= 0) {
            break;
        }
        rp.hlen += (size_t)r;
    }
    const img_reader_t rin = { .read = replay_read, .ctx = &rp, .size = in->size, .mem = in->mem };
    info->format = image_codec_sniff(rp.head, rp.hlen);
    sink_t s = { 0 };
    esp_err_t err;
    switch (info->format) {
    case IMG_FMT_JPEG: err = decode_jpeg(&rin, opts, &s, info, msg, ml); break;
    case IMG_FMT_PNG:  err = decode_png(&rin, opts, &s, info, msg, ml); break;
    case IMG_FMT_BMP:  err = decode_bmp(&rin, opts, &s, info, msg, ml); break;
    default:
        err = fail(msg, ml, ESP_ERR_NOT_SUPPORTED, "%s", rp.hlen == 0 ? "empty file" :
                   "unknown image format (JPEG, PNG and BMP are supported)");
        break;
    }
    info->decode_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    if (err == ESP_OK) {
        err = sink_finish(&s, fb, y0, msg, ml);
    }
    sink_free(&s);
    info->total_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "%s %dx%d (decoded %dx%d, 1/%d) rotate %d %s %s: decode %lu ms, total %lu ms",
                 image_codec_format_name(info->format), info->width, info->height, info->decoded_w,
                 info->decoded_h, info->scale_den, opts->rotate, image_codec_fit_name(opts->fit),
                 image_codec_dither_name(opts->dither), (unsigned long)info->decode_ms,
                 (unsigned long)info->total_ms);
    } else {
        ESP_LOGW(TAG, "%s: %s", image_codec_format_name(info->format), msg ? msg : esp_err_to_name(err));
    }
    return err;
}

// ---- PNG encoder ----

typedef struct {
    uint8_t *buf;
    size_t len, cap;
    bool oom;
    uint8_t *row;       // LCD: one RGB888 row
} membuf_t;

// libpng output callback: appends to a PSRAM buffer that doubles as it grows (8 KB first).
static void png_write_fn(png_structp png, png_bytep data, size_t len)
{
    membuf_t *m = png_get_io_ptr(png);
    if (m->len + len > m->cap) {
        size_t cap = m->cap ? m->cap * 2 : 8192;
        while (cap < m->len + len) {
            cap *= 2;
        }
        uint8_t *nb = heap_caps_realloc(m->buf, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (nb == NULL) {
            m->oom = true;
            png_error(png, "out of memory");
        }
        m->buf = nb;
        m->cap = cap;
    }
    memcpy(m->buf + m->len, data, len);
    m->len += len;
}

static void png_flush_fn(png_structp png)
{
    (void)png;
}

// libpng error callback for the encoder: longjmp back to image_codec_encode_png().
static void png_enc_err_fn(png_structp png, png_const_charp text)
{
    ESP_LOGW(TAG, "PNG encode: %s", text);
    png_longjmp(png, 1);
}

esp_err_t image_codec_encode_png(const uint8_t *fb, int y0, int h, uint8_t **out, size_t *len)
{
    *out = NULL;
    *len = 0;
    if (y0 < 0 || h <= 0 || y0 + h > BOARD_DISP_H) {
        return ESP_ERR_INVALID_ARG;
    }
    membuf_t *m = ps_calloc(1, sizeof *m);
    if (m == NULL) {
        return ESP_ERR_NO_MEM;
    }
    volatile esp_err_t err = ESP_FAIL;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, png_enc_err_fn, png_warn_fn);
    png_infop pi = png ? png_create_info_struct(png) : NULL;
    if (png == NULL || pi == NULL) {
        png_destroy_write_struct(png ? &png : NULL, NULL);
        image_codec_free(m);
        return ESP_ERR_NO_MEM;
    }
    if (setjmp(png_jmpbuf(png))) {
        err = m->oom ? ESP_ERR_NO_MEM : ESP_FAIL;
        goto done;
    }
    png_set_write_fn(png, m, png_write_fn, png_flush_fn);
    // Small image: a small deflate window keeps zlib's state small.
    png_set_compression_window_bits(png, 13);
    png_set_compression_mem_level(png, 6);
#if BOARD_DISPLAY_LCD
    // RGB565 rows -> 8-bit RGB rows (each channel's top bits replicated into the low bits).
    m->row = ps_alloc((size_t)BOARD_DISP_W * 3);
    if (m->row == NULL) {
        m->oom = true;
        png_error(png, "out of memory");
    }
    png_set_IHDR(png, pi, BOARD_DISP_W, (png_uint_32)h, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, pi);
    for (int y = 0; y < h; y++) {
        const uint16_t *src = (const uint16_t *)fb + (size_t)(y0 + y) * BOARD_DISP_W;
        uint8_t *d = m->row;
        for (int x = 0; x < BOARD_DISP_W; x++, d += 3) {
            const unsigned c = src[x], r = c >> 11, g = (c >> 5) & 0x3F, b = c & 0x1F;
            d[0] = (uint8_t)((r << 3) | (r >> 2));
            d[1] = (uint8_t)((g << 2) | (g >> 4));
            d[2] = (uint8_t)((b << 3) | (b >> 2));
        }
        png_write_row(png, m->row);
    }
#else
    png_set_IHDR(png, pi, EPD_WIDTH, (png_uint_32)h, 2, PNG_COLOR_TYPE_PALETTE, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_color pal[4];
    for (int i = 0; i < 4; i++) {
        pal[i] = (png_color){ IMG_PALETTE[i][0], IMG_PALETTE[i][1], IMG_PALETTE[i][2] };
    }
    png_set_PLTE(png, pi, pal, 4);
    png_write_info(png, pi);
    // The frame's 2bpp rows (leftmost pixel in the high bits, value = palette index) are
    // exactly PNG's 2-bit palette rows.
    for (int y = 0; y < h; y++) {
        png_write_row(png, fb + (size_t)(y0 + y) * EPD_ROW_LEN);
    }
#endif
    png_write_end(png, NULL);
    err = ESP_OK;
done:
    png_destroy_write_struct(&png, &pi);
    if (err == ESP_OK) {
        *out = m->buf;
        *len = m->len;
    } else {
        image_codec_free(m->buf);
    }
    image_codec_free(m->row);
    image_codec_free(m);
    return err;
}

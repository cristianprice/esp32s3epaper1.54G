// Drawing primitives, bitmap text and colour names for the board's frame buffer (format: see
// gfx.h). The pixel layer below depends on the display type: on the e-paper board it forwards
// to the epd_1in54g 2-bit buffer helpers, on the GEEK (BOARD_DISPLAY_LCD) it writes RGB565
// words. The colour names also differ (GFX_COLOR_FULL: extra names and #rrggbb on RGB565).
// The drawing and text code is built on gfx_pixel() / gfx_fill_rect(), so it is shared.
// Pure functions on a caller-owned buffer: no locking, no allocation.
#include "gfx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// ---- pixel layer: the only code that knows the frame buffer format ----

#if BOARD_DISPLAY_EPD

void gfx_pixel(uint8_t *fb, int x, int y, gfx_color_t c)
{
    epd_buf_set_pixel(fb, x, y, (epd_color_t)(c & 3));
}

gfx_color_t gfx_get_pixel(const uint8_t *fb, int x, int y)
{
    return (gfx_color_t)epd_buf_get_pixel(fb, x, y);
}

void gfx_fill(uint8_t *fb, gfx_color_t c)
{
    epd_buf_fill(fb, (epd_color_t)(c & 3));
}

void gfx_fill_rect(uint8_t *fb, int x, int y, int w, int h, gfx_color_t c)
{
    epd_buf_fill_rect(fb, x, y, w, h, (epd_color_t)(c & 3));
}

#else  // RGB565

void gfx_pixel(uint8_t *fb, int x, int y, gfx_color_t c)
{
    if ((unsigned)x < GFX_W && (unsigned)y < GFX_H) {
        ((uint16_t *)fb)[y * GFX_W + x] = c;
    }
}

gfx_color_t gfx_get_pixel(const uint8_t *fb, int x, int y)
{
    if ((unsigned)x < GFX_W && (unsigned)y < GFX_H) {
        return ((const uint16_t *)fb)[y * GFX_W + x];
    }
    return 0;
}

// Clips the rectangle to the frame once, then fills row by row (faster than gfx_pixel()).
void gfx_fill_rect(uint8_t *fb, int x, int y, int w, int h, gfx_color_t c)
{
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > GFX_W) {
        w = GFX_W - x;
    }
    if (y + h > GFX_H) {
        h = GFX_H - y;
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    uint16_t *row = (uint16_t *)fb + y * GFX_W + x;
    for (int r = 0; r < h; r++, row += GFX_W) {
        for (int i = 0; i < w; i++) {
            row[i] = c;
        }
    }
}

void gfx_fill(uint8_t *fb, gfx_color_t c)
{
    gfx_fill_rect(fb, 0, 0, GFX_W, GFX_H, c);
}

#endif

// ---- colour names ----

// Name table used both ways (parse and name). On the e-paper board only the four panel colours
// exist; the extra names are compiled in on RGB565 boards only.
static const struct {
    const char *name;
    gfx_color_t c;
} COLORS[] = {
    { "black", GFX_BLACK }, { "white", GFX_WHITE }, { "yellow", GFX_YELLOW }, { "red", GFX_RED },
#if GFX_COLOR_FULL
    { "green", GFX_GREEN }, { "blue", GFX_BLUE }, { "cyan", GFX_CYAN }, { "orange", GFX_ORANGE },
    { "grey", GFX_GREY }, { "gray", GFX_GREY },
#endif
};

bool gfx_parse_color(const char *s, gfx_color_t *out)
{
    if (s == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof COLORS / sizeof COLORS[0]; i++) {
        if (strcasecmp(s, COLORS[i].name) == 0) {
            *out = COLORS[i].c;
            return true;
        }
    }
#if GFX_COLOR_FULL
    if (s[0] == '#' && strlen(s) == 7) {
        char *end;
        const unsigned long v = strtoul(s + 1, &end, 16);
        if (*end == '\0') {
            *out = GFX_RGB565((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
            return true;
        }
    }
#endif
    return false;
}

// Unnamed RGB565 values are expanded back to 8 bits per channel by bit replication (the top
// bits repeated into the low bits), so 0x1F / 0x3F map to 0xFF.
const char *gfx_color_name(gfx_color_t c, char *buf, size_t len)
{
    for (size_t i = 0; i < sizeof COLORS / sizeof COLORS[0]; i++) {
        if (COLORS[i].c == c) {
            return COLORS[i].name;
        }
    }
#if GFX_COLOR_FULL
    const unsigned r = (c >> 11) & 0x1F, g = (c >> 5) & 0x3F, b = c & 0x1F;
    snprintf(buf, len, "#%02x%02x%02x", (r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2));
    return buf;
#else
    (void)buf;
    (void)len;
    return "white";
#endif
}

// ---- drawing ----

void gfx_hline(uint8_t *fb, int x, int y, int w, gfx_color_t c)
{
    for (int i = 0; i < w; i++) {
        gfx_pixel(fb, x + i, y, c);
    }
}

void gfx_vline(uint8_t *fb, int x, int y, int h, gfx_color_t c)
{
    for (int i = 0; i < h; i++) {
        gfx_pixel(fb, x, y + i, c);
    }
}

// Bresenham line (integer error term, all octants), both end points included.
void gfx_line(uint8_t *fb, int x0, int y0, int x1, int y1, gfx_color_t c)
{
    const int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    const int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        gfx_pixel(fb, x0, y0, c);
        if (x0 == x1 && y0 == y1) {
            break;
        }
        const int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

void gfx_rect(uint8_t *fb, int x, int y, int w, int h, gfx_color_t c)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    gfx_hline(fb, x, y, w, c);
    gfx_hline(fb, x, y + h - 1, w, c);
    gfx_vline(fb, x, y, h, c);
    gfx_vline(fb, x + w - 1, y, h, c);
}


// Glyph bitmap: Height rows of (Width + 7) / 8 bytes, MSB = leftmost pixel; glyph 0 is ' '.
// Characters outside printable ASCII are drawn as '?'.
int gfx_char(uint8_t *fb, int x, int y, char ch, const sFONT *font, gfx_color_t fg, int bg)
{
    if (ch < ' ' || ch > '~') {
        ch = '?';
    }
    const int bytes_per_row = (font->Width + 7) / 8;
    const uint8_t *p = &font->table[(ch - ' ') * font->Height * bytes_per_row];
    for (int row = 0; row < font->Height; row++, p += bytes_per_row) {
        for (int col = 0; col < font->Width; col++) {
            if (p[col / 8] & (0x80 >> (col % 8))) {
                gfx_pixel(fb, x + col, y + row, fg);
            } else if (bg != GFX_TRANSPARENT) {
                gfx_pixel(fb, x + col, y + row, (gfx_color_t)bg);
            }
        }
    }
    return x + font->Width;
}

int gfx_text(uint8_t *fb, int x, int y, const char *s, const sFONT *font, gfx_color_t fg, int bg)
{
    for (; *s; s++) {
        x = gfx_char(fb, x, y, *s, font, fg, bg);
    }
    return x;
}

int gfx_text_width(const char *s, const sFONT *font)
{
    return (int)strlen(s) * font->Width;
}

// 7 rows, bit 6 = leftmost column.
static const uint8_t GLYPH_WIFI[7] = {
    0x3E, // .#####.
    0x41, // #.....#
    0x1C, // ..###..
    0x22, // .#...#.
    0x00, // .......
    0x1C, // ..###..
    0x08, // ...#...
};
static const uint8_t GLYPH_PLUG[7] = {
    0x14, // ..#.#..
    0x14, // ..#.#..
    0x3E, // .#####.
    0x3E, // .#####.
    0x1C, // ..###..
    0x08, // ...#...
    0x08, // ...#...
};

// Draws a 7x7 bitmap, each set dot as a k x k block.
static void blit7(uint8_t *fb, int x, int y, const uint8_t rows[7], int k, gfx_color_t c)
{
    for (int r = 0; r < 7; r++) {
        for (int col = 0; col < 7; col++) {
            if (rows[r] & (0x40 >> col)) {
                if (k == 1) {
                    gfx_pixel(fb, x + col, y + r, c);
                } else {
                    gfx_fill_rect(fb, x + col * k, y + r * k, k, k, c);
                }
            }
        }
    }
}

// WIFI_OFF is the Wi-Fi glyph with a k-pixel-thick diagonal stroke from bottom-left to
// top-right.
void gfx_glyph_scaled(uint8_t *fb, int x, int y, gfx_glyph_t g, int k, gfx_color_t c)
{
    if (k < 1) {
        k = 1;
    }
    switch (g) {
    case GFX_GLYPH_WIFI_ON:
        blit7(fb, x, y, GLYPH_WIFI, k, c);
        break;
    case GFX_GLYPH_WIFI_OFF:
        blit7(fb, x, y, GLYPH_WIFI, k, c);
        for (int i = 0; i < k; i++) {
            gfx_line(fb, x + i, y + 7 * k - 1, x + 7 * k - 1, y + i, c);
        }
        break;
    case GFX_GLYPH_PLUG:
        blit7(fb, x, y, GLYPH_PLUG, k, c);
        break;
    }
}

void gfx_glyph(uint8_t *fb, int x, int y, gfx_glyph_t g, gfx_color_t c)
{
    gfx_glyph_scaled(fb, x, y, g, 1, c);
}

void gfx_glyph_battery(uint8_t *fb, int x, int y, int level, gfx_color_t c)
{
    // Body 6x5 at rows 1..5, nub at column 6 rows 2..4, fill columns 1..4 rows 2..4.
    gfx_rect(fb, x, y + 1, 6, 5, c);
    gfx_vline(fb, x + 6, y + 2, 3, c);
    if (level > 4) {
        level = 4;
    }
    for (int i = 0; i < level; i++) {
        gfx_vline(fb, x + 1 + i, y + 2, 3, c);
    }
}

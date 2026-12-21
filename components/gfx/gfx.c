#include "gfx.h"

#include <stdlib.h>
#include <string.h>

void gfx_pixel(uint8_t *fb, int x, int y, epd_color_t c)
{
    epd_buf_set_pixel(fb, x, y, c);
}

void gfx_hline(uint8_t *fb, int x, int y, int w, epd_color_t c)
{
    for (int i = 0; i < w; i++) {
        epd_buf_set_pixel(fb, x + i, y, c);
    }
}

void gfx_vline(uint8_t *fb, int x, int y, int h, epd_color_t c)
{
    for (int i = 0; i < h; i++) {
        epd_buf_set_pixel(fb, x, y + i, c);
    }
}

void gfx_line(uint8_t *fb, int x0, int y0, int x1, int y1, epd_color_t c)
{
    const int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    const int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        epd_buf_set_pixel(fb, x0, y0, c);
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

void gfx_rect(uint8_t *fb, int x, int y, int w, int h, epd_color_t c)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    gfx_hline(fb, x, y, w, c);
    gfx_hline(fb, x, y + h - 1, w, c);
    gfx_vline(fb, x, y, h, c);
    gfx_vline(fb, x + w - 1, y, h, c);
}

void gfx_fill_rect(uint8_t *fb, int x, int y, int w, int h, epd_color_t c)
{
    epd_buf_fill_rect(fb, x, y, w, h, c);
}

int gfx_char(uint8_t *fb, int x, int y, char ch, const sFONT *font, epd_color_t fg, int bg)
{
    if (ch < ' ' || ch > '~') {
        ch = '?';
    }
    const int bytes_per_row = (font->Width + 7) / 8;
    const uint8_t *p = &font->table[(ch - ' ') * font->Height * bytes_per_row];
    for (int row = 0; row < font->Height; row++, p += bytes_per_row) {
        for (int col = 0; col < font->Width; col++) {
            if (p[col / 8] & (0x80 >> (col % 8))) {
                epd_buf_set_pixel(fb, x + col, y + row, fg);
            } else if (bg != GFX_TRANSPARENT) {
                epd_buf_set_pixel(fb, x + col, y + row, (epd_color_t)bg);
            }
        }
    }
    return x + font->Width;
}

int gfx_text(uint8_t *fb, int x, int y, const char *s, const sFONT *font, epd_color_t fg, int bg)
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

static void blit7(uint8_t *fb, int x, int y, const uint8_t rows[7], epd_color_t c)
{
    for (int r = 0; r < 7; r++) {
        for (int col = 0; col < 7; col++) {
            if (rows[r] & (0x40 >> col)) {
                epd_buf_set_pixel(fb, x + col, y + r, c);
            }
        }
    }
}

void gfx_glyph(uint8_t *fb, int x, int y, gfx_glyph_t g, epd_color_t c)
{
    switch (g) {
    case GFX_GLYPH_WIFI_ON:
        blit7(fb, x, y, GLYPH_WIFI, c);
        break;
    case GFX_GLYPH_WIFI_OFF:
        blit7(fb, x, y, GLYPH_WIFI, c);
        gfx_line(fb, x, y + 6, x + 6, y, c);
        break;
    case GFX_GLYPH_PLUG:
        blit7(fb, x, y, GLYPH_PLUG, c);
        break;
    }
}

void gfx_glyph_battery(uint8_t *fb, int x, int y, int level, epd_color_t c)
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

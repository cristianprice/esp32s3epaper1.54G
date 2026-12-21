// Drawing on the 200x200 2bpp e-paper frame buffer (epd_1in54g layout).
// Text uses Waveshare's bitmap fonts (ST BSD licence, see fonts/fonts.h): Font8 (5x8),
// Font12 (7x12), Font16 (11x16), Font20 (14x20), Font24 (17x24), printable ASCII only.
#pragma once

#include <stdint.h>
#include "epd_1in54g.h"
#include "fonts.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GFX_TRANSPARENT (-1)   // as a text background: leave unset pixels untouched

typedef enum {
    GFX_GLYPH_WIFI_ON,     // 7x7 Wi-Fi arcs
    GFX_GLYPH_WIFI_OFF,    // arcs crossed out
    GFX_GLYPH_PLUG,        // 7x7 mains plug
} gfx_glyph_t;

#define GFX_GLYPH_SIZE 7

void gfx_pixel(uint8_t *fb, int x, int y, epd_color_t c);
void gfx_hline(uint8_t *fb, int x, int y, int w, epd_color_t c);
void gfx_vline(uint8_t *fb, int x, int y, int h, epd_color_t c);
void gfx_line(uint8_t *fb, int x0, int y0, int x1, int y1, epd_color_t c);
void gfx_rect(uint8_t *fb, int x, int y, int w, int h, epd_color_t c);
void gfx_fill_rect(uint8_t *fb, int x, int y, int w, int h, epd_color_t c);

// Draws one character / a string with its top-left corner at (x, y). bg is an epd_color_t
// or GFX_TRANSPARENT. Returns the x just after the last character. No wrapping.
int gfx_char(uint8_t *fb, int x, int y, char ch, const sFONT *font, epd_color_t fg, int bg);
int gfx_text(uint8_t *fb, int x, int y, const char *s, const sFONT *font, epd_color_t fg, int bg);
int gfx_text_width(const char *s, const sFONT *font);

// 7x7 glyphs, top-left at (x, y).
void gfx_glyph(uint8_t *fb, int x, int y, gfx_glyph_t g, epd_color_t c);
// 7x7 battery outline with a 4-level fill (level 0..4).
void gfx_glyph_battery(uint8_t *fb, int x, int y, int level, epd_color_t c);

#ifdef __cplusplus
}
#endif

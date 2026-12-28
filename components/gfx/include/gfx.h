// Drawing on the board's frame buffer. The format follows the board profile:
//   e-paper (BOARD_DISPLAY_EPD): 200x200, 2 bits per pixel (epd_1in54g layout); a colour is a
//                                panel colour index 0..3 (black, white, yellow, red);
//   LCD     (BOARD_DISPLAY_LCD): BOARD_DISP_W x BOARD_DISP_H RGB565, one uint16_t per pixel in
//                                CPU byte order, rows top to bottom; a colour is an RGB565 value.
// Text uses Waveshare's bitmap fonts (ST BSD licence, see fonts/fonts.h): Font8 (5x8),
// Font12 (7x12), Font16 (11x16), Font20 (14x20), Font24 (17x24), printable ASCII only.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "board.h"
#include "fonts.h"
#if BOARD_DISPLAY_EPD
#include "epd_1in54g.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define GFX_W BOARD_DISP_W
#define GFX_H BOARD_DISP_H

typedef uint16_t gfx_color_t;

#if BOARD_DISPLAY_EPD
#define GFX_ROW_BYTES   EPD_ROW_LEN
#define GFX_FB_BYTES    EPD_BUF_LEN
#define GFX_BLACK       ((gfx_color_t)EPD_BLACK)
#define GFX_WHITE       ((gfx_color_t)EPD_WHITE)
#define GFX_YELLOW      ((gfx_color_t)EPD_YELLOW)
#define GFX_RED         ((gfx_color_t)EPD_RED)
#define GFX_COLOR_FULL  0       // only the four panel colours
#else
#define GFX_ROW_BYTES   (GFX_W * 2)
#define GFX_FB_BYTES    (GFX_ROW_BYTES * GFX_H)
#define GFX_RGB565(r, g, b) ((gfx_color_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define GFX_BLACK       GFX_RGB565(0, 0, 0)
#define GFX_WHITE       GFX_RGB565(255, 255, 255)
#define GFX_YELLOW      GFX_RGB565(255, 210, 0)
#define GFX_RED         GFX_RGB565(220, 30, 30)
#define GFX_GREEN       GFX_RGB565(0, 180, 60)
#define GFX_BLUE        GFX_RGB565(30, 90, 230)
#define GFX_CYAN        GFX_RGB565(0, 200, 220)
#define GFX_ORANGE      GFX_RGB565(255, 140, 0)
#define GFX_GREY        GFX_RGB565(128, 128, 128)
#define GFX_DARK        GFX_RGB565(16, 24, 48)     // toolbar / title background
#define GFX_COLOR_FULL  1       // any RGB565 colour
#endif

#define GFX_TRANSPARENT (-1)   // as a text background: leave unset pixels untouched

typedef enum {
    GFX_GLYPH_WIFI_ON,     // 7x7 Wi-Fi arcs
    GFX_GLYPH_WIFI_OFF,    // arcs crossed out
    GFX_GLYPH_PLUG,        // 7x7 mains plug
} gfx_glyph_t;

#define GFX_GLYPH_SIZE 7

// None of these lock or allocate: the caller owns the frame buffer and serialises access to
// it. fb must be GFX_FB_BYTES long.
// Frame buffer helpers (clipped to GFX_W x GFX_H).
void gfx_pixel(uint8_t *fb, int x, int y, gfx_color_t c);
gfx_color_t gfx_get_pixel(const uint8_t *fb, int x, int y);  // 0 outside the frame on RGB565
void gfx_fill(uint8_t *fb, gfx_color_t c);
void gfx_hline(uint8_t *fb, int x, int y, int w, gfx_color_t c);
void gfx_vline(uint8_t *fb, int x, int y, int h, gfx_color_t c);
void gfx_line(uint8_t *fb, int x0, int y0, int x1, int y1, gfx_color_t c);
void gfx_rect(uint8_t *fb, int x, int y, int w, int h, gfx_color_t c);
void gfx_fill_rect(uint8_t *fb, int x, int y, int w, int h, gfx_color_t c);

// Draws one character / a string with its top-left corner at (x, y). bg is a gfx_color_t
// or GFX_TRANSPARENT. Returns the x just after the last character. No wrapping.
int gfx_char(uint8_t *fb, int x, int y, char ch, const sFONT *font, gfx_color_t fg, int bg);
int gfx_text(uint8_t *fb, int x, int y, const char *s, const sFONT *font, gfx_color_t fg, int bg);
int gfx_text_width(const char *s, const sFONT *font);  // fixed-width fonts: strlen x Width

// 7x7 glyphs, top-left at (x, y), each dot drawn as a scale x scale block (scale >= 1).
void gfx_glyph(uint8_t *fb, int x, int y, gfx_glyph_t g, gfx_color_t c);
void gfx_glyph_scaled(uint8_t *fb, int x, int y, gfx_glyph_t g, int scale, gfx_color_t c);
// 7x7 battery outline with a 4-level fill (level 0..4).
void gfx_glyph_battery(uint8_t *fb, int x, int y, int level, gfx_color_t c);

// Colour names for the APIs. Parse: "black", "white", "yellow", "red" on every board; on an
// RGB565 board also "green", "blue", "cyan", "orange", "grey"/"gray" and "#rrggbb".
bool gfx_parse_color(const char *s, gfx_color_t *out);
// "black", ... for named colours, otherwise "#rrggbb" (buf: at least 8 bytes).
const char *gfx_color_name(gfx_color_t c, char *buf, size_t len);
#if BOARD_DISPLAY_EPD
#define GFX_COLORS_HELP "black, white, yellow or red"
#else
#define GFX_COLORS_HELP "black, white, yellow, red, green, blue, cyan, orange, grey or #rrggbb"
#endif

#ifdef __cplusplus
}
#endif

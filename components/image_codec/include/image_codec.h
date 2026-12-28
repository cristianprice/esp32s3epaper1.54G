// Image pipeline: decode JPEG / PNG / BMP, rotate, scale, and write the image area of the
// board's frame buffer; and PNG encoding of frame buffer rows (previews, generated images).
//   e-paper board: dithered (Floyd-Steinberg or nearest) to black/white/yellow/red, packed 2bpp;
//   LCD board:     full colour, RGB565, no dithering (the dither option is accepted and ignored).
//
// Decoders:
//   JPEG  espressif/esp_new_jpeg, baseline only (progressive gets ESP_ERR_NOT_SUPPORTED with a
//         "re-encode as baseline" message). Decoded with the decoder's own 1/2, 1/4 or 1/8
//         scaling when the picture is much bigger than the screen, so a 12 MP photo is decoded
//         at about 500x375 and never needs full-size RGB in memory (GEEK: input capped at
//         BOARD_IMG_MAX_PIXELS = 8 MP and 256 KB, decoded to RGB565).
//   PNG   espressif/libpng (PSRAM allocations), row by row; palette, grey, 16-bit and alpha
//         (composited over white). Interlaced PNGs need the whole picture in memory
//         (<= IMG_MAX_INTERLACED pixels: 1 MP on the e-paper board, 100 K on the GEEK).
//   BMP   own code: 24/32-bit and 8-bit (or less) palette, uncompressed, bottom-up or top-down.
//
// Pipeline (all buffers in PSRAM): source rows -> crop to the used rectangle -> integer box
// filter (leaves 1..2x the target size; at most 1x on BOARD_PSRAM_SMALL) -> bilinear to the
// target size -> rotation -> letterbox -> Floyd-Steinberg (or nearest colour) to the palette
// -> 2bpp (e-paper) or RGB565 (LCD).
//
// Per-call state is local (no globals besides IMG_PALETTE), but the work needs a lot of PSRAM
// (a few MB on the e-paper board; up to BOARD_IMG_JOB_PSRAM, about 680 KB, on the GEEK):
// callers run one image job at a time (display_svc does, in its image task).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "board.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Image area of the board (e-paper 200x190, GEEK LCD 240x119): the screen below the toolbar.
#define IMG_AREA_W BOARD_DISP_W
#define IMG_AREA_H (BOARD_DISP_H - BOARD_TOOLBAR_H)

// Limits (inputs beyond them get ESP_ERR_INVALID_SIZE with a message). The memory-bound ones
// come from the board profile (boards/<profile>/board.h).
#define IMG_MAX_FILE_BYTES   BOARD_IMG_MAX_FILE_BYTES   // JPEG input is decoded from PSRAM whole
#define IMG_MAX_PIXELS       BOARD_IMG_MAX_PIXELS       // width x height of a JPEG (decoded scaled down)
#define IMG_MAX_PIXELS_ROWS  (16u * 1000 * 1000)   // PNG and BMP: every pixel is processed, about
                                                   // 0.85 us each (8 MP PNG: 6.9 s), so 16 MP is ~14 s
#define IMG_MAX_DIM          20000
#define IMG_MAX_DECODED      BOARD_IMG_MAX_DECODED      // bytes of a decoded JPEG after its scaling
                                                        // (RGB888, or RGB565 on BOARD_PSRAM_SMALL)
#define IMG_MAX_INTERLACED   BOARD_IMG_MAX_INTERLACED   // pixels of an interlaced PNG

// Palette of the panel as RGB, in epd_color_t order (black, white, yellow, red). Tunable:
// these are the colours the dither aims at and the colours of the PNG previews.
#define IMG_PAL_BLACK   0, 0, 0
#define IMG_PAL_WHITE   255, 255, 255
#define IMG_PAL_YELLOW  230, 200, 0
#define IMG_PAL_RED     190, 30, 30
extern const uint8_t IMG_PALETTE[4][3];

typedef enum { IMG_FIT_FIT, IMG_FIT_FILL, IMG_FIT_STRETCH } img_fit_t;   // letterbox, crop, distort
typedef enum { IMG_DITHER_FS, IMG_DITHER_NONE } img_dither_t;             // Floyd-Steinberg, nearest
typedef enum { IMG_FMT_UNKNOWN, IMG_FMT_JPEG, IMG_FMT_PNG, IMG_FMT_BMP } img_format_t;

typedef struct {
    uint16_t rotate;        // 0, 90, 180, 270 (clockwise)
    img_fit_t fit;
    img_dither_t dither;
} img_opts_t;

#define IMG_OPTS_DEFAULT { .rotate = 0, .fit = IMG_FIT_FIT, .dither = IMG_DITHER_FS }

// Input stream: read() returns bytes read (0 at the end, < 0 on error).
typedef struct {
    int (*read)(void *ctx, uint8_t *buf, size_t n);
    void *ctx;
    size_t size;            // total bytes if known (0 = unknown)
    const uint8_t *mem;     // the whole input when it is in memory (no copy for JPEG), else NULL
} img_reader_t;

typedef struct {
    img_format_t format;
    int width, height;      // as stored
    int decoded_w, decoded_h;  // after the JPEG decoder's scaling (= width/height otherwise)
    int scale_den;          // JPEG decoder scaling 1, 2, 4, 8
    uint32_t decode_ms;     // decode + crop/box filter
    uint32_t total_ms;      // whole render incl. dither and packing
} img_info_t;

// Reader over a memory buffer (ctx must stay valid while it is used).
typedef struct {
    const uint8_t *data;
    size_t len, pos;
} img_mem_ctx_t;
void image_codec_mem_reader(img_reader_t *r, img_mem_ctx_t *ctx, const uint8_t *data, size_t len);

img_format_t image_codec_sniff(const uint8_t *head, size_t n);
const char *image_codec_format_name(img_format_t f);    // "jpeg", "png", "bmp", "unknown"
const char *image_codec_fit_name(img_fit_t f);          // "fit", "fill", "stretch"
const char *image_codec_dither_name(img_dither_t d);    // "floyd-steinberg", "none"
// Parse option names (NULL or "" keeps *out). false if the name is unknown.
bool image_codec_parse_fit(const char *s, img_fit_t *out);
bool image_codec_parse_dither(const char *s, img_dither_t *out);   // "floyd-steinberg"/"fs", "none"/"nearest"
bool image_codec_valid_rotate(int deg);

// Decodes `in` and renders it into rows y0 .. y0+IMG_AREA_H-1 of the board's frame buffer `fb`
// (e-paper: 2bpp epd_1in54g layout; LCD: RGB565). On error fb is untouched and msg says why:
//   ESP_ERR_NOT_SUPPORTED  format or variant not supported (progressive JPEG, RLE BMP, ...)
//   ESP_ERR_INVALID_SIZE   too large (see the limits above)
//   ESP_ERR_INVALID_ARG    corrupt or truncated data, bad options
//   ESP_ERR_NO_MEM         out of PSRAM
esp_err_t image_codec_render(const img_reader_t *in, const img_opts_t *opts, uint8_t *fb, int y0,
                             img_info_t *info, char *msg, size_t msglen);

// Encodes rows y0 .. y0+h-1 of the frame buffer as a PNG: e-paper 2-bit palette (IMG_PALETTE),
// LCD 8-bit RGB.
// *out is PSRAM; free it with image_codec_free().
esp_err_t image_codec_encode_png(const uint8_t *fb, int y0, int h, uint8_t **out, size_t *len);
void image_codec_free(void *p);

#ifdef __cplusplus
}
#endif

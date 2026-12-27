#pragma once
#include "esp_err.h"
#include <stdint.h>
#include <stdbool.h>

/*
 * WF0213T1PCZ04 / IL0376F, monochrome 104x212 e-paper, ESP-IDF port.
 *
 * Pin mapping follows the project's hardware table (docs/pin.toml, [EInkDriverBoard]),
 * which is authoritative and must not be modified:
 *   SCK = GPIO14, SDA (SPI MOSI, not I2C) = GPIO13, RST = GPIO26,
 *   DC = GPIO25, CS1 = GPIO33, BUSY = GPIO32, CS2 not connected.
 *
 * Note: GPIO13 was previously shared with the passive buzzer; the buzzer has been
 * removed, so the GPIO13 SDA line is free for the panel.
 */
#ifndef EPD_PIN_SCK
#define EPD_PIN_SCK   14
#endif
#ifndef EPD_PIN_SDA
#define EPD_PIN_SDA   13
#endif
#ifndef EPD_PIN_RST
#define EPD_PIN_RST   26
#endif
#ifndef EPD_PIN_DC
#define EPD_PIN_DC    25
#endif
#ifndef EPD_PIN_CS1
#define EPD_PIN_CS1   33
#endif
#ifndef EPD_PIN_BUSY
#define EPD_PIN_BUSY  32
#endif

#define EPD_WIDTH      104
#define EPD_HEIGHT     212
/* 1 bit per pixel, packed MSB-first: 104*212/8 = 2756 bytes. */
#define EPD_BITMAP_LEN (EPD_WIDTH * EPD_HEIGHT / 8)

/*
 * Logical drawing canvas used by the epd_canvas_* / epd_draw_pattern() API.
 *
 * It is landscape 212 x 104, origin at the top-left corner, x to the right and
 * y downwards, which matches how the panel is read when turned sideways.
 * The controller RAM stays portrait 104 x 212, so a logical pixel (x, y) is
 * stored at portrait position (xP, yP) = (y, EPD_HEIGHT - 1 - x); xP is used as
 * the bit index inside a line, so logical y must stay within EPD_WIDTH.
 */
#define EPD_CANVAS_WIDTH   212
#define EPD_CANVAS_HEIGHT  104
/* Bytes per portrait line inside the 1bpp canvas (104 / 8 = 13). */
#define EPD_CANVAS_STRIDE  (EPD_WIDTH / 8)

/*
 * ASCII text drawn from the bundled glyph table (main/font.h):
 * 8 x 17 pixels per glyph, codes 0x20 (space) .. 0x7E ('~').
 * font.h keeps the table "static const", so only epd_il0376f.c includes it and
 * other translation units do not get a private copy of the 12 KB font.
 */
#define EPD_TEXT_CHAR_WIDTH   8
#define EPD_TEXT_CHAR_HEIGHT  17
/* Extra blank rows between two lines when '\n' is used, in unscaled pixels. */
#ifndef EPD_TEXT_LINE_GAP
#define EPD_TEXT_LINE_GAP     1
#endif

/* Initialize GPIO and SPI device. Safe to call more than once. */
esp_err_t epd_init(void);
/* Draw a diagnostic pattern (frame + vertical bars) and perform a full refresh. */
esp_err_t epd_show_test_pattern(void);
/*
 * Write a 1-bit packed bitmap (MSB = leftmost pixel), exactly EPD_BITMAP_LEN
 * bytes, in the controller's native portrait layout: packet index
 * yP * EPD_CANVAS_STRIDE + xP / 8, bit (0x80 >> (xP % 8)), 0 = black.
 * Performs a full refresh. The buffer is copied out immediately, so callers may
 * reuse or free it as soon as this function returns.
 */
esp_err_t epd_show_bitmap(const uint8_t *bitmap, bool invert);

/* ------------------------------------------------------------------------- */
/* Software canvas: drawing only touches RAM, the panel is written by         */
/* epd_flush() (or by the epd_show_* helpers that flush for you).             */
/* ------------------------------------------------------------------------- */

/* Built-in diagnostic patterns for epd_draw_pattern() / epd_show_pattern(). */
typedef enum {
    /* Same picture as epd_show_test_pattern(): top bar + left bar (inverted). */
    EPD_PATTERN_FRAME_BARS = 0,
    /* 8 x 8 checkerboard. */
    EPD_PATTERN_CHECKERBOARD,
    /* Grid: one black line every 16 px in both directions. */
    EPD_PATTERN_GRID,
    /* Horizontal lines, one every 8 rows. */
    EPD_PATTERN_HLINES,
    /* Vertical lines, one every 8 columns. */
    EPD_PATTERN_VLINES,
    /* Centre cross (3 px wide) plus a 1 px border. */
    EPD_PATTERN_CROSS,
    /* Both diagonals of the canvas. */
    EPD_PATTERN_DIAGONAL,
    /* Whole canvas black. */
    EPD_PATTERN_ALL_BLACK,
    /* Whole canvas white. */
    EPD_PATTERN_ALL_WHITE,
    EPD_PATTERN_COUNT
} epd_pattern_t;

/* Fill the whole canvas with white (black = false) or black (black = true). */
esp_err_t epd_canvas_clear(bool black);
/* Set one logical pixel (black = true draws black). Out-of-range coordinates are rejected. */
esp_err_t epd_canvas_set_pixel(int x, int y, bool black);
/* Fill a rectangle, clipped to the canvas; fully off-canvas rectangles are rejected. */
esp_err_t epd_canvas_fill_rect(int x, int y, int w, int h, bool black);
/* Horizontal line of w pixels starting at (x, y), clipped to the canvas. */
esp_err_t epd_canvas_hline(int x, int y, int w, bool black);
/* Vertical line of h pixels starting at (x, y), clipped to the canvas. */
esp_err_t epd_canvas_vline(int x, int y, int h, bool black);

/*
 * Blit a row-major, MSB-first, 1 bit per pixel bitmap onto the canvas with its
 * top-left corner at (x, y). data holds h rows of stride bytes, a set bit is a
 * foreground pixel drawn as black (black = true) or white (black = false); the
 * caller's buffer is never modified. Every source pixel becomes a scale x scale
 * block, so scale = 1 is 1:1 and scale = 2 doubles both axes. Anything outside
 * the canvas is clipped.
 * This is the glyph path for fonts that live outside the firmware's own ASCII
 * table (the 16 x 16 hanzi blob), and it avoids one call per pixel.
 * Returns ESP_ERR_INVALID_ARG for NULL data, a non-positive width/height/stride
 * or scale == 0.
 */
esp_err_t epd_canvas_blit_1bpp(int x, int y, int w, int h,
                               const uint8_t *data, int stride,
                               uint8_t scale, bool black);

/* ------------------------------------------------------------------------- */
/* ASCII text (glyphs from main/font.h, 8 x 17, codes 0x20 .. 0x7E)           */
/* ------------------------------------------------------------------------- */

/*
 * Draw one character with its top-left corner at canvas (x, y), magnified by an
 * integer factor (scale = 1 -> 8 x 17 px, scale = 2 -> 16 x 34 px, ...).
 * black = true draws opaque text, black = false punches white text through an
 * already painted background. Anything outside the canvas is clipped.
 * Returns ESP_ERR_INVALID_ARG for scale == 0, ESP_ERR_NOT_SUPPORTED (nothing
 * drawn) when the code is outside 0x20 .. 0x7E.
 */
esp_err_t epd_draw_char(int x, int y, char ch, uint8_t scale, bool black);

/*
 * Draw a NUL-terminated string starting at canvas (x, y) = top-left of the first
 * glyph. Each accepted character advances the cursor by EPD_TEXT_CHAR_WIDTH *
 * scale pixels; '\n' starts a new line at the original x with
 * (EPD_TEXT_CHAR_HEIGHT + EPD_TEXT_LINE_GAP) * scale pixels of leading, '\r' is
 * ignored. Bytes outside 0x20 .. 0x7E are skipped (logged, no cursor movement)
 * so a stray non-ASCII byte never aborts the rest of the text.
 * Returns ESP_ERR_INVALID_ARG for a NULL text or scale == 0.
 */
esp_err_t epd_draw_string(int x, int y, const char *text, uint8_t scale, bool black);

/*
 * Same as epd_draw_string(), but x is computed so the longest line is centred
 * horizontally on the canvas; y is still caller-controlled.
 */
esp_err_t epd_draw_string_centered(int y, const char *text, uint8_t scale, bool black);

/* Width in pixels of the longest line of text (0 for NULL text or scale == 0). */
int epd_text_width(const char *text, uint8_t scale);
/* Height in pixels of the whole text block, line feeding included. */
int epd_text_height(const char *text, uint8_t scale);

/* Draw a built-in pattern into the canvas (no refresh, blocks nothing on BUSY). */
esp_err_t epd_draw_pattern(epd_pattern_t pattern);
/* Pattern name for logging, e.g. "frame_bars"; never NULL for valid values. */
const char *epd_pattern_name(epd_pattern_t pattern);
/*
 * Push the canvas to the panel: re-init the controller, reload the seller LUTs,
 * write image RAM, issue a full refresh (0x12) and power the panel off again.
 * Takes about 9 s in total (1.5 s power-off wait included), so call it from a task.
 */
esp_err_t epd_flush(void);
/* epd_draw_pattern() followed by epd_flush(). */
esp_err_t epd_show_pattern(epd_pattern_t pattern);

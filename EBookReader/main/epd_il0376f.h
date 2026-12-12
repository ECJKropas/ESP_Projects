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
 *   DC = GPIO25, CS1 = GPIO27, BUSY = GPIO34, CS2 not connected.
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

/* Initialize GPIO and SPI device. Safe to call more than once. */
esp_err_t epd_init(void);
/* Draw a diagnostic pattern (frame + vertical bars) and perform a full refresh. */
esp_err_t epd_show_test_pattern(void);
/* Write a 1-bit packed bitmap (MSB = leftmost pixel), exactly EPD_BITMAP_LEN bytes. */
esp_err_t epd_show_bitmap(const uint8_t *bitmap, bool invert);

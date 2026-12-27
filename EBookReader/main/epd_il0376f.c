#include "epd_il0376f.h"
#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
/* 8 x 17 ASCII glyph table, font_ascii[ch - FONT_ASCII_FIRST_CHAR][y][x]. */
#include "font.h"

#if (FONT_ASCII_WIDTH != EPD_TEXT_CHAR_WIDTH) || (FONT_ASCII_HEIGHT != EPD_TEXT_CHAR_HEIGHT)
#error "font.h glyph size does not match EPD_TEXT_CHAR_WIDTH / EPD_TEXT_CHAR_HEIGHT"
#endif

/* Pins come from docs/pin.toml ([EInkDriverBoard]); do not change that file. */
#define PIN_EPD_SCK   ((gpio_num_t)EPD_PIN_SCK)
#define PIN_EPD_MOSI  ((gpio_num_t)EPD_PIN_SDA)  /* Driver-board SDA = SPI MOSI, not I2C. */
#define PIN_EPD_RST   ((gpio_num_t)EPD_PIN_RST)
#define PIN_EPD_DC    ((gpio_num_t)EPD_PIN_DC)
#define PIN_EPD_CS    ((gpio_num_t)EPD_PIN_CS1)
#define PIN_EPD_BUSY  ((gpio_num_t)EPD_PIN_BUSY)

/*
 * GPIO34..GPIO39 are input-only and have no internal pull-up/pull-down.
 * BUSY sits on GPIO32 here, so the internal pull-up is available; the guard below
 * stays so the port keeps working if BUSY is ever moved to a 34..39 pin.
 */
#if (EPD_PIN_BUSY < 34)
#define EPD_BUSY_PULLUP GPIO_PULLUP_ENABLE
#else
#define EPD_BUSY_PULLUP GPIO_PULLUP_DISABLE
#endif

#define SPI_HOST_USED SPI2_HOST
#define SPI_CLOCK_HZ  (8 * 1000 * 1000)
#define POWER_ON_TIMEOUT_MS  1000
#define REFRESH_TIMEOUT_MS   12000

static const char *TAG = "IL0376F";
static spi_device_handle_t s_spi;
static bool s_initialized;

// 2bpp image buffer: 104 * 212 / 4 = 5512 bytes.
// Keep it in static storage instead of consuming the app_main task stack.
static uint8_t s_frame[EPD_WIDTH * EPD_HEIGHT / 4];

// 1bpp software canvas (2756 bytes) in the controller's native portrait layout:
// line yP occupies bytes [yP * 13, yP * 13 + 12], bit (0x80 >> (xP % 8)), 0 = black.
// The public drawing API speaks landscape 212x104 and maps into this buffer, so no
// panel traffic happens until epd_flush() is called. Lazily initialized to white.
static uint8_t s_canvas[EPD_BITMAP_LEN];
static bool s_canvas_ready;

/* LUT data copied from the seller's EPaper_213_Driver.ino (eight 15-byte tables). */
static const uint8_t lut_20_vcom0[15] = {0x0E,0x14,0x01,0x0A,0x06,0x04,0x0A,0x0A,0x0F,0x03,0x03,0x0C,0x06,0x0A,0x00};
static const uint8_t lut_21_w[15]     = {0x0E,0x14,0x01,0x0A,0x46,0x04,0x8A,0x4A,0x0F,0x83,0x43,0x0C,0x86,0x0A,0x04};
static const uint8_t lut_22_b[15]     = {0x0E,0x14,0x01,0x8A,0x06,0x04,0x8A,0x4A,0x0F,0x83,0x43,0x0C,0x06,0x4A,0x04};
static const uint8_t lut_23_g1[15]    = {0x8E,0x94,0x01,0x8A,0x06,0x04,0x8A,0x4A,0x0F,0x83,0x43,0x0C,0x06,0x0A,0x04};
static const uint8_t lut_24_g2[15]    = {0x8E,0x94,0x01,0x8A,0x86,0x04,0x8A,0x4A,0x0F,0x83,0x43,0x0C,0x86,0x0A,0x04};
static const uint8_t lut_25_vcom1[15] = {0x03,0x1D,0x00,0x01,0x08,0x00,0x37,0x37,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t lut_26_red0[15]  = {0x83,0x5D,0x00,0x81,0x48,0x00,0x77,0x77,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t lut_27_red1[15]  = {0x03,0x1D,0x00,0x01,0x08,0x00,0x37,0x37,0x00,0x00,0x00,0x00,0x00,0x00,0x00};

static esp_err_t spi_send(const uint8_t *data, size_t len, bool is_data)
{
    if (!s_spi || !data || len == 0) return ESP_ERR_INVALID_STATE;
    gpio_set_level(PIN_EPD_DC, is_data ? 1 : 0);
    spi_transaction_t t = {0};
    t.length = len * 8;
    t.tx_buffer = data;
    return spi_device_polling_transmit(s_spi, &t);
}
static esp_err_t cmd(uint8_t c) { return spi_send(&c, 1, false); }
static esp_err_t data_byte(uint8_t d) { return spi_send(&d, 1, true); }
static esp_err_t data_bytes(const uint8_t *p, size_t n) { return spi_send(p, n, true); }

/* Seller's Wait_Busy(): BUSY low means busy, high means idle. */
static esp_err_t wait_busy(uint32_t timeout_ms, const char *operation)
{
    /* 1 FreeRTOS tick = 10 ms at the default configTICK_RATE_HZ=100, so poll in 10 ms steps. */
    const uint32_t step_ms = 10;
    for (uint32_t elapsed = 0; elapsed < timeout_ms; elapsed += step_ms) {
        if (gpio_get_level(PIN_EPD_BUSY) != 0) {
            ESP_LOGI(TAG, "%s: BUSY released after %lu ms", operation, (unsigned long)elapsed);
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(step_ms));
    }
    ESP_LOGE(TAG, "%s: BUSY timeout after %lu ms (level=%d)", operation,
             (unsigned long)timeout_ms, gpio_get_level(PIN_EPD_BUSY));
    return ESP_ERR_TIMEOUT;
}

static esp_err_t reset_panel(void)
{
    gpio_set_level(PIN_EPD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_EPD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    return ESP_OK;
}

static esp_err_t power_on(void)
{
    ESP_RETURN_ON_ERROR(cmd(0x04), TAG, "power-on command failed");
    return wait_busy(POWER_ON_TIMEOUT_MS, "power-on");
}

static esp_err_t init_display(void)
{
    ESP_RETURN_ON_ERROR(reset_panel(), TAG, "reset failed");
    ESP_RETURN_ON_ERROR(cmd(0x01), TAG, "PWR command failed");
    const uint8_t pwr[] = {0x07,0x00,0x08,0x00};
    ESP_RETURN_ON_ERROR(data_bytes(pwr, sizeof(pwr)), TAG, "PWR data failed");
    ESP_RETURN_ON_ERROR(cmd(0x06), TAG, "BTST command failed");
    const uint8_t btst[] = {0x07,0x07,0x07};
    ESP_RETURN_ON_ERROR(data_bytes(btst, sizeof(btst)), TAG, "BTST data failed");
    ESP_RETURN_ON_ERROR(power_on(), TAG, "panel power-on failed");
    ESP_RETURN_ON_ERROR(cmd(0x00), TAG, "PSR command failed");
    ESP_RETURN_ON_ERROR(data_byte(0xCF), TAG, "PSR data failed");
    ESP_RETURN_ON_ERROR(cmd(0x50), TAG, "CDI command failed");
    ESP_RETURN_ON_ERROR(data_byte(0x37), TAG, "CDI data failed");
    ESP_RETURN_ON_ERROR(cmd(0x30), TAG, "LPRD command failed");
    ESP_RETURN_ON_ERROR(data_byte(0x39), TAG, "LPRD data failed");
    ESP_RETURN_ON_ERROR(cmd(0x61), TAG, "TRES command failed");
    const uint8_t tres[] = {0x68,0x00,0xD4,0x00}; /* width 104, height 212 */
    ESP_RETURN_ON_ERROR(data_bytes(tres, sizeof(tres)), TAG, "TRES data failed");
    ESP_RETURN_ON_ERROR(cmd(0x82), TAG, "VDCS command failed");
    ESP_RETURN_ON_ERROR(data_byte(0x0E), TAG, "VDCS data failed");
    return ESP_OK;
}

static esp_err_t load_luts(void)
{
    const struct { uint8_t command; const uint8_t *bytes; } lut[] = {
        {0x20,lut_20_vcom0},{0x21,lut_21_w},{0x22,lut_22_b},{0x23,lut_23_g1},
        {0x24,lut_24_g2},{0x25,lut_25_vcom1},{0x26,lut_26_red0},{0x27,lut_27_red1},
    };
    for (size_t i = 0; i < sizeof(lut)/sizeof(lut[0]); ++i) {
        ESP_RETURN_ON_ERROR(cmd(lut[i].command), TAG, "LUT command failed");
        ESP_RETURN_ON_ERROR(data_bytes(lut[i].bytes, 15), TAG, "LUT data failed");
    }
    return ESP_OK;
}

static esp_err_t refresh(void)
{
    ESP_RETURN_ON_ERROR(cmd(0x12), TAG, "display refresh command failed");
    return wait_busy(REFRESH_TIMEOUT_MS, "full refresh");
}

static esp_err_t power_off(void)
{
    ESP_RETURN_ON_ERROR(cmd(0x50), TAG, "power-off CDI command failed");
    ESP_RETURN_ON_ERROR(data_byte(0x17), TAG, "power-off CDI data failed");
    ESP_RETURN_ON_ERROR(cmd(0x82), TAG, "power-off VDCS command failed");
    ESP_RETURN_ON_ERROR(data_byte(0x00), TAG, "power-off VDCS data failed");
    ESP_RETURN_ON_ERROR(cmd(0x01), TAG, "power-off PWR command failed");
    const uint8_t pwr[] = {0x02,0x00,0x00,0x00};
    ESP_RETURN_ON_ERROR(data_bytes(pwr, sizeof(pwr)), TAG, "power-off PWR data failed");
    vTaskDelay(pdMS_TO_TICKS(1500));
    return cmd(0x02);
}

esp_err_t epd_init(void)
{
    if (s_initialized) return ESP_OK;
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << PIN_EPD_RST) |
                        (1ULL << PIN_EPD_DC),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&out), TAG, "output GPIO config failed");
    gpio_config_t in = {
        .pin_bit_mask = (1ULL<<PIN_EPD_BUSY),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = EPD_BUSY_PULLUP,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&in), TAG, "BUSY GPIO config failed");
    // gpio_set_level(PIN_EPD_CS, 1);
    gpio_set_level(PIN_EPD_DC, 0);
    gpio_set_level(PIN_EPD_RST, 1);

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_EPD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_EPD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 8192,
    };
    esp_err_t err = spi_bus_initialize(SPI_HOST_USED, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    spi_device_interface_config_t dev = {
        .clock_speed_hz = SPI_CLOCK_HZ,
        .mode = 0,
        .spics_io_num = PIN_EPD_CS,
        .queue_size = 1,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(SPI_HOST_USED, &dev, &s_spi), TAG, "SPI device add failed");
    s_initialized = true;
    ESP_LOGI(TAG, "SPI ready: SCK=%d MOSI=%d CS=%d DC=%d RST=%d BUSY=%d",
             (int)EPD_PIN_SCK, (int)EPD_PIN_SDA, (int)EPD_PIN_CS1,
             (int)EPD_PIN_DC, (int)EPD_PIN_RST, (int)EPD_PIN_BUSY);
    ESP_LOGI(TAG, "Initial BUSY level=%d (seller sample says idle=HIGH)", gpio_get_level(PIN_EPD_BUSY));
    return ESP_OK;
}

esp_err_t epd_show_bitmap(const uint8_t *bitmap, bool invert)
{
    if (!s_initialized || !bitmap) return ESP_ERR_INVALID_STATE;
    static const uint8_t nibble_expand[16] = {
        0x00,0x03,0x0C,0x0F,0x30,0x33,0x3C,0x3F,
        0xC0,0xC3,0xCC,0xCF,0xF0,0xF3,0xFC,0xFF
    };
    uint8_t *frame = s_frame;
    size_t out = 0;
    for (size_t i = 0; i < EPD_BITMAP_LEN; ++i) {
        uint8_t b = invert ? (uint8_t)~bitmap[i] : bitmap[i];
        frame[out++] = nibble_expand[(b >> 4) & 0x0F];
        frame[out++] = nibble_expand[b & 0x0F];
    }

    ESP_LOGI(TAG, "Initializing IL0376F and loading seller LUTs...");
    ESP_RETURN_ON_ERROR(init_display(), TAG, "display initialization failed");
    ESP_RETURN_ON_ERROR(load_luts(), TAG, "LUT load failed");
    ESP_RETURN_ON_ERROR(cmd(0x10), TAG, "image RAM command failed");
    ESP_RETURN_ON_ERROR(data_bytes(frame, out), TAG, "image RAM write failed");
    ESP_LOGI(TAG, "Image data sent (%u bytes); starting full refresh", (unsigned)out);
    esp_err_t err = refresh();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Refresh did not complete; leaving panel powered for diagnosis");
        return err;
    }
    ESP_LOGI(TAG, "Refresh complete; powering panel off");
    return power_off();
}


/* ---------------------------------------------------------------------------
 * Software canvas for the public drawing API.
 *
 * Logical coordinates are landscape 212x104 with the origin at the top-left.
 * A logical pixel (x, y) is stored at portrait (xP, yP) = (y, EPD_HEIGHT - 1 - x),
 * bit (0x80 >> (xP % 8)) of byte yP * EPD_CANVAS_STRIDE + xP / 8, where 0 means
 * black. Nothing here touches SPI: the panel is only driven by epd_flush().
 * ------------------------------------------------------------------------- */

static void canvas_ensure(void)
{
    if (!s_canvas_ready) {
        memset(s_canvas, 0xFF, sizeof(s_canvas));
        s_canvas_ready = true;
    }
}

/* No clipping here, every caller below clips first. */
static void canvas_put(int x, int y, bool black)
{
    const int xP = y;
    const int yP = (EPD_HEIGHT - 1) - x;
    const size_t index = (size_t)yP * (size_t)EPD_CANVAS_STRIDE + (size_t)(xP / 8);
    const uint8_t mask = (uint8_t)(0x80u >> (xP % 8));

    if (black) {
        s_canvas[index] &= (uint8_t)~mask;
    } else {
        s_canvas[index] |= mask;
    }
}

esp_err_t epd_canvas_clear(bool black)
{
    memset(s_canvas, black ? 0x00 : 0xFF, sizeof(s_canvas));
    s_canvas_ready = true;
    return ESP_OK;
}

esp_err_t epd_canvas_set_pixel(int x, int y, bool black)
{
    if (x < 0 || x >= EPD_CANVAS_WIDTH || y < 0 || y >= EPD_CANVAS_HEIGHT) {
        return ESP_ERR_INVALID_ARG;
    }
    canvas_ensure();
    canvas_put(x, y, black);
    return ESP_OK;
}

esp_err_t epd_canvas_fill_rect(int x, int y, int w, int h, bool black)
{
    if (w <= 0 || h <= 0) return ESP_ERR_INVALID_ARG;

    long x0 = x;
    long y0 = y;
    long x1 = (long)x + (long)w;
    long y1 = (long)y + (long)h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > EPD_CANVAS_WIDTH) x1 = EPD_CANVAS_WIDTH;
    if (y1 > EPD_CANVAS_HEIGHT) y1 = EPD_CANVAS_HEIGHT;
    if (x0 >= x1 || y0 >= y1) return ESP_ERR_INVALID_ARG; /* completely off canvas */

    canvas_ensure();
    for (long yy = y0; yy < y1; ++yy) {
        for (long xx = x0; xx < x1; ++xx) {
            canvas_put((int)xx, (int)yy, black);
        }
    }
    return ESP_OK;
}

esp_err_t epd_canvas_hline(int x, int y, int w, bool black)
{
    return epd_canvas_fill_rect(x, y, w, 1, black);
}

esp_err_t epd_canvas_vline(int x, int y, int h, bool black)
{
    return epd_canvas_fill_rect(x, y, 1, h, black);
}

esp_err_t epd_canvas_blit_1bpp(int x, int y, int w, int h,
                               const uint8_t *data, int stride,
                               uint8_t scale, bool black)
{
    if (data == NULL || w <= 0 || h <= 0 || stride <= 0 || scale == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    canvas_ensure();
    const int s = (int)scale;
    /* Columns the stride can actually address, so a too small stride clips
     * instead of reading past the bitmap. */
    const int max_bits = stride * 8;
    const int cols = (w < max_bits) ? w : max_bits;

    for (int gy = 0; gy < h; ++gy) {
        const uint8_t *row = data + (size_t)gy * (size_t)stride;
        for (int gx = 0; gx < cols; ++gx) {
            if (((row[gx / 8] >> (7 - (gx % 8))) & 1u) == 0) continue;

            const int px = x + gx * s;
            const int py = y + gy * s;

            if (s == 1) {
                /* Fast path: one canvas pixel per glyph pixel. */
                if (px >= 0 && px < EPD_CANVAS_WIDTH && py >= 0 && py < EPD_CANVAS_HEIGHT) {
                    canvas_put(px, py, black);
                }
            } else {
                (void)epd_canvas_fill_rect(px, py, s, s, black);
            }
        }
    }
    return ESP_OK;
}

/* ---- ASCII text (glyphs from main/font.h, 8 x 17, codes 0x20 .. 0x7E) ----- */

static bool text_code_supported(unsigned char code)
{
    return code >= FONT_ASCII_FIRST_CHAR && code <= FONT_ASCII_LAST_CHAR;
}

esp_err_t epd_draw_char(int x, int y, char ch, uint8_t scale, bool black)
{
    if (scale == 0) return ESP_ERR_INVALID_ARG;

    const unsigned char code = (unsigned char)ch;
    if (!text_code_supported(code)) return ESP_ERR_NOT_SUPPORTED;

    /* font_ascii is [95][17][8] of bool; index 0 is 0x20 (space). */
    const bool (*glyph)[FONT_ASCII_WIDTH] = font_ascii[code - FONT_ASCII_FIRST_CHAR];

    canvas_ensure();
    const int s = (int)scale;

    for (int gy = 0; gy < FONT_ASCII_HEIGHT; ++gy) {
        for (int gx = 0; gx < FONT_ASCII_WIDTH; ++gx) {
            if (!glyph[gy][gx]) continue;

            const int px = x + gx * s;
            const int py = y + gy * s;

            if (s == 1) {
                /* Fast path: one canvas pixel per glyph pixel. */
                if (px >= 0 && px < EPD_CANVAS_WIDTH && py >= 0 && py < EPD_CANVAS_HEIGHT) {
                    canvas_put(px, py, black);
                }
            } else {
                /* Clipping happens inside epd_canvas_fill_rect(); a rejected block
                 * simply means that part of the glyph is off canvas. */
                (void)epd_canvas_fill_rect(px, py, s, s, black);
            }
        }
    }

    /* Off-canvas placement is clipped, not an error: drawing nothing is still OK. */
    return ESP_OK;
}

esp_err_t epd_draw_string(int x, int y, const char *text, uint8_t scale, bool black)
{
    if (text == NULL || scale == 0) return ESP_ERR_INVALID_ARG;

    const int advance = FONT_ASCII_WIDTH * (int)scale;
    const int line_step = (FONT_ASCII_HEIGHT + EPD_TEXT_LINE_GAP) * (int)scale;
    int cx = x;
    int cy = y;
    int skipped = 0;

    for (const char *p = text; *p != '\0'; ++p) {
        const unsigned char code = (unsigned char)*p;

        if (code == '\n') {
            cx = x;
            cy += line_step;
            continue;
        }
        if (code == '\r') continue; /* tolerate CRLF */
        if (!text_code_supported(code)) {
            ++skipped; /* unsupported byte: skip it, keep the cursor where it is */
            continue;
        }

        const esp_err_t err = epd_draw_char(cx, cy, (char)code, scale, black);
        if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED) return err;
        cx += advance;
    }

    if (skipped > 0) {
        ESP_LOGW(TAG, "Skipped %d unsupported byte(s) while drawing \"%s\"", skipped, text);
    }
    return ESP_OK;
}

int epd_text_width(const char *text, uint8_t scale)
{
    if (text == NULL || scale == 0) return 0;

    const int advance = FONT_ASCII_WIDTH * (int)scale;
    int widest = 0;
    int current = 0;

    for (const char *p = text; *p != '\0'; ++p) {
        const unsigned char code = (unsigned char)*p;
        if (code == '\n') {
            if (current > widest) widest = current;
            current = 0;
            continue;
        }
        if (code == '\r' || !text_code_supported(code)) continue;
        current += advance;
    }
    return (current > widest) ? current : widest;
}

int epd_text_height(const char *text, uint8_t scale)
{
    if (text == NULL || scale == 0) return 0;

    int lines = 1;
    for (const char *p = text; *p != '\0'; ++p) {
        if (*p == '\n') ++lines;
    }
    /* lines glyph rows plus (lines - 1) gaps in between, all scaled. */
    return (lines * FONT_ASCII_HEIGHT + (lines - 1) * EPD_TEXT_LINE_GAP) * (int)scale;
}

esp_err_t epd_draw_string_centered(int y, const char *text, uint8_t scale, bool black)
{
    if (text == NULL || scale == 0) return ESP_ERR_INVALID_ARG;

    const int x = (EPD_CANVAS_WIDTH - epd_text_width(text, scale)) / 2;
    return epd_draw_string(x, y, text, scale, black);
}

/* ---- built-in patterns (drawn on a freshly cleared white canvas) ---------- */

static void pattern_frame_bars(void)
{
    /* Pixel-identical to the original epd_show_test_pattern(): a top bar of
     * seven rows plus a left bar of thirteen columns, XOR-ed so the corner
     * where they overlap stays white. */
    for (int y = 0; y < EPD_CANVAS_HEIGHT; ++y) {
        for (int x = 0; x < EPD_CANVAS_WIDTH; ++x) {
            canvas_put(x, y, (y <= 6) ^ (x <= 12));
        }
    }
}

static void pattern_checkerboard(void)
{
    for (int y = 0; y < EPD_CANVAS_HEIGHT; ++y) {
        for (int x = 0; x < EPD_CANVAS_WIDTH; ++x) {
            canvas_put(x, y, (((x / 8) + (y / 8)) & 1) == 0);
        }
    }
}

static void pattern_grid(void)
{
    for (int y = 0; y < EPD_CANVAS_HEIGHT; ++y) {
        for (int x = 0; x < EPD_CANVAS_WIDTH; ++x) {
            canvas_put(x, y, (x % 16 == 0) || (y % 16 == 0));
        }
    }
}

static void pattern_hlines(void)
{
    for (int y = 0; y < EPD_CANVAS_HEIGHT; y += 8) {
        epd_canvas_hline(0, y, EPD_CANVAS_WIDTH, true);
    }
}

static void pattern_vlines(void)
{
    for (int x = 0; x < EPD_CANVAS_WIDTH; x += 8) {
        epd_canvas_vline(x, 0, EPD_CANVAS_HEIGHT, true);
    }
}

static void pattern_cross(void)
{
    const int cx = EPD_CANVAS_WIDTH / 2;
    const int cy = EPD_CANVAS_HEIGHT / 2;

    epd_canvas_fill_rect(0, 0, EPD_CANVAS_WIDTH, 1, true);
    epd_canvas_fill_rect(0, EPD_CANVAS_HEIGHT - 1, EPD_CANVAS_WIDTH, 1, true);
    epd_canvas_vline(0, 0, EPD_CANVAS_HEIGHT, true);
    epd_canvas_vline(EPD_CANVAS_WIDTH - 1, 0, EPD_CANVAS_HEIGHT, true);

    epd_canvas_fill_rect(cx - 1, 2, 3, EPD_CANVAS_HEIGHT - 4, true);
    epd_canvas_fill_rect(2, cy - 1, EPD_CANVAS_WIDTH - 4, 3, true);
}

static void pattern_diagonal(void)
{
    for (int x = 0; x < EPD_CANVAS_WIDTH; ++x) {
        const int y = (int)(((long)x * (EPD_CANVAS_HEIGHT - 1)) / (EPD_CANVAS_WIDTH - 1));
        canvas_put(x, y, true);
        canvas_put(x, (EPD_CANVAS_HEIGHT - 1) - y, true);
    }
}

const char *epd_pattern_name(epd_pattern_t pattern)
{
    switch (pattern) {
    case EPD_PATTERN_FRAME_BARS:   return "frame_bars";
    case EPD_PATTERN_CHECKERBOARD: return "checkerboard";
    case EPD_PATTERN_GRID:         return "grid";
    case EPD_PATTERN_HLINES:       return "hlines";
    case EPD_PATTERN_VLINES:       return "vlines";
    case EPD_PATTERN_CROSS:        return "cross";
    case EPD_PATTERN_DIAGONAL:     return "diagonal";
    case EPD_PATTERN_ALL_BLACK:    return "all_black";
    case EPD_PATTERN_ALL_WHITE:    return "all_white";
    default:                       return "unknown";
    }
}

esp_err_t epd_draw_pattern(epd_pattern_t pattern)
{
    if ((int)pattern < 0 || pattern >= EPD_PATTERN_COUNT) {
        ESP_LOGE(TAG, "Unknown pattern id %d", (int)pattern);
        return ESP_ERR_INVALID_ARG;
    }

    /* Every pattern starts from a known state, exactly like the original
     * test pattern did, so repeated draws never blend into each other. */
    ESP_RETURN_ON_ERROR(epd_canvas_clear(pattern == EPD_PATTERN_ALL_BLACK), TAG,
                        "canvas clear failed");

    switch (pattern) {
    case EPD_PATTERN_FRAME_BARS:   pattern_frame_bars();   break;
    case EPD_PATTERN_CHECKERBOARD: pattern_checkerboard(); break;
    case EPD_PATTERN_GRID:         pattern_grid();         break;
    case EPD_PATTERN_HLINES:       pattern_hlines();       break;
    case EPD_PATTERN_VLINES:       pattern_vlines();       break;
    case EPD_PATTERN_CROSS:        pattern_cross();        break;
    case EPD_PATTERN_DIAGONAL:     pattern_diagonal();     break;
    case EPD_PATTERN_ALL_BLACK:
    case EPD_PATTERN_ALL_WHITE:    break;                  /* clear() did the job */
    default:                       return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t epd_flush(void)
{
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    canvas_ensure();
    ESP_LOGI(TAG, "Flushing %dx%d canvas to panel (full refresh)", EPD_CANVAS_WIDTH, EPD_CANVAS_HEIGHT);
    return epd_show_bitmap(s_canvas, false);
}

esp_err_t epd_show_pattern(epd_pattern_t pattern)
{
    ESP_RETURN_ON_ERROR(epd_draw_pattern(pattern), TAG, "drawing pattern %s failed",
                        epd_pattern_name(pattern));
    return epd_flush();
}

/* Kept for backwards compatibility with the original bring-up test: it now simply
 * draws EPD_PATTERN_FRAME_BARS into the canvas and flushes it, which produces the
 * same 2756 bytes epd_show_bitmap() used to receive, so the picture on the panel
 * and the refresh sequence are unchanged. */
esp_err_t epd_show_test_pattern(void)
{
    return epd_show_pattern(EPD_PATTERN_FRAME_BARS);
}
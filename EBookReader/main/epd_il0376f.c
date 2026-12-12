#include "epd_il0376f.h"
#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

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


esp_err_t epd_show_test_pattern(void)
{
    static uint8_t bitmap[EPD_BITMAP_LEN];

    // 默认全白
    memset(bitmap, 0xFF, sizeof(bitmap));

    // 四个区域：左上白、右上黑、左下黑、右下白
    for (int y = 0; y < EPD_HEIGHT; ++y) {
        for (int x = 0; x < EPD_WIDTH; ++x) {
            bool black =
                (x >= EPD_WIDTH / 2 && y < EPD_HEIGHT / 2) ||
                (x < EPD_WIDTH / 2 && y >= EPD_HEIGHT / 2);

            if (black) {
                bitmap[y * (EPD_WIDTH / 8) + x / 8]
                    &= (uint8_t)~(0x80 >> (x % 8));
            }
        }
    }

    return epd_show_bitmap(bitmap, false);
}

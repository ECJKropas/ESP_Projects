
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_err.h"

static const char *TAG = "EPD_TRIAL";

// ESP32 GPIO
#define PIN_SCK     14
#define PIN_MOSI    13
#define PIN_CS      27
#define PIN_DC      25
#define PIN_RST     26
#define PIN_BUSY    34

// Experimental panel assumption:
// SSD1680, 250 x 122
#define EPD_WIDTH   250
#define EPD_HEIGHT  122
#define EPD_BYTES   (((EPD_WIDTH + 7) / 8) * EPD_HEIGHT)

static spi_device_handle_t epd_spi;

// SSD1680 command
#define CMD_SWRESET             0x12
#define CMD_DRIVER_OUTPUT       0x01
#define CMD_DATA_ENTRY          0x11
#define CMD_SET_RAM_X           0x44
#define CMD_SET_RAM_Y           0x45
#define CMD_SET_X_COUNTER       0x4E
#define CMD_SET_Y_COUNTER       0x4F
#define CMD_WRITE_RAM           0x24
#define CMD_BORDER_WAVEFORM     0x3C
#define CMD_TEMP_SENSOR         0x18
#define CMD_DISPLAY_UPDATE      0x22
#define CMD_MASTER_ACTIVATE     0x20

static void spi_write_bytes(const uint8_t *data, size_t len)
{
    spi_transaction_t t = {
        .length = len * 8,
        .tx_buffer = data
    };

    ESP_ERROR_CHECK(spi_device_transmit(epd_spi, &t));
}

static void epd_command(uint8_t cmd)
{
    gpio_set_level(PIN_DC, 0);
    spi_write_bytes(&cmd, 1);
}

static void epd_data(uint8_t data)
{
    gpio_set_level(PIN_DC, 1);
    spi_write_bytes(&data, 1);
}

static void epd_wait_busy(int timeout_ms)
{
    ESP_LOGI(TAG, "Waiting for BUSY...");

    int elapsed = 0;

    while (gpio_get_level(PIN_BUSY) == 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
        elapsed += 10;

        if (elapsed >= timeout_ms) {
            ESP_LOGE(TAG, "BUSY timeout!");
            return;
        }
    }

    ESP_LOGI(TAG, "BUSY released.");
}

static void epd_reset(void)
{
    ESP_LOGI(TAG, "Resetting display...");

    gpio_set_level(PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(20));

    gpio_set_level(PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));

    gpio_set_level(PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(200));

    epd_wait_busy(3000);
}

static void epd_init(void)
{
    ESP_LOGI(TAG, "Sending SSD1680 initialization...");

    epd_reset();

    // Software reset
    epd_command(CMD_SWRESET);
    epd_wait_busy(3000);

    // Driver output control
    epd_command(CMD_DRIVER_OUTPUT);
    epd_data(0xF9);
    epd_data(0x00);
    epd_data(0x00);

    // Data entry mode
    epd_command(CMD_DATA_ENTRY);
    epd_data(0x03);

    // X address range: 0 - 31
    epd_command(CMD_SET_RAM_X);
    epd_data(0x00);
    epd_data(0x1F);

    // Y address range: 0 - 121
    epd_command(CMD_SET_RAM_Y);
    epd_data(0x00);
    epd_data(0x00);
    epd_data(0x79);
    epd_data(0x00);

    // Border waveform
    epd_command(CMD_BORDER_WAVEFORM);
    epd_data(0x05);

    // Temperature sensor
    epd_command(CMD_TEMP_SENSOR);
    epd_data(0x80);

    // Initial RAM address
    epd_command(CMD_SET_X_COUNTER);
    epd_data(0x00);

    epd_command(CMD_SET_Y_COUNTER);
    epd_data(0x00);
    epd_data(0x00);

    ESP_LOGI(TAG, "Initialization commands sent.");
}

static void epd_refresh(void)
{
    epd_command(CMD_DISPLAY_UPDATE);
    epd_data(0xF7);

    epd_command(CMD_MASTER_ACTIVATE);

    epd_wait_busy(15000);
}

static void epd_draw_pattern(void)
{
    uint8_t line[32];

    ESP_LOGI(TAG, "Writing test pattern...");

    epd_command(CMD_SET_X_COUNTER);
    epd_data(0x00);

    epd_command(CMD_SET_Y_COUNTER);
    epd_data(0x00);
    epd_data(0x00);

    epd_command(CMD_WRITE_RAM);

    for (int y = 0; y < EPD_HEIGHT; y++) {
        for (int x = 0; x < 32; x++) {
            // White background, black horizontal bands
            if ((y / 10) % 2 == 0) {
                line[x] = 0x00;
            } else {
                line[x] = 0xFF;
            }
        }

        spi_write_bytes(line, sizeof(line));
    }

    ESP_LOGI(TAG, "Refreshing test pattern...");
    epd_refresh();
}

static void epd_clear(void)
{
    uint8_t line[32];
    memset(line, 0xFF, sizeof(line));

    ESP_LOGI(TAG, "Clearing display...");

    epd_command(CMD_SET_X_COUNTER);
    epd_data(0x00);

    epd_command(CMD_SET_Y_COUNTER);
    epd_data(0x00);
    epd_data(0x00);

    epd_command(CMD_WRITE_RAM);

    for (int y = 0; y < EPD_HEIGHT; y++) {
        spi_write_bytes(line, sizeof(line));
    }

    epd_refresh();
}

static void hardware_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask =
            (1ULL << PIN_DC) |
            (1ULL << PIN_RST),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    gpio_config_t busy_io = {
        .pin_bit_mask = (1ULL << PIN_BUSY),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&busy_io));

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096
    };

    ESP_ERROR_CHECK(spi_bus_initialize(
        SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t dev = {
        .clock_speed_hz = 1 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = PIN_CS,
        .queue_size = 1
    };

    ESP_ERROR_CHECK(spi_bus_add_device(
        SPI2_HOST, &dev, &epd_spi));

    gpio_set_level(PIN_DC, 1);
    gpio_set_level(PIN_RST, 1);
}

void app_main(void)
{
    ESP_LOGI(TAG, "==============================");
    ESP_LOGI(TAG, "  2.13 E-PAPER TRIAL TEST");
    ESP_LOGI(TAG, "  Assumption: SSD1680 250x122");
    ESP_LOGI(TAG, "==============================");

    hardware_init();

    ESP_LOGI(TAG, "GPIO and SPI initialized.");
    ESP_LOGI(TAG, "Initial BUSY = %d",
             gpio_get_level(PIN_BUSY));

    epd_init();

    ESP_LOGI(TAG, "Step 1: Draw black/white pattern.");
    epd_draw_pattern();

    vTaskDelay(pdMS_TO_TICKS(3000));

    ESP_LOGI(TAG, "Step 2: Clear to white.");
    epd_clear();

    ESP_LOGI(TAG, "Test sequence finished.");

    while (1) {
        ESP_LOGI(TAG, "BUSY = %d",
                 gpio_get_level(PIN_BUSY));
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

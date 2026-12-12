
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_err.h"

static const char *TAG = "EPD_TEST";

// ESP32 classic GPIO assignment
#define PIN_EPD_SCK    14
#define PIN_EPD_MOSI   13
#define PIN_EPD_RST    26
#define PIN_EPD_DC     25
#define PIN_EPD_CS     27
#define PIN_EPD_BUSY   34

static spi_device_handle_t epd_spi;

static void epd_gpio_init(void)
{
    gpio_config_t output_conf = {
        .pin_bit_mask =
            (1ULL << PIN_EPD_RST) |
            (1ULL << PIN_EPD_DC),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };

    ESP_ERROR_CHECK(gpio_config(&output_conf));

    gpio_set_level(PIN_EPD_RST, 1);
    gpio_set_level(PIN_EPD_DC, 0);

    gpio_config_t input_conf = {
        .pin_bit_mask = (1ULL << PIN_EPD_BUSY),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };

    ESP_ERROR_CHECK(gpio_config(&input_conf));
}

static void epd_spi_init(void)
{
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_EPD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_EPD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096
    };

    ESP_ERROR_CHECK(
        spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO)
    );

    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = 1 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = PIN_EPD_CS,
        .queue_size = 1
    };

    ESP_ERROR_CHECK(
        spi_bus_add_device(SPI2_HOST, &dev_cfg, &epd_spi)
    );
}

void app_main(void)
{
    ESP_LOGI(TAG, "============================");
    ESP_LOGI(TAG, "   E-PAPER HARDWARE TEST");
    ESP_LOGI(TAG, "============================");

    epd_gpio_init();
    ESP_LOGI(TAG, "GPIO initialization OK");

    epd_spi_init();
    ESP_LOGI(TAG, "SPI initialization OK");

    ESP_LOGI(TAG, "SPI clock: GPIO%d", PIN_EPD_SCK);
    ESP_LOGI(TAG, "SPI MOSI: GPIO%d", PIN_EPD_MOSI);
    ESP_LOGI(TAG, "SPI CS: GPIO%d", PIN_EPD_CS);

    while (1) {
        int busy = gpio_get_level(PIN_EPD_BUSY);

        ESP_LOGI(TAG, "BUSY level: %d", busy);

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

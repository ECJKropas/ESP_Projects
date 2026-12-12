#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_err.h"

#include "epd_il0376f.h"

/* WF0213T1PCZ04 (IL0376F, 104x212 mono) panel bring-up test.
 * Original BUSY pull-up test preserved verbatim in main_busy_pullup_test.c.bak. */

static const char *TAG = "EPD_TEST";

#define EPD_TEST_INTERVAL_MS  30000  /* full refresh cadence, protects the panel */
#define EPD_RETRY_INTERVAL_MS 10000  /* never retry back-to-back */

void app_main(void)
{
    ESP_LOGI(TAG, "WF0213T1PCZ04 / IL0376F e-paper test starting");
    ESP_LOGI(TAG, "Panel 104x212 mono, LUTs from seller sample, BUSY=GPIO%d", EPD_PIN_BUSY);

    ESP_ERROR_CHECK(epd_init());
    vTaskDelay(pdMS_TO_TICKS(500));

    uint32_t round = 0;
    while (1) {
        ++round;
        ESP_LOGI(TAG, "--- full refresh #%lu ---", (unsigned long)round);
        esp_err_t err = epd_show_test_pattern();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "E-paper test failed: %s (BUSY GPIO%d level=%d)",
                     esp_err_to_name(err), EPD_PIN_BUSY, gpio_get_level((gpio_num_t)EPD_PIN_BUSY));
            ESP_LOGE(TAG, "Do not power-cycle rapidly; capture the full serial log.");
            vTaskDelay(pdMS_TO_TICKS(EPD_RETRY_INTERVAL_MS));
            continue;
        }
        ESP_LOGI(TAG, "Test pattern refresh complete.");
        vTaskDelay(pdMS_TO_TICKS(EPD_TEST_INTERVAL_MS));
    }
}

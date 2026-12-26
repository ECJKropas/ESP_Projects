#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_err.h"

#include "epd_il0376f.h"
#include "storage.h"
#include "sd_card_test.h"   /* bench self test only, never on the boot path */

/* WF0213T1PCZ04 (IL0376F, 104x212 mono) panel bring-up test.
 * Original BUSY pull-up test preserved verbatim in main_busy_pullup_test.c.bak.
 *
 * Text demo: the canvas is landscape 212 x 104, so "Hello World" at scale 2 is
 * 11 * (8 * 2) = 176 px wide and 17 * 2 = 34 px high; it is centred on the panel.
 * Glyphs come from main/font.h through the epd_draw_string*() API in
 * epd_il0376f.c. epd_show_test_pattern() is still available and unchanged. */

static const char *TAG = "EPD_TEST";

#define EPD_TEST_INTERVAL_MS  30000  /* full refresh cadence, protects the panel */
#define EPD_RETRY_INTERVAL_MS 10000  /* never retry back-to-back */

/* 0 = production boot path: storage_mount() only.
 * 1 = bench build: run sd_card_selftest() (bit-bang diagnostics) instead. */
#define RUN_SD_STORAGE_SELFTEST 0

#define DEMO_TEXT   "ABCDEFG HIJKLMN"
#define DEMO_SCALE  1

static esp_err_t draw_demo_text(void)
{
    const int text_w = epd_text_width(DEMO_TEXT, DEMO_SCALE);
    const int text_h = epd_text_height(DEMO_TEXT, DEMO_SCALE);
    const int x = (EPD_CANVAS_WIDTH - text_w) / 2;
    const int y = (EPD_CANVAS_HEIGHT - text_h) / 2;

    ESP_LOGI(TAG, "Drawing \"%s\" at x=%d y=%d scale=%d (%dx%d px, canvas %dx%d)",
             DEMO_TEXT, x, y, DEMO_SCALE, text_w, text_h,
             EPD_CANVAS_WIDTH, EPD_CANVAS_HEIGHT);

    /* White background, black glyphs. Drawing only touches RAM. */
    esp_err_t err = epd_canvas_clear(false);
    if (err != ESP_OK) return err;

    err = epd_draw_string(x, y, DEMO_TEXT, DEMO_SCALE, true);
    if (err != ESP_OK) return err;

    /* Full refresh: init + LUTs + image RAM + 0x12, roughly 9 s. */
    return epd_flush();
}

void app_main(void)
{
    ESP_LOGI(TAG, "WF0213T1PCZ04 / IL0376F e-paper test starting");
    ESP_LOGI(TAG, "Panel 104x212 mono, LUTs from seller sample, BUSY=GPIO%d", EPD_PIN_BUSY);

    /* MicroSD: the boot path mounts the storage layer and nothing else. The
     * bring-up self test (bit-bang power-up diagnostics, write/read, mount
     * idempotency) belongs to the bench and must never run here; build with
     * -DRUN_SD_STORAGE_SELFTEST=1 set below for a dedicated bench build.
     * The card sits on SPI3_HOST (GPIO 5/18/19/23) while the panel keeps
     * SPI2_HOST (GPIO 14/13/33), so both can run in one boot. A missing or
     * unreadable card is logged and never blocks the panel demo. */
#if RUN_SD_STORAGE_SELFTEST
    sd_card_report_t sd = {0};
    sd_card_selftest(&sd);
    ESP_LOGI(TAG, "SD summary: bus_ok=%d card_ready=%d mounted=%d write_read=%d files=%d capacity=%llu MiB err=%s",
             (int)sd.bus_ok, (int)sd.card_ready, (int)sd.mounted, (int)sd.write_read_ok,
             sd.file_count, (unsigned long long)sd.capacity_mb, esp_err_to_name(sd.err));
    ESP_LOGI(TAG, "SD detail: mapping=[%s] init=[%s]", sd.bus_note, sd.init_note);
#else
    esp_err_t storage_err = storage_mount();
    if (storage_err == ESP_OK) {
        sdmmc_card_t *card = storage_card();
        ESP_LOGI(TAG, "SD storage ready at %s, %.8s %llu MiB",
                 STORAGE_MOUNT_POINT, card ? card->cid.name : "",
                 (unsigned long long)(card ? card->csd.capacity / (1024ULL * 1024ULL) : 0));
    } else {
        ESP_LOGW(TAG, "SD storage unavailable (%s); the panel demo continues without it",
                 esp_err_to_name(storage_err));
    }
#endif

    ESP_ERROR_CHECK(epd_init());
    vTaskDelay(pdMS_TO_TICKS(500));

    uint32_t round = 0;
    while (1) {
        ++round;
        ESP_LOGI(TAG, "--- text refresh #%lu ---", (unsigned long)round);
        esp_err_t err = draw_demo_text();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "E-paper text refresh failed: %s (BUSY GPIO%d level=%d)",
                     esp_err_to_name(err), EPD_PIN_BUSY, gpio_get_level((gpio_num_t)EPD_PIN_BUSY));
            ESP_LOGE(TAG, "Do not power-cycle rapidly; capture the full serial log.");
            vTaskDelay(pdMS_TO_TICKS(EPD_RETRY_INTERVAL_MS));
            continue;
        }
        ESP_LOGI(TAG, "Text refresh complete.");
        vTaskDelay(pdMS_TO_TICKS(EPD_TEST_INTERVAL_MS));
    }
}

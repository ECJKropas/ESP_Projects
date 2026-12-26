#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_err.h"

#include "epd_il0376f.h"
#include "storage.h"
#include "reader.h"

/* WF0213T1PCZ04 (IL0376F, 104x212 mono) e-book reader.
 *
 * Boot path: mount /sdcard once, open the first .txt under /sdcard/ebook, then
 * show one page every 30 s until the book is exhausted, wrapping around.
 *
 * The bench self test in sd_card_test.c (bit-bang power-up diagnostics, mount
 * idempotency, write/read) is kept for manual invocation and is deliberately
 * NOT called here: the production path owns the SPI3 bus through storage.c and
 * must never run a bit-bang probe against a bus the driver already owns. */

static const char *TAG = "EBOOK";

/* One full refresh costs about 9 s on this panel; 30 s between pages keeps the
 * panel stress-free and is the product cadence. */
#define PAGE_INTERVAL_MS      30000
/* Never re-drive the panel back-to-back after a failure. */
#define RETRY_INTERVAL_MS     10000
/* Slow retry for a missing card / missing book, so a hot-plugged card or a
 * copied file is picked up without a reboot. */
#define SLOW_RETRY_INTERVAL_MS 30000

#define BOOK_DIR  STORAGE_MOUNT_POINT "/ebook"

/* Error / status page: big headline, optional small hint, one full refresh.
 * Returns the first error so the caller can apply the retry back-off. */
static esp_err_t show_status_page(const char *headline, const char *hint)
{
    esp_err_t err = epd_canvas_clear(false);
    if (err != ESP_OK) return err;

    err = epd_draw_string_centered(30, headline, 2, true);
    if (err != ESP_OK) return err;

    if (hint != NULL) {
        err = epd_draw_string_centered(70, hint, 1, true);
        if (err != ESP_OK) return err;
    }

    return epd_flush();
}

/* Show a status page once. On success wait ok_ms; on failure log the BUSY pin
 * and back off RETRY_INTERVAL_MS instead of hammering the panel. */
static void status_then_wait(const char *headline, const char *hint, uint32_t ok_ms)
{
    esp_err_t err = show_status_page(headline, hint);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "status page \"%s\" failed: %s (BUSY GPIO%d level=%d)",
                 headline, esp_err_to_name(err), EPD_PIN_BUSY,
                 gpio_get_level((gpio_num_t)EPD_PIN_BUSY));
        vTaskDelay(pdMS_TO_TICKS(RETRY_INTERVAL_MS));
        return;
    }
    ESP_LOGI(TAG, "status page \"%s\" shown", headline);
    vTaskDelay(pdMS_TO_TICKS(ok_ms));
}

void app_main(void)
{
    ESP_LOGI(TAG, "EBookReader starting: panel %dx%d canvas, BUSY=GPIO%d",
             EPD_CANVAS_WIDTH, EPD_CANVAS_HEIGHT, EPD_PIN_BUSY);

    /* The panel must be up before any error page can be shown. */
    ESP_ERROR_CHECK(epd_init());
    vTaskDelay(pdMS_TO_TICKS(500));

    static reader_t reader;                 /* ~1 KiB of embedded buffers: keep it off the task stack */
    int page = 0;

    for (;;) {
        /* 1. MicroSD: mount once, retry slowly while it is absent. */
        if (!storage_is_mounted()) {
            esp_err_t err = storage_mount();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "storage_mount() failed: %s", esp_err_to_name(err));
                status_then_wait("NO SD", "card, 5V supply, seat", SLOW_RETRY_INTERVAL_MS);
                continue;
            }

            sdmmc_card_t *card = storage_card();
            ESP_LOGI(TAG, "SD mounted at %s: %.8s %llu MiB",
                     STORAGE_MOUNT_POINT, card ? card->cid.name : "",
                     (unsigned long long)(card
                         ? ((uint64_t)card->csd.capacity * card->csd.sector_size) / (1024ULL * 1024ULL)
                         : 0));
        }

        /* 2. Book: open when no pages are loaded. An empty or oversized file
         *    yields a status page and is retried on the slow cadence. */
        if (reader_page_count(&reader) == 0) {
            esp_err_t err = reader_open_dir(&reader, BOOK_DIR);
            if (err == ESP_ERR_NOT_FOUND) {
                ESP_LOGW(TAG, "no .txt in %s", BOOK_DIR);
                status_then_wait("NO BOOK", BOOK_DIR, SLOW_RETRY_INTERVAL_MS);
                continue;
            }
            if (err == ESP_ERR_INVALID_SIZE) {
                /* Derive the hint from the macro so it can never drift. */
                static char limit_hint[24];
                snprintf(limit_hint, sizeof(limit_hint), "limit %d KiB",
                         (int)(READER_MAX_FILE_BYTES / 1024));
                ESP_LOGE(TAG, "book rejected: %s", limit_hint);
                status_then_wait("TOO BIG", limit_hint, SLOW_RETRY_INTERVAL_MS);
                continue;
            }
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "reader_open_dir(%s) failed: %s", BOOK_DIR, esp_err_to_name(err));
                status_then_wait("READ ERROR", esp_err_to_name(err), SLOW_RETRY_INTERVAL_MS);
                continue;
            }
            if (reader_page_count(&reader) == 0) {
                ESP_LOGW(TAG, "%s holds no printable page", reader_book_path(&reader));
                status_then_wait("EMPTY", "book has no text", SLOW_RETRY_INTERVAL_MS);
                continue;
            }

            page = 0;
            ESP_LOGI(TAG, "book %s: %d pages", reader_book_path(&reader),
                     reader_page_count(&reader));
        }

        /* 3. Draw one page, then own the refresh. A failure keeps the same page
         *    and waits RETRY_INTERVAL_MS, so the panel is never driven twice in
         *    a row. */
        int total = reader_page_count(&reader);
        esp_err_t err = reader_render_page(&reader, page);
        if (err == ESP_OK) err = epd_flush();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "page %d/%d failed: %s (BUSY GPIO%d level=%d)",
                     page + 1, total, esp_err_to_name(err), EPD_PIN_BUSY,
                     gpio_get_level((gpio_num_t)EPD_PIN_BUSY));
            vTaskDelay(pdMS_TO_TICKS(RETRY_INTERVAL_MS));
            continue;                       /* same page, no back-to-back flush */
        }

        ESP_LOGI(TAG, "page %d/%d shown (%s)", page + 1, total,
                 reader_page_kind(&reader, page) == READER_PAGE_TITLE ? "title" : "body");
        vTaskDelay(pdMS_TO_TICKS(PAGE_INTERVAL_MS));
        page = (page + 1) % total;
    }
}

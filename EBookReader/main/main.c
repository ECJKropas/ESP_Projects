#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_err.h"

#include "epd_il0376f.h"
#include "input.h"
#include "input_hall.h"
#include "storage.h"
#include "reader.h"

/* WF0213T1PCZ04 (IL0376F, 104x212 mono) e-book reader.
 *
 * Boot path
 *   1. epd_init()      panel first, otherwise not even an error page can be drawn
 *   2. storage_mount() /sdcard; on failure -> "NO SD" page, flush once, retry in 30 s
 *   3. input_init() -> input_register_source(INPUT_SOURCE_HALL, ...) ->
 *      input_hall_start() -> input_start(); the main loop then blocks on the
 *      input queue instead of a 30 s page timer
 *
 * Event -> action map (READING mode, INPUT_TEST_MODE=0)
 *   INPUT_EV_CLICK        next page, (page + 1) % total, wraps after the last page
 *   INPUT_EV_DOUBLE_CLICK previous page, (page - 1 + total) % total
 *   INPUT_EV_LONG_PRESS   log "enter select mode" (placeholder: the book-select
 *                         mode is NOT implemented in this version)
 *   INPUT_EV_PRESS        - (logged as evt=PRESS, edge/去抖 验证用)
 *   INPUT_EV_RELEASE      - (logged as evt=RELEASE)
 *   INPUT_EV_REPEAT       - (hall source does not emit it by default)
 *   INPUT_EV_CW / CCW     - (no rotary source in this build)
 *   queue timeout (30 s)  AUTO_PAGE_FALLBACK=1 -> next page; default 0 -> a debug
 *                         line only, so a bench session is never disturbed
 *
 * Nothing else flips a page: with AUTO_PAGE_FALLBACK=0 a page changes only
 * because a gesture was recognised. A failed refresh keeps the same page and
 * backs off RETRY_INTERVAL_MS, so the panel is never driven twice in a row.
 *
 * The bench self test in sd_card_test.c (bit-bang power-up diagnostics, mount
 * idempotency, write/read) is kept for manual invocation and is deliberately
 * NOT called here: the production path owns the SPI3 bus through storage.c and
 * must never run a bit-bang probe against a bus the driver already owns. */

static const char *TAG = "EBOOK";

/* 1 = event bench: mount + input only, the panel is not refreshed, every event
 *     is printed as "evt=%s" (this is the default state of the bring-up).
 * 0 = full reading flow: open the book, draw a page, and let gestures drive it.
 * Override at build time with -DINPUT_TEST_MODE=0. */
#ifndef INPUT_TEST_MODE
#define INPUT_TEST_MODE         1
#endif

/* Timed auto page turn, kept only as a safety net. Off by default: while the
 * input path is being verified an unexpected automatic page turn would hide a
 * missing event. */
#ifndef AUTO_PAGE_FALLBACK
#define AUTO_PAGE_FALLBACK      0
#endif

/* One full refresh costs about 9 s on this panel; 30 s between pages keeps the
 * panel stress-free and is the product cadence. */
#define PAGE_INTERVAL_MS        30000

#if INPUT_TEST_MODE
/* The test loop must never wake up on its own: it blocks until an event
 * arrives, so PRESS / RELEASE / CLICK appear in the log exactly when they
 * happen and nothing is drawn. */
#define EVENT_WAIT_TICKS        portMAX_DELAY
#else
/* One full refresh costs about 9 s on this panel; 30 s between pages keeps the
 * panel stress-free and is the product cadence. In event-driven mode this value
 * is only the idle timeout that feeds the AUTO_PAGE_FALLBACK net. */
#define EVENT_WAIT_TICKS        pdMS_TO_TICKS(PAGE_INTERVAL_MS)
#endif

/* Never re-drive the panel back-to-back after a failure. */
#define RETRY_INTERVAL_MS       10000
/* Slow retry for a missing card / missing book, so a hot-plugged card or a
 * copied file is picked up without a reboot. */
#define SLOW_RETRY_INTERVAL_MS  30000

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

/* Mount /sdcard, showing the NO SD page and retrying every 30 s until the card
 * answers. Returns only when the card is mounted. */
static void storage_bringup(void)
{
    for (;;) {
        if (storage_is_mounted()) return;

        esp_err_t err = storage_mount();
        if (err == ESP_OK) {
            sdmmc_card_t *card = storage_card();
            ESP_LOGI(TAG, "SD mounted at %s: %.8s %llu MiB",
                     STORAGE_MOUNT_POINT, card ? card->cid.name : "",
                     (unsigned long long)(card
                         ? ((uint64_t)card->csd.capacity * card->csd.sector_size) / (1024ULL * 1024ULL)
                         : 0));
            return;
        }

        ESP_LOGE(TAG, "storage_mount() failed: %s", esp_err_to_name(err));
        status_then_wait("NO SD", "card, 5V supply, seat", SLOW_RETRY_INTERVAL_MS);
    }
}

/* Bring up the input stack: manager, hall source, then start.
 * input_register_source() calls the source's init() (GPIO + ISR + one-shot
 * timer) immediately; input_hall_start() creates the task that turns edges into
 * gestures and posts them through input_post_event(). Both are required: the
 * manager alone only owns the queue. */
static void input_bringup(void)
{
    input_hall_ctx_t *hall_ctx = input_hall_context();   /* single static instance */

    ESP_ERROR_CHECK(input_init());
    ESP_ERROR_CHECK(input_register_source(INPUT_SOURCE_HALL, &input_hall_ops_t, hall_ctx));
    ESP_ERROR_CHECK(input_hall_start());
    ESP_ERROR_CHECK(input_start());

    ESP_LOGI(TAG, "input ready: source \"%s\" slot=%u gpio=%d active_level=%d "
                  "debounce=%d long=%d double=%d ms",
             input_hall_ops_t.name, (unsigned)INPUT_SOURCE_HALL,
             INPUT_HALL_GPIO, INPUT_HALL_ACTIVE_LEVEL,
             INPUT_HALL_DEBOUNCE_MS, INPUT_HALL_LONG_PRESS_MS,
             INPUT_HALL_DOUBLE_CLICK_MS);
}

/* One line per recognised event: "evt=%s" is the exact format the bench
 * checklist greps for. source / value / ts make a wrong gesture identifiable
 * without a scope. */
static void log_event(const input_event_t *ev)
{
    ESP_LOGI(TAG, "evt=%s src=%u value=%ld ts=%lu", input_event_name(ev->type),
             (unsigned)ev->source, (long)ev->value,
             (unsigned long)ev->timestamp_ms);
}

#if INPUT_TEST_MODE
/* Event bench: block on the queue forever, print what arrives, draw nothing. */
static void input_test_loop(void)
{
    for (;;) {
        input_event_t ev;
        esp_err_t err = input_get_event(&ev, EVENT_WAIT_TICKS);
        if (err == ESP_OK) {
            log_event(&ev);
            continue;
        }
        /* Only reachable when the manager is not initialised; sleep so a
         * misconfiguration cannot spin the idle task. */
        ESP_LOGW(TAG, "input_get_event: %s", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#else
static reader_t s_reader;               /* ~1 KiB of embedded buffers: keep it off the task stack */
static int s_page;

/* Draw one page and own the refresh. On failure the caller keeps the current
 * page and the panel backs off RETRY_INTERVAL_MS. */
static esp_err_t draw_page(int page)
{
    int total = reader_page_count(&s_reader);

    esp_err_t err = reader_render_page(&s_reader, page);
    if (err == ESP_OK) err = epd_flush();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "page %d/%d failed: %s (BUSY GPIO%d level=%d)",
                 page + 1, total, esp_err_to_name(err), EPD_PIN_BUSY,
                 gpio_get_level((gpio_num_t)EPD_PIN_BUSY));
        vTaskDelay(pdMS_TO_TICKS(RETRY_INTERVAL_MS));
        return err;
    }

    ESP_LOGI(TAG, "page %d/%d shown (%s)", page + 1, total,
             reader_page_kind(&s_reader, page) == READER_PAGE_TITLE ? "title" : "body");
    return ESP_OK;
}

/* Turn a page. delta > 0 = next, delta < 0 = previous; both wrap. s_page only
 * moves when the new page actually reached the panel. */
static void turn_page(int delta)
{
    int total = reader_page_count(&s_reader);
    if (total <= 0) return;

    int next = (delta >= 0) ? (s_page + 1) % total : (s_page + total - 1) % total;
    if (draw_page(next) == ESP_OK) s_page = next;
}

/* Open the book when no page is loaded. Every failure path keeps the original
 * status page + slow retry, and returns false so the caller retries. */
static bool book_ensure_open(void)
{
    if (reader_page_count(&s_reader) != 0) return true;

    esp_err_t err = reader_open_dir(&s_reader, BOOK_DIR);
    if (err == ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "no .txt in %s", BOOK_DIR);
        status_then_wait("NO BOOK", BOOK_DIR, SLOW_RETRY_INTERVAL_MS);
        return false;
    }
    if (err == ESP_ERR_INVALID_SIZE) {
        /* Derive the hint from the macro so it can never drift. */
        static char limit_hint[24];
        snprintf(limit_hint, sizeof(limit_hint), "limit %d KiB",
                 (int)(READER_MAX_FILE_BYTES / 1024));
        ESP_LOGE(TAG, "book rejected: %s", limit_hint);
        status_then_wait("TOO BIG", limit_hint, SLOW_RETRY_INTERVAL_MS);
        return false;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "reader_open_dir(%s) failed: %s", BOOK_DIR, esp_err_to_name(err));
        status_then_wait("READ ERROR", esp_err_to_name(err), SLOW_RETRY_INTERVAL_MS);
        return false;
    }
    if (reader_page_count(&s_reader) == 0) {
        ESP_LOGW(TAG, "%s holds no printable page", reader_book_path(&s_reader));
        status_then_wait("EMPTY", "book has no text", SLOW_RETRY_INTERVAL_MS);
        return false;
    }

    s_page = 0;
    ESP_LOGI(TAG, "book %s: %d pages", reader_book_path(&s_reader),
             reader_page_count(&s_reader));
    return true;
}

/* Reading loop: gestures drive the pages (see the map at the top of the file). */
static void reader_loop(void)
{
    for (;;) {
        if (!book_ensure_open()) continue;      /* status page already waited */
        draw_page(s_page);

        for (;;) {
            input_event_t ev;
            esp_err_t err = input_get_event(&ev, EVENT_WAIT_TICKS);

            if (err == ESP_OK) {
                log_event(&ev);
                switch (ev.type) {
                case INPUT_EV_CLICK:
                    turn_page(+1);
                    break;
                case INPUT_EV_DOUBLE_CLICK:
                    turn_page(-1);
                    break;
                case INPUT_EV_LONG_PRESS:
                    /* Placeholder: the book-select mode is not implemented. */
                    ESP_LOGI(TAG, "enter select mode");
                    break;
                default:
                    /* PRESS / RELEASE / REPEAT / CW / CCW carry no action. */
                    break;
                }
                continue;
            }

            if (err == ESP_ERR_TIMEOUT) {
#if AUTO_PAGE_FALLBACK
                ESP_LOGD(TAG, "no event in %d ms, auto page fallback", PAGE_INTERVAL_MS);
                turn_page(+1);
#else
                ESP_LOGD(TAG, "no event in %d ms, auto page fallback disabled",
                         PAGE_INTERVAL_MS);
#endif
                continue;
            }

            ESP_LOGW(TAG, "input_get_event: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(RETRY_INTERVAL_MS));
        }
    }
}
#endif /* INPUT_TEST_MODE */

void app_main(void)
{
    ESP_LOGI(TAG, "EBookReader starting: panel %dx%d canvas, BUSY=GPIO%d, "
                  "INPUT_TEST_MODE=%d, AUTO_PAGE_FALLBACK=%d",
             EPD_CANVAS_WIDTH, EPD_CANVAS_HEIGHT, EPD_PIN_BUSY,
             INPUT_TEST_MODE, AUTO_PAGE_FALLBACK);

    /* The panel must be up before any error page can be shown. */
    ESP_ERROR_CHECK(epd_init());
    vTaskDelay(pdMS_TO_TICKS(500));

    storage_bringup();
    input_bringup();

#if INPUT_TEST_MODE
    ESP_LOGW(TAG, "INPUT_TEST_MODE=1: events only, the panel is not refreshed");
    input_test_loop();
#else
    reader_loop();
#endif
}

/* MicroSD (SDSPI) bring-up self test.
 *
 * Pins come from docs/pin.toml [MicroSDReader]: CS=GPIO5, SCK=GPIO18,
 * MOSI=GPIO19, MISO=GPIO23 (ESP32 VSPI default set), so the card runs on
 * SPI3_HOST and does not touch the e-paper bus on SPI2_HOST. */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    bool mounted;          /* Filesystem mount succeeded */
    bool write_read_ok;    /* Write + read-back comparison succeeded */
    int file_count;        /* Entries found in the root directory, -1 = unreadable */
    uint32_t capacity_mb;  /* Card capacity in MiB, 0 = unknown */
    esp_err_t err;         /* First error encountered, ESP_OK when everything passed */
} sd_card_report_t;

/* Mount the card, print card info, list the root directory, run a write/read
 * check, then unmount and release the SPI bus. Never formats the card.
 * `out` may be NULL. Returns the first error, ESP_OK on full success. */
esp_err_t sd_card_selftest(sd_card_report_t *out);

/* MicroSD (SDSPI) bring-up self test.
 *
 * Pins come from docs/pin.toml [MicroSDReader]: CS=GPIO5, SCK=GPIO18,
 * MOSI=GPIO19, MISO=GPIO23. The probe shows this harness actually runs
 * MOSI=GPIO23 / MISO=GPIO19 (the VSPI assignment), so both mappings are tried
 * and the one that answers CMD0 is used.
 *
 * Sequence: bare-bit-bang CMD0 probe -> bare-bit-bang CMD0/CMD8/ACMD41 power-up
 * -> SPI/SDSPI mount -> write/read check. A failure therefore points at either
 * the wire/supply (bit-bang never reaches READY) or the driver layer
 * (bit-bang reaches READY, SDSPI does not). */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    bool mounted;          /* Filesystem mount succeeded */
    bool write_read_ok;    /* Write + read-back comparison succeeded */
    int file_count;        /* Entries found in the root directory, -1 = unreadable */
    uint32_t capacity_mb;  /* Card capacity in MiB, 0 = unknown */
    bool bus_ok;           /* Bare-bus CMD0 probe got a valid R1 */
    bool card_ready;       /* Bit-bang ACMD41 reached the ready state */
    char bus_note[48];     /* Which pin mapping answered, for the summary line */
    char init_note[48];    /* How the bit-bang power-up ended */
    esp_err_t err;         /* First error encountered, ESP_OK when everything passed */
} sd_card_report_t;

/* Probe the bus, power the card up over bit-bang, mount it, print card info,
 * list the root directory, run a write/read check, then unmount and release the
 * SPI bus. Never formats the card, and never attempts a mount when the probe
 * fails, so the log stays readable. `out` may be NULL. Returns the first
 * error, ESP_OK on full success. */
esp_err_t sd_card_selftest(sd_card_report_t *out);

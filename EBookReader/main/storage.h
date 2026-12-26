/* Persistent MicroSD storage layer (SDSPI on SPI3_HOST).
 *
 * One owner for the card and the bus: whoever needs the filesystem calls
 * storage_mount() once and uses STORAGE_MOUNT_POINT; the module keeps the
 * sdmmc_card_t and the SPI3 bus alive until storage_unmount().
 *
 * Pins come from docs/pin.toml [MicroSDReader]. The e-paper panel keeps
 * SPI2_HOST (GPIO 14/13/33/26/25/32), so this module never touches the EPD bus
 * and never configures an EPD pin.
 *
 * Two hardware invariants are baked in and must not be "optimised" away:
 *   - the card holder is an AMS1117 module and needs 5V / VIN in. On 3V3 the
 *     regulator has no headroom, the supply sags on the power-up current peak,
 *     the card resets itself and ACMD41 never leaves idle.
 *   - the bus must be initialised with DMA (SPI_DMA_CH_AUTO). Without DMA the
 *     bus max_transfer_sz is capped at SOC_SPI_MAXIMUM_BUFFER_SIZE (64 bytes on
 *     ESP32), so the 514-byte CMD17 sector transaction is rejected with
 *     ESP_ERR_INVALID_ARG (0x102) and the mount fails.
 *
 * No bit-bang probe, no raw command path, no formatting: a mounted-but-unclean
 * card is reported as an error, never repaired.
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "sdmmc_cmd.h"

#define STORAGE_MOUNT_POINT  "/sdcard"

/* From docs/pin.toml [MicroSDReader]. */
#define STORAGE_PIN_CS   5
#define STORAGE_PIN_SCK  18
#define STORAGE_PIN_MOSI 23
#define STORAGE_PIN_MISO 19

/* Data-phase ceiling after the card reaches READY. Identification is always
 * clocked at SDMMC_FREQ_PROBING (400 kHz) inside the driver, so a value at or
 * below 400 kHz does not change the recognition clock at all; it only keeps the
 * post-READY clock at the rate this harness has been proven at. Raising it is a
 * separate step with its own bench test. */
#define STORAGE_MAX_FREQ_KHZ 50

/* Mount /sdcard and keep the card + SPI3 bus alive.
 * Idempotent: a second call while mounted logs and returns ESP_OK.
 * Returns the first error encountered, ESP_OK on success. Never formats. */
esp_err_t storage_mount(void);

/* Unmount the VFS and release the SPI3 bus. Safe when nothing is mounted. */
void storage_unmount(void);

bool storage_is_mounted(void);

/* Mounted card handle, NULL when not mounted. */
sdmmc_card_t *storage_card(void);

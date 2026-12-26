/* Persistent MicroSD storage layer. See storage.h for the hardware invariants
 * (5V/VIN holder, DMA-required bus) and the ownership rules. */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/sdspi_host.h"

#include "storage.h"

static const char *TAG = "storage";

#define STORAGE_SPI_HOST      SPI3_HOST
#define STORAGE_MAX_TRANSFER  4000
#define STORAGE_MAX_FILES     5
#define STORAGE_ALLOC_UNIT    (16 * 1024)

static sdmmc_card_t *s_card = NULL;
static bool s_bus_up = false;
static bool s_mounted = false;

/* Release SPI3 if we own it. Idempotent. */
static esp_err_t release_bus(void)
{
    if (!s_bus_up) return ESP_OK;

    esp_err_t err = spi_bus_free(STORAGE_SPI_HOST);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_free(SPI3_HOST) failed: %s", esp_err_to_name(err));
        return err;
    }
    s_bus_up = false;
    return ESP_OK;
}

/* Reproduce the known-good idle state before the SPI matrix takes the pins:
 * CS high, SCK low, MOSI high, MISO input with pull-up. Relying on reset-time
 * GPIO defaults makes the power-up clock sequence fragile. */
static void prepare_pins(void)
{
    gpio_reset_pin(STORAGE_PIN_CS);
    gpio_reset_pin(STORAGE_PIN_SCK);
    gpio_reset_pin(STORAGE_PIN_MOSI);
    gpio_reset_pin(STORAGE_PIN_MISO);

    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << STORAGE_PIN_CS) | (1ULL << STORAGE_PIN_SCK) |
                        (1ULL << STORAGE_PIN_MOSI),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&out_cfg);

    gpio_config_t in_cfg = {
        .pin_bit_mask = 1ULL << STORAGE_PIN_MISO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&in_cfg);

    gpio_set_level(STORAGE_PIN_CS, 1);
    gpio_set_level(STORAGE_PIN_SCK, 0);
    gpio_set_level(STORAGE_PIN_MOSI, 1);
    vTaskDelay(pdMS_TO_TICKS(5));
}

esp_err_t storage_mount(void)
{
    if (s_mounted) {
        ESP_LOGI(TAG, "storage mounted (already mounted at %s), nothing to do", STORAGE_MOUNT_POINT);
        return ESP_OK;
    }

    /* A previous attempt can leave the bus initialised after a failed mount.
     * If it cannot be released, the SPI matrix is stuck: say so instead of
     * piling a second spi_bus_initialize() on top of it. */
    if (s_bus_up) {
        ESP_LOGW(TAG, "storage: releasing the SPI3 bus left over from a previous attempt");
        esp_err_t rel = release_bus();
        if (rel != ESP_OK) {
            ESP_LOGE(TAG, "storage: SPI3 is still owned by the failed attempt (%s); reboot required",
                     esp_err_to_name(rel));
            return rel;
        }
    }

    prepare_pins();

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = STORAGE_PIN_MOSI,
        .miso_io_num = STORAGE_PIN_MISO,
        .sclk_io_num = STORAGE_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = STORAGE_MAX_TRANSFER,
    };

    /* DMA is mandatory here: without it max_transfer_sz is capped at 64 bytes
     * and the 512-byte sector read fails with 0x102 inside the mount. */
    esp_err_t err = spi_bus_initialize(STORAGE_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize(SPI3_HOST, DMA auto) failed: %s", esp_err_to_name(err));
        return err;
    }
    s_bus_up = true;

    /* Keep every SD signal biased high while idle, matching the electrical
     * state the card was validated at; the SDSPI driver only configures CS. */
    gpio_pullup_en(STORAGE_PIN_CS);
    gpio_pullup_en(STORAGE_PIN_SCK);
    gpio_pullup_en(STORAGE_PIN_MOSI);
    gpio_pullup_en(STORAGE_PIN_MISO);

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = STORAGE_SPI_HOST;
    host.max_freq_khz = STORAGE_MAX_FREQ_KHZ;

    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.host_id = STORAGE_SPI_HOST;
    slot_cfg.gpio_cs = STORAGE_PIN_CS;
    /* The card is released high at idle; skip the extra busy-poll transaction
     * before each command. Verified on this harness. */
    slot_cfg.wait_for_miso = -1;

    esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,  /* never touch user data */
        .max_files = STORAGE_MAX_FILES,
        .allocation_unit_size = STORAGE_ALLOC_UNIT,
    };

    sdmmc_card_t *card = NULL;
    ESP_LOGI(TAG, "mounting %s on SPI3_HOST (CS=GPIO%d SCK=GPIO%d MOSI=GPIO%d MISO=GPIO%d, DMA auto)",
             STORAGE_MOUNT_POINT, STORAGE_PIN_CS, STORAGE_PIN_SCK,
             STORAGE_PIN_MOSI, STORAGE_PIN_MISO);

    err = esp_vfs_fat_sdspi_mount(STORAGE_MOUNT_POINT, &host, &slot_cfg, &mount_cfg, &card);
    if (err != ESP_OK) {
        if (err == ESP_FAIL) {
            ESP_LOGE(TAG, "mount failed (%s): the card is not FAT/FAT32 or has no partition "
                          "table; exFAT/NTFS are unsupported and the card was NOT formatted",
                     esp_err_to_name(err));
        } else {
            ESP_LOGE(TAG, "mount failed (%s): card init did not complete; check the holder "
                          "supply (5V/VIN required) before suspecting the driver",
                     esp_err_to_name(err));
        }
        release_bus();
        return err;
    }

    s_card = card;
    s_mounted = true;

    ESP_LOGI(TAG, "storage mounted at %s: %.8s, %llu MiB",
             STORAGE_MOUNT_POINT, card->cid.name,
             (unsigned long long)((uint64_t)card->csd.capacity * card->csd.sector_size
                                  / (1024ULL * 1024ULL)));
    return ESP_OK;
}

void storage_unmount(void)
{
    if (!s_mounted) {
        if (s_bus_up) {
            ESP_LOGW(TAG, "storage unmount called with nothing mounted; releasing the SPI3 bus");
            release_bus();
        } else {
            ESP_LOGD(TAG, "storage unmount called while not mounted");
        }
        return;
    }

    esp_err_t err = esp_vfs_fat_sdcard_unmount(STORAGE_MOUNT_POINT, s_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_vfs_fat_sdcard_unmount failed: %s", esp_err_to_name(err));
    }

    /* esp_vfs_fat_sdcard_unmount() frees the card structure. */
    s_card = NULL;
    s_mounted = false;
    release_bus();
    ESP_LOGI(TAG, "storage unmounted from %s", STORAGE_MOUNT_POINT);
}

bool storage_is_mounted(void)
{
    return s_mounted;
}

sdmmc_card_t *storage_card(void)
{
    return s_mounted ? s_card : NULL;
}

#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <dirent.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sd_card_test.h"

#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/sdspi_host.h"
#include "sdmmc_cmd.h"

static const char *TAG = "SD_TEST";

/* Wiring from docs/pin.toml [MicroSDReader]: CS=5, SCK=18, MOSI=19, MISO=23.
 * These are the ESP32 VSPI default pins, so the card gets SPI3_HOST while the
 * e-paper panel keeps SPI2_HOST (SCK=14 MOSI=13). A SPI host can only carry one
 * pin set, so the two devices must never share a host. */
#define SD_PIN_CS    5
#define SD_PIN_SCK   18
#define SD_PIN_MOSI  19
#define SD_PIN_MISO  23

#define SD_SPI_HOST       SPI3_HOST
#define SD_MOUNT_POINT    "/sdcard"
#define SD_TEST_FILE      SD_MOUNT_POINT "/sd_test.txt"
#define SD_TEST_LINE      "ESP32 SD card write/read test OK\n"
#define SD_MAX_FREQ_KHZ   400   /* 400 kHz: SD SPI identification speed */

/* Raw SPI probe: bypasses the SD protocol stack so wiring faults can be told
 * apart from driver faults. Drives CMD0 (GO_IDLE_STATE) by hand and dumps what
 * comes back on MISO.
 *   0x01 anywhere -> card answered, SPI path is alive
 *   0xFF only     -> MISO never driven: card unpowered, CS not reaching the
 *                    card, MISO open, or MISO/MOSI swapped
 *   0x00 only     -> MISO stuck low: short to GND or a driven pin on MISO */
static void raw_bus_probe(void)
{
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = SD_PIN_MOSI,
        .miso_io_num = SD_PIN_MISO,
        .sclk_io_num = SD_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4000,
    };
    esp_err_t err = spi_bus_initialize(SD_SPI_HOST, &bus_cfg, SPI_DMA_DISABLED);
    bool bus_owned = (err == ESP_OK);
    if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "[probe] SPI bus already initialized, reusing it");
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "[probe] bus init failed: %s", esp_err_to_name(err));
        return;
    }

    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = 400 * 1000,
        .mode = 0,
        .spics_io_num = -1,  /* CS driven by hand below */
        .queue_size = 1,
    };
    spi_device_handle_t dev = NULL;
    err = spi_bus_add_device(SD_SPI_HOST, &dev_cfg, &dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "[probe] add device failed: %s", esp_err_to_name(err));
        if (bus_owned) spi_bus_free(SD_SPI_HOST);
        return;
    }

    gpio_config_t cs_cfg = {
        .pin_bit_mask = (1ULL << SD_PIN_CS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cs_cfg);
    gpio_set_level(SD_PIN_CS, 1);  /* idle: card deselected */
    vTaskDelay(pdMS_TO_TICKS(10));

    ESP_LOGI(TAG, "[probe] idle: CS=GPIO%d level=%d, MISO=GPIO%d level=%d",
             SD_PIN_CS, gpio_get_level(SD_PIN_CS),
             SD_PIN_MISO, gpio_get_level(SD_PIN_MISO));

    uint8_t eighty[10] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                          0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

    gpio_set_level(SD_PIN_CS, 0);

    /* 80 clocks with CS low: puts the card into native SPI mode. */
    spi_transaction_t t = {
        .length = sizeof(eighty) * 8,
        .tx_buffer = eighty,
    };
    spi_device_polling_transmit(dev, &t);

    const uint8_t cmd0[6] = {0x40, 0x00, 0x00, 0x00, 0x00, 0x95};
    spi_transaction_t ct = {
        .length = sizeof(cmd0) * 8,
        .tx_buffer = cmd0,
    };
    spi_device_polling_transmit(dev, &ct);

    /* Poll MISO byte by byte: R1 arrives within 1..8 bytes of 0xFF. Keeping
     * each transfer inside the 4-byte DATA register sidesteps DMA alignment. */
    uint8_t r1[8] = {0};
    int got = 0;
    for (int i = 0; i < (int)sizeof(r1); ++i) {
        spi_transaction_t rxt = {
            .flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA,
            .length = 8,
            .tx_data = {0xFF, 0xFF, 0xFF, 0xFF},
        };
        spi_device_polling_transmit(dev, &rxt);
        r1[i] = rxt.rx_data[0];
        got = i + 1;
        if (r1[i] != 0xFF) break;
    }

    gpio_set_level(SD_PIN_CS, 1);

    ESP_LOGI(TAG, "[probe] CMD0 response (%d byte(s) read):", got);
    ESP_LOG_BUFFER_HEX(TAG, r1, got);

    bool answered = false;
    for (int i = 0; i < (int)sizeof(r1); ++i) {
        if (r1[i] != 0xFF) {
            answered = true;
            break;
        }
    }
    if (answered) {
        ESP_LOGW(TAG, "[probe] Card drove MISO: wiring is probably fine, suspect clock/supply/timing.");
    } else {
        ESP_LOGE(TAG, "[probe] MISO stayed 0xFF: card never drove the bus. Check 3V3 and GND on the module, that MISO is really GPIO%d, that CS is really GPIO%d, and that the card is seated.",
                 SD_PIN_MISO, SD_PIN_CS);
    }

    spi_bus_remove_device(dev);
    if (bus_owned) spi_bus_free(SD_SPI_HOST);
}

static int list_root_dir(void)
{
    DIR *dir = opendir(SD_MOUNT_POINT);
    if (dir == NULL) {
        ESP_LOGW(TAG, "Cannot list %s (opendir failed)", SD_MOUNT_POINT);
        return -1;
    }

    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        ESP_LOGI(TAG, "  /sdcard/%s", ent->d_name);
        ++count;
    }
    closedir(dir);
    ESP_LOGI(TAG, "Root directory entries: %d", count);
    return count;
}

static esp_err_t write_read_check(void)
{
    FILE *f = fopen(SD_TEST_FILE, "w");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open %s for writing", SD_TEST_FILE);
        return ESP_FAIL;
    }
    fputs(SD_TEST_LINE, f);
    fclose(f);
    ESP_LOGI(TAG, "Wrote %s", SD_TEST_FILE);

    char line[64] = {0};
    f = fopen(SD_TEST_FILE, "r");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open %s for reading", SD_TEST_FILE);
        return ESP_FAIL;
    }
    bool got_line = (fgets(line, sizeof(line), f) != NULL);
    fclose(f);

    if (!got_line) {
        ESP_LOGE(TAG, "Read back nothing from %s", SD_TEST_FILE);
        return ESP_FAIL;
    }
    if (strcmp(line, SD_TEST_LINE) != 0) {
        ESP_LOGE(TAG, "Read-back mismatch: \"%s\"", line);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Read back OK: %s", line);

    remove(SD_TEST_FILE);
    return ESP_OK;
}

esp_err_t sd_card_selftest(sd_card_report_t *out)
{
    sd_card_report_t report = {
        .mounted = false,
        .write_read_ok = false,
        .file_count = -1,
        .capacity_mb = 0,
        .err = ESP_OK,
    };
    sdmmc_card_t *card = NULL;
    bool bus_up = false;
    esp_err_t ret;

    ESP_LOGI(TAG, "Mounting card: CS=GPIO%d SCK=GPIO%d MOSI=GPIO%d MISO=GPIO%d, SPI3 @ %d kHz",
             SD_PIN_CS, SD_PIN_SCK, SD_PIN_MOSI, SD_PIN_MISO, SD_MAX_FREQ_KHZ);

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_SPI_HOST;
    host.max_freq_khz = SD_MAX_FREQ_KHZ;

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = SD_PIN_MOSI,
        .miso_io_num = SD_PIN_MISO,
        .sclk_io_num = SD_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4000,
    };
    ret = spi_bus_initialize(SD_SPI_HOST, &bus_cfg, SDSPI_DEFAULT_DMA);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(ret));
        goto finish;
    }
    bus_up = true;

    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.host_id = SD_SPI_HOST;
    slot_cfg.gpio_cs = SD_PIN_CS;

    esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,  /* never touch user data */
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };

    ret = esp_vfs_fat_sdspi_mount(SD_MOUNT_POINT, &host, &slot_cfg, &mount_cfg, &card);
    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            ESP_LOGE(TAG, "Mount failed (%s): card is not FAT/FAT32, or has no partition table. exFAT/NTFS are unsupported.",
                     esp_err_to_name(ret));
        } else if (ret == ESP_ERR_TIMEOUT) {
            ESP_LOGE(TAG, "Mount timed out (%s): no response on CMD0/CMD8. Check 3V3/GND, MISO wiring and pull-up, MOSI/SCK swap.",
                     esp_err_to_name(ret));
        } else {
            ESP_LOGE(TAG, "Card init failed (%s): check 3V3/GND, wiring of CS/SCK/MOSI/MISO, and card insertion.",
                     esp_err_to_name(ret));
        }
        goto finish;
    }

    report.mounted = true;
    ESP_LOGI(TAG, "Filesystem mounted at %s", SD_MOUNT_POINT);
    sdmmc_card_print_info(stdout, card);
    ESP_LOGI(TAG, "Card name: %.8s, capacity: %llu MiB",
             card->cid.name, (unsigned long long)(card->csd.capacity / (1024ULL * 1024ULL)));
    report.capacity_mb = (uint32_t)(card->csd.capacity / (1024ULL * 1024ULL));
    report.file_count = list_root_dir();

    ret = write_read_check();
    if (ret != ESP_OK) goto unmount;
    report.write_read_ok = true;

unmount:
    esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, card);
    ESP_LOGI(TAG, "Card unmounted");

finish:
    if (bus_up) spi_bus_free(SD_SPI_HOST);
    /* Keep the first error for the caller. */
    if (ret != ESP_OK && report.err == ESP_OK) report.err = ret;

    /* Never mounted: run the bare-SPI probe once so a wiring fault is visible
     * in the log instead of being reported as a generic timeout. */
    if (!report.mounted) raw_bus_probe();

    if (report.err == ESP_OK) {
        ESP_LOGI(TAG, "SD self test PASSED: %llu MiB, %d root entries, write/read OK",
                 (unsigned long long)report.capacity_mb, report.file_count);
    } else {
        ESP_LOGE(TAG, "SD self test FAILED: %s", esp_err_to_name(report.err));
    }

    if (out) *out = report;
    return report.err;
}

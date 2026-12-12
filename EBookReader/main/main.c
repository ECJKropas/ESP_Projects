#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"

static const char *TAG = "SD_TEST";

// ======================= 根据实际接线修改这 4 个引脚 =======================
#define PIN_NUM_MISO  19
#define PIN_NUM_MOSI  23
#define PIN_NUM_CLK   18
#define PIN_NUM_CS     5
// ==========================================================================

#define MOUNT_POINT   "/sdcard"
#define TEST_FILE     MOUNT_POINT "/test.txt"

void app_main(void)
{
    esp_err_t ret;

    // ---------- 1. 定义 SDSPI host（默认使用 SPI2_HOST） ----------
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.max_freq_khz = 4000; // 先将频率降至 4MHz 进行测试

    // ---------- 2. 初始化 SPI 总线 ----------
    spi_bus_config_t bus_cfg = {
        .mosi_io_num     = PIN_NUM_MOSI,
        .miso_io_num     = PIN_NUM_MISO,
        .sclk_io_num     = PIN_NUM_CLK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 4000,
    };
    ret = spi_bus_initialize(host.slot, &bus_cfg, SDSPI_DEFAULT_DMA);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(ret));
        return;
    }
    ESP_LOGI(TAG, "SPI bus initialized");

    // ---------- 3. 配置 SDSPI 设备（CS 引脚） ----------
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = PIN_NUM_CS;
    slot_config.host_id = host.slot;

    // ---------- 4. 挂载配置 ----------
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,   // 挂载失败不格式化，保护卡内数据
        .max_files              = 5,
        .allocation_unit_size   = 16 * 1024,
    };

    sdmmc_card_t *card;
    ESP_LOGI(TAG, "Mounting filesystem...");

    // ---------- 5. 挂载 FAT 文件系统（★ 5 个参数） ----------
    ret = esp_vfs_fat_sdspi_mount(MOUNT_POINT,
                                  &host,
                                  &slot_config,
                                  &mount_config,
                                  &card);
    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            ESP_LOGE(TAG, "Mount failed. Card may not be FAT32. "
                          "ESP-IDF only supports FAT32, not exFAT.");
        } else {
            ESP_LOGE(TAG, "Card init failed (%s). Check wiring and pull-up resistors.",
                     esp_err_to_name(ret));
        }
        spi_bus_free(host.slot);
        return;
    }
    ESP_LOGI(TAG, "Filesystem mounted");

    // ---------- 6. 打印卡片信息 ----------
    sdmmc_card_print_info(stdout, card);

    // ---------- 7. 写入测试文件 ----------
    ESP_LOGI(TAG, "Writing to %s", TEST_FILE);
    FILE *f = fopen(TEST_FILE, "w");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for writing");
        goto unmount;
    }
    fprintf(f, "ESP32 SD card test OK\n");
    fclose(f);
    ESP_LOGI(TAG, "File written");

    // ---------- 8. 读回测试文件 ----------
    ESP_LOGI(TAG, "Reading from %s", TEST_FILE);
    f = fopen(TEST_FILE, "r");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for reading");
        goto unmount;
    }
    char line[64];
    if (fgets(line, sizeof(line), f) != NULL) {
        ESP_LOGI(TAG, "Read: %s", line);
    }
    fclose(f);

    // ---------- 9. 卸载并释放总线 ----------
unmount:
    esp_vfs_fat_sdcard_unmount(MOUNT_POINT, card);
    ESP_LOGI(TAG, "Card unmounted");
    spi_bus_free(host.slot);

    ESP_LOGI(TAG, "Test finished successfully");
}
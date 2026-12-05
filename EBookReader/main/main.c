
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_err.h"

#include "driver/spi_master.h"
#include "driver/sdspi_host.h"
#include "esp_vfs_fat.h"
#include "driver/gpio.h"
#include "sdmmc_cmd.h"

#define MOUNT_POINT "/sdcard"

// 引脚定义以 docs/pin.toml 为准
#define PIN_MOSI 23
#define PIN_MISO 19
#define PIN_CLK  18
#define PIN_CS   5

static const char *TAG = "SD_TEST";

void app_main(void)
{
    //vTaskDelay(pdMS_TO_TICKS(100))
    esp_err_t ret;

    gpio_config_t cs_conf = {
        .pin_bit_mask = (1ULL << PIN_CS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,   // 假设外部已有上拉，避免内部上拉与外部电路冲突
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cs_conf);
    gpio_set_level(PIN_CS, 1); // 强制拉高
    vTaskDelay(pdMS_TO_TICKS(10)); // 短暂延时，确保电平稳定

    // 1. 配置 SPI 总线
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_MOSI,
        .miso_io_num = PIN_MISO,
        .sclk_io_num = PIN_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4000,
    };

    // 2. 初始化 SPI 主机
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;

    // 先用较低频率，方便排查接线问题
    host.max_freq_khz = 4000;

    ret = spi_bus_initialize(
        host.slot,
        &bus_cfg,
        SDSPI_DEFAULT_DMA
    );


    ESP_ERROR_CHECK(ret);

    // 3. 配置 SD 卡的 CS 引脚
    sdspi_device_config_t slot_config =
        SDSPI_DEVICE_CONFIG_DEFAULT();

    slot_config.gpio_cs = PIN_CS;
    slot_config.host_id = host.slot;
    // 必须显式声明不使用 CD / WP / INT 引脚
    slot_config.gpio_cd  = SDSPI_SLOT_NO_CD;   // 或 GPIO_NUM_NC
    slot_config.gpio_wp  = GPIO_NUM_NC;
    slot_config.gpio_int = GPIO_NUM_NC;        // 部分 IDF 版本中该字段名为 gpio_int

    // 4. 配置 FAT 文件系统
    esp_vfs_fat_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };

    sdmmc_card_t *card;

    // 5. 挂载 SD 卡
    ESP_LOGI(TAG, "Mounting SD card...");

    ret = esp_vfs_fat_sdspi_mount(
        MOUNT_POINT,
        &host,
        &slot_config,
        &mount_config,
        &card
    );

    vTaskDelay(pdMS_TO_TICKS(3000)); 


    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD card mount failed: %s",
                 esp_err_to_name(ret));

        spi_bus_free(host.slot);
        return;
    }

    ESP_LOGI(TAG, "SD card mounted!");

    // 打印 SD 卡信息
    sdmmc_card_print_info(stdout, card);

    // 6. 写入文件
    const char *path = MOUNT_POINT "/test.txt";

    FILE *f = fopen(path, "w");

    if (f == NULL) {
        ESP_LOGE(TAG, "Cannot open file for writing");
        goto cleanup;
    }

    fprintf(f, "Hello ESP32!\n");
    fprintf(f, "This is my first e-book reader.\n");
    fprintf(f, "SD card read/write test successful!\n");

    fclose(f);

    ESP_LOGI(TAG, "File written successfully");

    // 7. 读取文件
    f = fopen(path, "r");

    if (f == NULL) {
        ESP_LOGE(TAG, "Cannot open file for reading");
        goto cleanup;
    }

    char buffer[256] = {0};

    size_t bytes_read = fread(
        buffer,
        1,
        sizeof(buffer) - 1,
        f
    );

    fclose(f);

    buffer[bytes_read] = '\0';

    ESP_LOGI(TAG, "Read from SD card:\n%s", buffer);

    ESP_LOGI(TAG, "SD card test completed!");

cleanup:
    // 测试结束后卸载文件系统
    esp_vfs_fat_sdcard_unmount(MOUNT_POINT, card);
    spi_bus_free(host.slot);
}

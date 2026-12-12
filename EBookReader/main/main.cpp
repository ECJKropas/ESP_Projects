#include "SparkFun_SSD168x_Library.h"
#include "driver/spi_master.h"
#include "esp_log.h"

static const char *TAG = "EPD_VERIFY";

// 使用 Custom 类来适配 250x122 的屏幕
static SSD1680SPICustom myDisplay;

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "=== SparkFun SSD168x 硬件验证开始 ===");

    // --- 1. 配置 SPI 总线 ---
    spi_bus_config_t busConfig = {};
    busConfig.sclk_io_num = 14;   // SCK
    busConfig.mosi_io_num = 13;   // MOSI / SDA
    busConfig.miso_io_num = -1;
    busConfig.quadwp_io_num = -1;
    busConfig.quadhd_io_num = -1;
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &busConfig, SPI_DMA_CH_AUTO));
    ESP_LOGI(TAG, "SPI 总线初始化完成");

    // --- 2. 设置自定义尺寸 (必须在 begin 之前调用) ---
    myDisplay.setDisplayWidth(200);
    myDisplay.setDisplayHeight(200);
    ESP_LOGI(TAG, "尺寸设置为 250 x 122");

    // --- 3. 初始化显示屏 ---
    // begin(SPI_HOST, CS, DC, RST, BUSY)
    // 你的 BUSY 是 GPIO34，该库期望 BUSY 为高时表示忙碌，与此前判断一致
    if (myDisplay.begin(SPI2_HOST, GPIO_NUM_27, GPIO_NUM_25, GPIO_NUM_26, GPIO_NUM_34) == false) {
        ESP_LOGE(TAG, "!!! myDisplay.begin() 返回失败 !!!");
        ESP_LOGE(TAG, "请检查接线、供电或 BUSY 引脚电平。");
        vTaskDelay(portMAX_DELAY);
    }
    ESP_LOGI(TAG, "myDisplay.begin() 返回成功，硬件握手通过");

        // --- 4. 绘图并刷新 ---
    myDisplay.erase(); // 正确的清屏方法

    // 画一个黑色矩形边框 (x0, y0, width, height, color)
    // 注意参数是宽度和高度，而不是右下角的坐标
    myDisplay.rectangle(10, 10, 220, 90); 

    // 写入文字（如果字体支持）
    myDisplay.text(30, 30, "Hardware Test OK!");
    
    ESP_LOGI(TAG, "正在刷新屏幕...");
    myDisplay.display();
    ESP_LOGI(TAG, "刷新指令已发出。如果屏幕仍无变化，请检查供电和面板排线。");

    // 进入深度睡眠以保持画面并降低功耗
    myDisplay.deepSleep();
    ESP_LOGI(TAG, "屏幕已进入深度睡眠。验证结束。");

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
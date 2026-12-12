#include "epaper_driver.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// 根据 menuconfig 中选中的 2.13 寸自动定义 EPD_W 和 EPD_H
static uint8_t image_buffer[EPD_W * EPD_H / 8];

void app_main(void)
{
    // 1. 硬件初始化（SPI + GPIO）
    EPD_GPIOInit();
    EPD_Init();

    // 2. 先全屏清白，建立干净的基线
    EPD_Clear();

    // 3. 准备绘图缓冲区（白底）
    Paint_NewImage(image_buffer, EPD_W, EPD_H, ROTATE_0, WHITE);
    Paint_SelectImage(image_buffer);
    Paint_Clear(WHITE);

    // 4. 绘制测试内容
    EPD_ShowString(10, 10, "ESP-IDF EPD Test", 16, BLACK);
    EPD_ShowString(10, 35, "2.13 inch 250x122", 12, BLACK);
    EPD_ShowNum(10, 60, 2026, 4, 16, BLACK);
    EPD_DrawRectangle(10, 85, 200, 105, BLACK, 0);   // 空心矩形
    EPD_DrawRectangle(220, 10, 240, 30, BLACK, 1);   // 实心矩形（标记位）

    // 5. 将缓冲区数据刷到屏幕（全屏刷新）
    EPD_Display(image_buffer);

    // 6. 刷新完成后让屏幕进入休眠，保住画面并降低功耗
    vTaskDelay(pdMS_TO_TICKS(1000));
    EPD_Sleep();

    // 测试结束，保持休眠
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
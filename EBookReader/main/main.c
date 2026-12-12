#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_log.h"

static const char *TAG = "EPD";

// ----- 引脚定义 (来自 pin.toml) -----
#define PIN_SCK   14
#define PIN_MOSI  13
#define PIN_CS    27
#define PIN_DC    25
#define PIN_RST   26
#define PIN_BUSY  34

// ----- 屏幕参数 (2.13寸 250x122 单色) -----
#define EPD_WIDTH   250
#define EPD_HEIGHT  122
#define EPD_BUF_SIZE ((EPD_WIDTH * EPD_HEIGHT) / 8) // 3812 字节

// ----- SSD1680 命令 -----
#define CMD_SW_RESET        0x12
#define CMD_DRIVER_CONTROL  0x01
#define CMD_DATA_MODE       0x11
#define CMD_SET_RAM_X       0x44
#define CMD_SET_RAM_Y       0x45
#define CMD_SET_RAM_X_ADDR  0x4E
#define CMD_SET_RAM_Y_ADDR  0x4F
#define CMD_WRITE_RAM       0x24
#define CMD_DISPLAY_UPDATE  0x22
#define CMD_MASTER_ACTIVATE 0x20
#define CMD_DEEP_SLEEP      0x10

static spi_device_handle_t spi_handle;
static uint8_t epd_buffer[EPD_BUF_SIZE]; // 全局图像缓冲区

// ----- 底层 GPIO / SPI 辅助函数 -----
static void epd_reset(void) {
    gpio_set_level(PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
}

static void epd_wait_busy(void) {
    // BUSY 为高时表示忙碌 (根据具体屏幕可能相反，可先用此逻辑测试)
    while (gpio_get_level(PIN_BUSY) == 1) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void epd_send_cmd(uint8_t cmd) {
    gpio_set_level(PIN_DC, 0); // 命令模式
    gpio_set_level(PIN_CS, 0);
    spi_transaction_t t = { .length = 8, .tx_buffer = &cmd };
    spi_device_polling_transmit(spi_handle, &t);
    gpio_set_level(PIN_CS, 1);
}

static void epd_send_data(const uint8_t *data, size_t len) {
    gpio_set_level(PIN_DC, 1); // 数据模式
    gpio_set_level(PIN_CS, 0);
    spi_transaction_t t = { .length = len * 8, .tx_buffer = data };
    spi_device_polling_transmit(spi_handle, &t);
    gpio_set_level(PIN_CS, 1);
}

static void epd_send_data_byte(uint8_t data) {
    epd_send_data(&data, 1);
}

// ----- 初始化序列 (精简版) -----
static void epd_init_sequence(void) {
    epd_reset();
    epd_wait_busy();

    epd_send_cmd(CMD_SW_RESET);
    epd_wait_busy();

    // 驱动输出控制
    epd_send_cmd(CMD_DRIVER_CONTROL);
    uint8_t drv[3] = {0x27, 0x01, 0x00}; // 常见于 250x122 屏幕
    epd_send_data(drv, 3);

    // 数据进入模式 (X 递增，Y 递增)
    epd_send_cmd(CMD_DATA_MODE);
    epd_send_data_byte(0x03);

    // 设置 RAM X 窗口 (0 ~ 249)
    epd_send_cmd(CMD_SET_RAM_X);
    uint8_t x_range[2] = {0x00, (EPD_WIDTH - 1) / 8};
    epd_send_data(x_range, 2);

    // 设置 RAM Y 窗口 (0 ~ 121)[reference:2]
    epd_send_cmd(CMD_SET_RAM_Y);
    uint8_t y_range[4] = {0x00, 0x00, (EPD_HEIGHT - 1) & 0xFF, ((EPD_HEIGHT - 1) >> 8) & 0xFF};
    epd_send_data(y_range, 4);

    // 将 RAM 地址计数器复位到起点
    epd_send_cmd(CMD_SET_RAM_X_ADDR);
    epd_send_data_byte(0x00);
    epd_send_cmd(CMD_SET_RAM_Y_ADDR);
    uint8_t y_addr[2] = {0x00, 0x00};
    epd_send_data(y_addr, 2);
}

// ----- 全屏刷新 -----
static void epd_display(void) {
    epd_send_cmd(CMD_WRITE_RAM);
    epd_send_data(epd_buffer, EPD_BUF_SIZE);

    epd_send_cmd(CMD_DISPLAY_UPDATE);
    epd_send_data_byte(0xC0); // 启用时钟和模拟，执行刷新
    epd_send_cmd(CMD_MASTER_ACTIVATE);
    epd_wait_busy();
}

// ----- 简单绘图辅助 (1=黑, 0=白) -----
static void epd_clear(uint8_t color) {
    memset(epd_buffer, color ? 0xFF : 0x00, EPD_BUF_SIZE);
}

static void epd_set_pixel(int x, int y, uint8_t black) {
    if (x < 0 || x >= EPD_WIDTH || y < 0 || y >= EPD_HEIGHT) return;
    int byte_idx = (y * EPD_WIDTH + x) / 8;
    int bit_idx = 7 - ((y * EPD_WIDTH + x) % 8);
    if (black) {
        epd_buffer[byte_idx] &= ~(1 << bit_idx); // 0 为黑色
    } else {
        epd_buffer[byte_idx] |= (1 << bit_idx);
    }
}

// ----- 主函数 -----
void app_main(void) {
    // 1. 初始化 GPIO
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << PIN_CS) | (1ULL << PIN_DC) | (1ULL << PIN_RST),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io_conf);

    io_conf.pin_bit_mask = (1ULL << PIN_BUSY);
    io_conf.mode = GPIO_MODE_INPUT;
    gpio_config(&io_conf);
    gpio_set_level(PIN_CS, 1);

    // 2. 初始化 SPI 总线
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_BUF_SIZE,
    };
    spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO);

    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = 4 * 1000 * 1000, // 4MHz 是比较安全的速度
        .mode = 0,
        .spics_io_num = -1, // CS 由软件手动控制
        .queue_size = 7,
    };
    spi_bus_add_device(SPI2_HOST, &dev_cfg, &spi_handle);

    ESP_LOGI(TAG, "EPD 初始化开始");
    epd_init_sequence();
    ESP_LOGI(TAG, "EPD 初始化完成");

    // 3. 绘制测试内容
    epd_clear(0); // 全白
    // 画一个矩形边框
    for (int x = 10; x < 240; x++) {
        epd_set_pixel(x, 10, 1);
        epd_set_pixel(x, 111, 1);
    }
    for (int y = 10; y < 112; y++) {
        epd_set_pixel(10, y, 1);
        epd_set_pixel(239, y, 1);
    }
    // 在中间画一个实心方块
    for (int y = 50; y < 70; y++) {
        for (int x = 100; x < 150; x++) {
            epd_set_pixel(x, y, 1);
        }
    }

    // 4. 刷新到屏幕
    epd_display();
    ESP_LOGI(TAG, "刷新完成");

    // 5. 进入深度睡眠，保持显示
    epd_send_cmd(CMD_DEEP_SLEEP);
    epd_send_data_byte(0x01);

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
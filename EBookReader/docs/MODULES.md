# 模块 API 与调用方式

所有接口均为 C，公开头文件在 `main/` 下，使用方 `#include "epd_il0376f.h"` / `#include "sd_card_test.h"`（`INCLUDE_DIRS "."`）。

---

## 1. 墨水屏驱动 `epd_il0376f`

面板：WF0213T1PCZ04（驱动 IC 标称 IL0376F），104×212 单色，1bpp 位图 = 2756 字节，转 2bpp 送屏 = 5512 字节。

### 1.1 坐标系（最容易踩坑）

驱动维护两块东西：**逻辑画布**与**控制器 RAM**。

| | 尺寸 | 方向 | 原点 |
|---|---|---|---|
| 逻辑画布（画图 API 用） | `EPD_CANVAS_WIDTH` × `EPD_CANVAS_HEIGHT` = **212 × 104** | 横屏，x 向右、y 向下 | 左上角 |
| 控制器 RAM（送屏数据） | 104 × 212 | 竖屏 | 左上角 |

映射：逻辑 `(x, y)` → 竖屏 `(xP, yP) = (y, EPD_HEIGHT - 1 - x)`，即 `xP = y`、`yP = 211 - x`。
位序 `0x80 >> (xP % 8)`，**0 = 黑**，1 = 白（与卖家样例一致）；每竖行 13 字节（`EPD_CANVAS_STRIDE` = 104/8）。

调用画图 API 时只用横屏 212×104 坐标；越界坐标会被裁剪或返回 `ESP_ERR_INVALID_ARG`，不会崩溃。

### 1.2 初始化与直接刷屏

| API | 说明 |
|---|---|
| `esp_err_t epd_init(void)` | 配置 GPIO 与 SPI2 设备。**幂等**，重复调用安全 |
| `esp_err_t epd_show_test_pattern(void)` | 内置诊断图案（外框 + 竖条）并全刷 |
| `esp_err_t epd_show_bitmap(const uint8_t *bmp, bool invert)` | 写入 2756 字节、竖屏原生布局的 1bpp 位图并全刷。内部立即拷贝，返回后调用方可释放缓冲 |

### 1.3 软件画布（只改 RAM，不发 SPI）

| API | 说明 |
|---|---|
| `epd_canvas_clear(bool black)` | 全画布填黑/白 |
| `epd_canvas_set_pixel(int x, int y, bool black)` | 单点 |
| `epd_canvas_fill_rect(int x, int y, int w, int h, bool black)` | 矩形填充，自动裁剪；完全在画布外返回错误 |
| `epd_canvas_hline(int x, int y, int w, bool black)` | 横线 |
| `epd_canvas_vline(int x, int y, int h, bool black)` | 竖线 |
| `epd_draw_pattern(epd_pattern_t p)` | 画内置图案（不刷屏） |

`epd_pattern_t`：`EPD_PATTERN_FRAME_BARS`（外框+竖条）、`CHECKERBOARD`（8×8 棋盘）、`GRID`（16 px 网格）、`HLINES`、`VLINES`、`CROSS`（中心十字+边框）、`DIAGONAL`（双对角线）、`ALL_BLACK`、`ALL_WHITE`、`EPD_PATTERN_COUNT`（计数用）。
`const char *epd_pattern_name(epd_pattern_t)` 返回可打印名字，便于日志。

### 1.4 ASCII 文本

字库来自 `main/font.h`：8×17 像素/字形，覆盖 `0x20`–`0x7E`，`font_ascii[ch - FONT_ASCII_FIRST_CHAR][y][x]`，`1` = 点亮。

| API | 说明 |
|---|---|
| `epd_draw_char(int x, int y, char ch, uint8_t scale, bool black)` | 单字，`(x,y)` 为字形左上角；`scale=1` → 8×17，`scale=2` → 16×34。`black=false` 是"白字挖空"，用于深底反白 |
| `epd_draw_string(int x, int y, const char *text, uint8_t scale, bool black)` | 字符串。每字前进 `8*scale`；`\n` 换行回原 x，行距 `(17+EPD_TEXT_LINE_GAP)*scale`；`\r` 忽略；非 ASCII 字节跳过且不移动光标 |
| `epd_draw_string_centered(int y, const char *text, uint8_t scale, bool black)` | 水平居中，y 仍由调用方给 |
| `int epd_text_width(const char *text, uint8_t scale)` | 最长行宽度（像素） |
| `int epd_text_height(const char *text, uint8_t scale)` | 整块文本高度（含换行） |

错误约定：`scale == 0` 或 `text == NULL` → `ESP_ERR_INVALID_ARG`；字符码域外 → `ESP_ERR_NOT_SUPPORTED`（不绘制）。文本裁剪在画布边界自动完成。

### 1.5 刷屏

| API | 说明 |
|---|---|
| `esp_err_t epd_flush(void)` | 重新初始化控制器 → 重载 8 张 LUT → 写图像 RAM → 发 `0x12` 全刷 → 掉电。**约 9 s**（含 1.5 s 掉电等待），必须在任务上下文调用 |
| `esp_err_t epd_show_pattern(epd_pattern_t p)` | `epd_draw_pattern()` + `epd_flush()` 的组合快捷键 |

绘制与刷屏严格分离：画图只操作 RAM，只有 `epd_flush()` / `epd_show_*()` 会真正驱动面板。

### 1.6 典型用法

```c
#include "epd_il0376f.h"

ESP_ERROR_CHECK(epd_init());
epd_canvas_clear(false);                                  // 白底
epd_draw_string_centered(10, "EBookReader", 2, true);      // 16x34 居中
epd_canvas_hline(0, 50, EPD_CANVAS_WIDTH, true);           // 分隔线
epd_draw_string(4, 60, "page 1/12\nbattery 87%", 1, true); // 多行小字
ESP_ERROR_CHECK(epd_flush());                              // 一次全刷 ~9 s
```

注意：面板为单色且**只支持全刷**，没有局部刷新。整屏刷新次数直接决定面板寿命与功耗，因此 `main.c` 用 30 s 间隔并避免失败后连刷。

### 1.7 引脚覆盖

引脚宏在 `epd_il0376f.h` 内以 `#ifndef` 定义，可用编译期 `-DEPD_PIN_SCK=...` 覆盖：
`EPD_PIN_SCK` / `EPD_PIN_SDA` / `EPD_PIN_RST` / `EPD_PIN_DC` / `EPD_PIN_CS1` / `EPD_PIN_BUSY`。

**引脚宏可覆盖，权威值见 [`pin.toml`](pin.toml)**，改线必须先改 `pin.toml` 再同步代码宏。
驱动保留 `EPD_PIN_BUSY < 34` 守卫：BUSY 若改到 GPIO34–39（仅输入、无内部上拉），会自动关闭内部上拉。

---

## 2. MicroSD 自检 `sd_card_test`

### 2.1 接口

```c
typedef struct {
    bool mounted;          /* 文件系统挂载成功 */
    bool write_read_ok;    /* 写入+回读比对成功 */
    int file_count;        /* 根目录项数，-1 = 不可读 */
    uint32_t capacity_mb;  /* 容量 MiB，0 = 未知 */
    bool bus_ok;           /* 裸总线 CMD0 探针拿到合法 R1 */
    bool card_ready;       /* bit-bang ACMD41 到达 ready */
    char bus_note[48];     /* 哪套引脚映射应答了 */
    char init_note[48];    /* bit-bang 上电结束状态 */
    esp_err_t err;         /* 首个错误，全通过时 ESP_OK */
} sd_card_report_t;

esp_err_t sd_card_selftest(sd_card_report_t *out);   /* out 可为 NULL */
```

返回值是首个错误，全部成功返回 `ESP_OK`。函数内部会：探测总线 → bit-bang 上电 → SDSPI 挂载 `/sdcard` → 打印卡信息 → 列举根目录 → 写读校验 → 卸载并释放总线。**从不格式化卡**，探针失败时不会尝试挂载（保证日志可读）。

### 2.2 关键配置（`sd_card_test.c` 顶部宏）

| 宏 | 当前值 | 含义 |
|---|---|---|
| `SD_PIN_CS / SCK / MOSI / MISO` | 见 [`pin.toml`](pin.toml) | VSPI 映射，权威值在 `pin.toml` 的 `[MicroSDReader]`，不要在代码里另抄一份 |
| `SD_SPI_HOST` | `SPI3_HOST` | 避开面板占用的 SPI2 |
| `SD_MOUNT_POINT` | `/sdcard` | VFS 挂载点 |
| `SD_MAX_FREQ_KHZ` | 50 | 挂载后时钟上限；SDSPI 识别阶段固定 400 kHz，低于 400 的设置有被忽略的可能，保留 50 kHz 更保守 |
| `SD_RUN_BB_DIAGNOSTIC` | 1 | 启用 bit-bang 上电诊断路径 |
| `SD_NATIVE_ONLY` | 1 | 跳过探测，直接以已验证映射走原生驱动 |
| `SD_RAW_SPI_DIAGNOSTIC` | 1 | 额外打印硬件 SPI 的原始收发字节 |

### 2.3 两条硬性前提（踩过坑，不要改回去）

1. **卡座供电必须是 5V/VIN**。AMS1117 稳压卡座在 3.3V 输入下电流不足，卡会在 ACMD41 阶段掉线（`0x01` → `0xFF`）。供电与 GPIO 禁区见 [ARCHITECTURE.md](ARCHITECTURE.md#硬件约束)。
2. **SPI 必须启用 DMA**：`spi_bus_initialize(..., SPI_DMA_CH_AUTO)`。若用 `SPI_DMA_DISABLED`，`max_transfer_sz` 被锁在 `SOC_SPI_MAXIMUM_BUFFER_SIZE`（ESP32 = 64 字节），CMD17 读 512 字节扇区的 514 字节事务会被 `esp_err_to_name` 报 `ESP_ERR_INVALID_ARG (0x102)`。

详见 [archive/BRINGUP_NOTES.md](archive/BRINGUP_NOTES.md)。

### 2.4 典型用法

```c
#include "sd_card_test.h"

sd_card_report_t sd = {0};
esp_err_t err = sd_card_selftest(&sd);
ESP_LOGI(TAG, "mounted=%d write_read=%d files=%d cap=%lu MiB err=%s",
         (int)sd.mounted, (int)sd.write_read_ok, sd.file_count,
         (unsigned long)sd.capacity_mb, esp_err_to_name(err));
```

注意 `sd_card_selftest()` 结束时会卸载文件系统并释放总线。若后续业务需要长期持有 SD 卡，应把自检中的挂载步骤抽出成常驻挂载（返回值保留 `sdmmc_card_t*`），而不是每次访问都重跑自检。

---

## 3. 字库 `font.h`

纯数据头文件，无函数。

- 尺寸 8×17，`1` = 点亮像素（与画布 `black=true` 对应）
- 覆盖 `0x20`–`0x7E`（95 个字形），空格也占位
- 访问：`font_ascii[ch - FONT_ASCII_FIRST_CHAR][y][x]`
- 由脚本生成，不建议手改；新增字符（如中文）需要另建位图/字库方案，`epd_draw_char` 目前只接受单字节 ASCII

---

## 4. 归档实验代码 `experiments/epaper_sparkfun`

`main.cpp` 是另一条技术路线：用 `sparkfun/sparkfun_ssd168x_library`（Arduino 风格 C++ 库）驱动 SSD1680 面板，验证硬件握手（`begin()` 返回 true）。
它**不参与默认构建**（不在 `main` 组件的 SRCS 里，`idf_component.yml` 也放在该目录内）。要试验时把两个文件拷回 `main/` 并把组件改成 C++ 源，或单独建组件。相关结论见 [archive/BRANCHES.md](archive/BRANCHES.md)。
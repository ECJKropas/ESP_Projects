---
AIGC:
    Label: "1"
    ContentProducer: 001191440300708461136T1XGW3
    ProduceID: 9402c18aa37537e73c8147051d320866_8897050af62911f1b0e9525400dc9a98
    ReservedCode1: Ozw45gfL5jaaoz4xivbXTgCu+60NLM95ijyUnXxFzuEKepZhZ+QfwGTgB+Aet08+Jdtt3vsgwJc8BZBH+qiNw6uJIO8nb3E43JH6OoxixkEO1sdOzgQeitW+PNPnKhfhcAeuIvQQjqW3ma23FwNM6ZS269A96sjP3G73ULP5JIbnF4LG+CL0pBqChAo=
    ContentPropagator: 001191440300708461136T1XGW3
    PropagateID: 9402c18aa37537e73c8147051d320866_8897050af62911f1b0e9525400dc9a98
    ReservedCode2: Ozw45gfL5jaaoz4xivbXTgCu+60NLM95ijyUnXxFzuEKepZhZ+QfwGTgB+Aet08+Jdtt3vsgwJc8BZBH+qiNw6uJIO8nb3E43JH6OoxixkEO1sdOzgQeitW+PNPnKhfhcAeuIvQQjqW3ma23FwNM6ZS269A96sjP3G73ULP5JIbnF4LG+CL0pBqChAo=
---

# WF0213T1PCZ04 / IL0376F — ESP-IDF 墨水屏测试

来源：`Downloads\WF0213T1PCZ04_ESP-IDF_IL0376F.zip`（`il0376f_idf`），已合入 `main` 组件。

- 面板：WF0213T1PCZ04，104 × 212，单色（黑白）
- 驱动 IC：IL0376F（卖家命名）
- 目标：ESP32（本项目 `sdkconfig` 为 `CONFIG_IDF_TARGET="esp32"`）
- 依赖组件：`driver`（SPI master + GPIO）

## 引脚（以 `docs/pin.toml` 的 `[EInkDriverBoard]` 为准）

| 驱动板 | ESP32 | 说明 |
|---|---|---|
| GND | GND | — |
| 3V3 | 3V3 | 严禁接 5V |
| SCK | GPIO14 | SPI SCK |
| SDA | GPIO13 | SPI MOSI（非 I2C）；原蜂鸣器已拆除，不再冲突 |
| RST | GPIO26 | 复位 |
| DC | GPIO25 | 数据/命令选择 |
| CS1 | GPIO33 | 片选 |
| BUSY | GPIO32 | 忙标志，低电平=忙，高电平=空闲 |
| CS2 | 不连接 | — |

引脚宏定义在 `main/epd_il0376f.h`，可在编译时用 `-DEPD_PIN_xxx` 覆盖；`docs/pin.toml` 为只读硬件基准，不改动。

**注意**：BUSY 现接 GPIO32，内部上拉可用。代码保留了 `EPD_PIN_BUSY < 34` 的守卫：若日后改到 GPIO34–39（仅输入、无内部上拉），会自动关闭内部上拉，改用驱动板的外部上拉。

## 文件

| 文件 | 作用 |
|---|---|
| `main.c` | 应用入口：初始化面板 → 清屏 → 画布居中位置以 2 倍缩放绘制 `Hello World` → 全刷 → 每 30 s 重复一次 |
| `epd_il0376f.c/.h` | IL0376F 驱动：SPI/GPIO 初始化、8 张 15 字节 LUT、1bpp→2bpp 转换、全刷与掉电；对外提供 212×104 软件画布（清屏 / 画点 / 矩形 / 横竖线 / 内置图案 / ASCII 文字）与显式 `epd_flush()` |
| `font.h` | 自动生成的 8 × 17 ASCII 点阵表（`0x20`–`0x7E` 共 95 个字形），访问方式 `font_ascii[ch - FONT_ASCII_FIRST_CHAR][y][x]`，`1` = 点亮 |
| `main_busy_pullup_test.c.bak` | 原 BUSY 拉高测试代码，逐字保留备份（`.bak` 不参与编译） |

## 编译烧写

```
idf.py set-target esp32
idf.py build
idf.py -p COMx flash monitor
```

## 测试行为与时序

初始化 SPI、复位面板、下发初始化序列与 8 张 LUT，写入 1bpp 诊断图案（外框 + 竖条纹），触发全刷，等待 BUSY 拉高，随后断电。上电等待上限 1 s，刷新等待上限 12 s（卖家原始值为 `power_on_time=20 ms`、`full_refresh_time=7500 ms`，此处放宽以避免误判超时，实际耗时写入日志）。

帧缓冲：面板 104×212 @1bpp = 2756 字节；转换为控制器 2-bit 数据流为 5512 字节。

## 应用层接口（`epd_il0376f.h`）

驱动对外暴露两层能力：**软件画布**（只改 RAM，不碰 SPI）与**显式刷屏**（整屏刷新并掉电）。
绘制与刷屏分离，`main.c` 可以按自己的节奏画完再刷。

### 坐标系

- 画布为**横屏 212 × 104**：`x ∈ [0, 212)` 向右，`y ∈ [0, 104)` 向下，原点在左上角。
- 内部仍写入控制器要求的**竖屏 104 × 212** 1bpp 缓冲，映射为 `xP = y`、`yP = 211 - x`，位序 `0x80 >> (xP % 8)`，**0 = 黑**、1 = 白（与卖家位图一致）。
- 画布共 2756 字节（`EPD_BITMAP_LEN`），每竖行 13 字节（`EPD_CANVAS_STRIDE` = 104/8）。

### 函数

| 函数 | 说明 |
|---|---|
| `esp_err_t epd_init(void)` | 初始化 GPIO 与 SPI 设备，可重复调用 |
| `esp_err_t epd_canvas_clear(bool black)` | 整块画布填充：`false` 全白，`true` 全黑 |
| `esp_err_t epd_canvas_set_pixel(int x, int y, bool black)` | 画单点；越界返回 `ESP_ERR_INVALID_ARG` |
| `esp_err_t epd_canvas_fill_rect(int x, int y, int w, int h, bool black)` | 填充矩形，自动裁到画布内；完全在画布外或 `w/h ≤ 0` 时返回 `ESP_ERR_INVALID_ARG` |
| `esp_err_t epd_canvas_hline(int x, int y, int w, bool black)` | 画横线，等价于 `fill_rect(x, y, w, 1, black)`，同样裁剪 |
| `esp_err_t epd_canvas_vline(int x, int y, int h, bool black)` | 画竖线，等价于 `fill_rect(x, y, 1, h, black)`，同样裁剪 |
| `esp_err_t epd_draw_pattern(epd_pattern_t pattern)` | 把内置图案画进画布，**不刷屏**；画前先清空画布，不会与旧内容叠加 |
| `const char *epd_pattern_name(epd_pattern_t pattern)` | 图案名（日志用），非法值返回 `"unknown"` |
| `esp_err_t epd_flush(void)` | 把画布推到面板：重新初始化 → 载入 8 张 LUT → 写显存 → `0x12` 全刷 → 掉电（约 9 s，含 1.5 s 掉电等待） |
| `esp_err_t epd_show_pattern(epd_pattern_t pattern)` | `epd_draw_pattern()` + `epd_flush()` |
| `esp_err_t epd_show_test_pattern(void)` | 兼容旧接口，等价于 `epd_show_pattern(EPD_PATTERN_FRAME_BARS)`，画面与此前逐字节一致 |
| `esp_err_t epd_show_bitmap(const uint8_t *bitmap, bool invert)` | 直接写 2756 字节**竖屏原生布局**位图并全刷；`invert=true` 取反。缓冲区在函数返回前即被拷走 |

### 内置图案（`epd_pattern_t`）

| 枚举 | 画面 |
|---|---|
| `EPD_PATTERN_FRAME_BARS` | 原诊断图案：顶部 7 行黑条 + 左侧 13 列黑条（重叠处为白） |
| `EPD_PATTERN_CHECKERBOARD` | 8 × 8 棋盘格 |
| `EPD_PATTERN_GRID` | 每 16 px 一条横竖网格线 |
| `EPD_PATTERN_HLINES` | 每 8 行一条横线 |
| `EPD_PATTERN_VLINES` | 每 8 列一条竖线 |
| `EPD_PATTERN_CROSS` | 中心十字（3 px 粗）+ 1 px 外框 |
| `EPD_PATTERN_DIAGONAL` | 两条对角线 |
| `EPD_PATTERN_ALL_BLACK` / `EPD_PATTERN_ALL_WHITE` | 全黑 / 全白（用于清屏与残影检查） |
| `EPD_PATTERN_COUNT` | 图案数量，非法值上界 |

### 文字接口（`font.h` 8 × 17 点阵）

字形来自 `main/font.h`（`FONT_ASCII_WIDTH=8`、`FONT_ASCII_HEIGHT=17`、`FONT_ASCII_FIRST_CHAR=32`、`FONT_ASCII_LAST_CHAR=126`）。
`font_ascii` 声明为 `static const`，因此只在 `epd_il0376f.c` 中 `#include "font.h"`，其他编译单元不会各存一份 12 KB 字模。
`epd_il0376f.c` 里用 `#error` 校验 `FONT_ASCII_WIDTH/HEIGHT` 与 `EPD_TEXT_CHAR_WIDTH/HEIGHT` 一致，换字模尺寸会直接编译报错。

字模度量宏（`epd_il0376f.h`）：

| 宏 | 值 | 说明 |
|---|---|---|
| `EPD_TEXT_CHAR_WIDTH` | 8 | 单字形宽（未缩放，像素） |
| `EPD_TEXT_CHAR_HEIGHT` | 17 | 单字形高（未缩放，像素） |
| `EPD_TEXT_LINE_GAP` | 1 | `'\n'` 换行时额外留白（未缩放，像素），可用 `-DEPD_TEXT_LINE_GAP=n` 覆盖 |

| 函数 | 说明 |
|---|---|
| `esp_err_t epd_draw_char(int x, int y, char ch, uint8_t scale, bool black)` | 在画布 `(x, y)`（左上角）画一个字符，`scale` 为整数缩放倍率（1 → 8×17，2 → 16×34）；`black=true` 画黑字，`false` 在已有底色上"挖"白字；越界部分自动裁剪（不算错误）。`scale=0` 返回 `ESP_ERR_INVALID_ARG`，字符码不在 `0x20`–`0x7E` 返回 `ESP_ERR_NOT_SUPPORTED` 且不落点 |
| `esp_err_t epd_draw_string(int x, int y, const char *text, uint8_t scale, bool black)` | 从 `(x, y)` 起画字符串，每个有效字符步进 `8 × scale` 像素；`'\n'` 回到起始 `x` 并下移 `(17 + EPD_TEXT_LINE_GAP) × scale`，`'\r'` 忽略；**非法字符（如中文 UTF-8 字节）自动跳过**、不移动光标，仅打一条 `W` 级日志；`text == NULL` 或 `scale == 0` 返回 `ESP_ERR_INVALID_ARG` |
| `esp_err_t epd_draw_string_centered(int y, const char *text, uint8_t scale, bool black)` | 同上，但 `x` 由"最长行水平居中"算出，`y` 仍需调用方给 |
| `int epd_text_width(const char *text, uint8_t scale)` | 最长行宽度（像素），用于居中或排版；`NULL` / `scale=0` 返回 0 |
| `int epd_text_height(const char *text, uint8_t scale)` | 整段文字高度（像素，含换行留白） |

要点：

- 缩放是**按字形点阵整块放大**（每个点阵像素变成 `scale × scale` 的方块），不做抗锯齿，整数倍放大后笔画干净、无插值灰阶。
- 与 `epd_canvas_*` 一样，**只改 RAM 不碰 SPI**，画完自行调用一次 `epd_flush()`。
- 水平居中公式：`x = (EPD_CANVAS_WIDTH - epd_text_width(text, scale)) / 2`；`Hello World`（11 字符）在 `scale=2` 时为 176 × 34 px，居中后 `x=18`、`y=35`。
- 8 × 17 字模含 1 px 行距与字距余量，`scale=1` 时 212 px 宽可放 26 个字符、104 px 高可放 6 行。

### 使用示例

```c
#include "epd_il0376f.h"

ESP_ERROR_CHECK(epd_init());

/* 1. 直接选内置图案并刷屏 */
ESP_ERROR_CHECK(epd_show_pattern(EPD_PATTERN_CHECKERBOARD));

/* 2. 自由绘制：只在 RAM 里画，最后调一次 epd_flush() */
ESP_ERROR_CHECK(epd_canvas_clear(false));           /* 全白 */
ESP_ERROR_CHECK(epd_canvas_fill_rect(10, 10, 60, 30, true));   /* 黑块 */
ESP_ERROR_CHECK(epd_canvas_hline(0, 52, EPD_CANVAS_WIDTH, true));
ESP_ERROR_CHECK(epd_canvas_vline(106, 0, EPD_CANVAS_HEIGHT, true));
ESP_ERROR_CHECK(epd_canvas_set_pixel(200, 100, true));
ESP_ERROR_CHECK(epd_flush());

/* 3. 文字：清屏 + 居中 2 倍缩放 "Hello World"（main.c 的演示即此段） */
ESP_ERROR_CHECK(epd_canvas_clear(false));
ESP_ERROR_CHECK(epd_draw_string_centered(
        (EPD_CANVAS_HEIGHT - epd_text_height("Hello World", 2)) / 2,
        "Hello World", 2, true));
ESP_ERROR_CHECK(epd_flush());

/* 4. 文字：指定位置、混合倍率与多行 */
ESP_ERROR_CHECK(epd_canvas_clear(false));
ESP_ERROR_CHECK(epd_draw_char(6, 6, 'A', 3, true));            /* 24 x 51 px 的大写 A */
ESP_ERROR_CHECK(epd_draw_string(6, 70, "line1\nline2", 1, true)); /* 1 倍，'\n' 换行 */
ESP_ERROR_CHECK(epd_flush());
```

注意：`epd_flush()` 内部完成整屏刷新并掉电，间隔请沿用 `main.c` 的 30 s 节奏；画布是驱动内的静态缓冲，多次绘制会累加，需要干净画面时先 `epd_canvas_clear(false)`（`epd_draw_pattern()` 已自动清空）。

## 延时实现

所有等待均使用 `vTaskDelay(pdMS_TO_TICKS(...))`，不使用 `esp_rom_delay_us`，避免忙等阻塞 CPU 5 s 触发任务看门狗（`CONFIG_FREERTOS_HZ=100`，即 1 tick = 10 ms）：

| 位置 | 原写法 | 现写法 |
|---|---|---|
| `wait_busy()` 轮询步长 | `esp_rom_delay_us(1000)`（1 ms） | `vTaskDelay(pdMS_TO_TICKS(10))`（10 ms，`step_ms=10`） |
| `reset_panel()` 复位低/高电平保持 | `esp_rom_delay_us(10000)` ×2 | `vTaskDelay(pdMS_TO_TICKS(10))` ×2 |
| `power_off()` 掉电等待 | `esp_rom_delay_us(1500000)`（1.5 s） | `vTaskDelay(pdMS_TO_TICKS(1500))` |

注意：`wait_busy()` 的超时以 10 ms 为步长累计，`POWER_ON_TIMEOUT_MS=1000` 与 `REFRESH_TIMEOUT_MS=12000` 语义不变；这些延时要求调度器已启动，因此驱动只能从任务上下文（如 `app_main`）调用，不可在中断或启动早期调用。

## 已知事项

- 该驱动为基于卖家样例的首次移植，未经硬件验证；失败时请提供完整串口日志，不要仅凭超时判定面板损坏。
- 完整刷新间隔设为 30 s，避免过于频繁刷新加速面板老化。
- `.bak` 备份与原 `main.c` 逐字节一致；更早的 SSD1680 试验版本保存在 git 历史（`reset_and_check` 分支 HEAD）。
*（内容由AI生成，仅供参考）*

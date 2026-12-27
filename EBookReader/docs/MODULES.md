# 模块 API 与调用方式

所有接口均为 C，公开头文件在 `main/` 下（`INCLUDE_DIRS "."`），使用方直接 `#include "reader.h"` 等。

| # | 模块 | 头文件 | 状态 |
|---|---|---|---|
| 1 | 墨水屏驱动 | `epd_il0376f.h` | 已实现 |
| 2 | 常驻存储层 | `storage.h` | 已实现 |
| 3 | SD 台架自检 | `sd_card_test.h` | 已实现（不参与生产路径） |
| 4 | 分页与渲染 | `reader.h` | 已实现 |
| 5 | 字库 | `font.h`、`zh_cn_font.h` | 已实现 |
| 6 | 输入系统 | `input.h`、`input_hall.h` | **草案，未实现** |
| 7 | 归档实验 | `experiments/epaper_sparkfun/` | 不参与构建 |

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
| `epd_canvas_blit_1bpp(int x, int y, int w, int h, const uint8_t *data, int stride, uint8_t scale, bool black)` | 行主序、MSB 前置、1bpp 位图以 `(x,y)` 为左上角贴到画布。`data` 为 `h` 行 × `stride` 字节，置 1 的位画成前景（`black=true` → 黑，`false` → 白），源缓冲不改。每源像素展开成 `scale×scale` 方块。这是 `zh_cn_font` 的字形通道，避免逐像素调用 |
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

## 2. 常驻存储层 `storage`

### 2.1 定位

卡与总线只有一个持有者。需要文件系统的一方调一次 `storage_mount()`，之后统一用 `STORAGE_MOUNT_POINT`；模块把 `sdmmc_card_t` 与 SPI3 总线一直保留，直到 `storage_unmount()`。

与第 3 章的 `sd_card_test` 是两条互斥路径：自检是"自己挂载、校验完就卸载"的台架工具，`storage` 是生产路径的唯一入口。`storage` 不做 bit-bang 探针、不走裸命令、**从不格式化**——卡挂上了但不干净只报错，不尝试修复。

### 2.2 接口

| API | 说明 |
|---|---|
| `esp_err_t storage_mount(void)` | 挂载 `/sdcard` 并保留卡与 SPI3 总线。**幂等**：已挂载时只打日志并返回 `ESP_OK`。返回首个错误，成功为 `ESP_OK`。从不格式化 |
| `void storage_unmount(void)` | 卸载 VFS 并释放 SPI3 总线。未挂载时调用安全 |
| `bool storage_is_mounted(void)` | 当前是否已挂载 |
| `sdmmc_card_t *storage_card(void)` | 已挂载的卡句柄，未挂载为 `NULL`；供需要 CSD/容量的调用方使用 |

### 2.3 关键配置（`storage.h` 宏）

| 宏 | 当前值 | 含义 |
|---|---|---|
| `STORAGE_MOUNT_POINT` | `/sdcard` | VFS 挂载点 |
| `STORAGE_PIN_CS / SCK / MOSI / MISO` | `5 / 18 / 23 / 19` | 来自 [`pin.toml`](pin.toml) `[MicroSDReader]`，不要在别处另抄一份 |
| `STORAGE_MAX_FREQ_KHZ` | `50` | READY 之后的数据时钟上限。识别阶段由驱动固定为 `SDMMC_FREQ_PROBING`（400 kHz），≤400 kHz 的设置不改变识别时钟，只把数据阶段压在台架验证过的速率上；提速是独立的一步，需要单独的台架测试 |

### 2.4 两条不变式（写在头文件注释里，不要"优化"掉）

1. **卡座供电必须 5V/VIN**。AMS1117 在 3V3 下没有余量，上电电流峰值时掉压 → 卡自复位 → ACMD41 出不了 idle。
2. **总线必须启用 DMA**（`SPI_DMA_CH_AUTO`）。无 DMA 时 `max_transfer_sz` 被锁在 `SOC_SPI_MAXIMUM_BUFFER_SIZE`（ESP32 = 64 字节），CMD17 的 514 字节扇区事务会被拒成 `ESP_ERR_INVALID_ARG (0x102)`，挂载必失败。

### 2.5 典型用法

```c
#include "storage.h"

esp_err_t err = storage_mount();
if (err != ESP_OK) {
    /* 画 "NO SD" 错误页，退避 30 s 后重试：不要重启，更不要格式化 */
}

DIR *d = opendir(STORAGE_MOUNT_POINT);   /* 之后的路径都基于这个挂载点 */
```

- `storage_mount()` 成功时打印一次卡信息；失败后不要紧贴重试，`main.c` 用 30 s 退避，避免反复上电电流尖峰。
- `storage_unmount()` 之后 `/sdcard` 下所有路径失效，`reader` 持有的页索引随之作废，必须重新 `reader_open_dir()`。

---

## 3. MicroSD 自检 `sd_card_test`

### 3.1 接口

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

### 3.2 关键配置（`sd_card_test.c` 顶部宏）

| 宏 | 当前值 | 含义 |
|---|---|---|
| `SD_PIN_CS / SCK / MOSI / MISO` | 见 [`pin.toml`](pin.toml) | VSPI 映射，权威值在 `pin.toml` 的 `[MicroSDReader]`，不要在代码里另抄一份 |
| `SD_SPI_HOST` | `SPI3_HOST` | 避开面板占用的 SPI2 |
| `SD_MOUNT_POINT` | `/sdcard` | VFS 挂载点 |
| `SD_MAX_FREQ_KHZ` | 50 | 挂载后时钟上限；SDSPI 识别阶段固定 400 kHz，低于 400 的设置有被忽略的可能，保留 50 kHz 更保守 |
| `SD_RUN_BB_DIAGNOSTIC` | 1 | 启用 bit-bang 上电诊断路径 |
| `SD_NATIVE_ONLY` | 1 | 跳过探测，直接以已验证映射走原生驱动 |
| `SD_RAW_SPI_DIAGNOSTIC` | 1 | 额外打印硬件 SPI 的原始收发字节 |

### 3.3 两条硬性前提（踩过坑，不要改回去）

1. **卡座供电必须是 5V/VIN**。AMS1117 稳压卡座在 3.3V 输入下电流不足，卡会在 ACMD41 阶段掉线（`0x01` → `0xFF`）。供电与 GPIO 禁区见 [ARCHITECTURE.md](ARCHITECTURE.md#硬件约束)。
2. **SPI 必须启用 DMA**：`spi_bus_initialize(..., SPI_DMA_CH_AUTO)`。若用 `SPI_DMA_DISABLED`，`max_transfer_sz` 被锁在 `SOC_SPI_MAXIMUM_BUFFER_SIZE`（ESP32 = 64 字节），CMD17 读 512 字节扇区的 514 字节事务会被 `esp_err_to_name` 报 `ESP_ERR_INVALID_ARG (0x102)`。

详见 [archive/BRINGUP_NOTES.md](archive/BRINGUP_NOTES.md)。

### 3.4 典型用法

```c
#include "sd_card_test.h"

sd_card_report_t sd = {0};
esp_err_t err = sd_card_selftest(&sd);
ESP_LOGI(TAG, "mounted=%d write_read=%d files=%d cap=%lu MiB err=%s",
         (int)sd.mounted, (int)sd.write_read_ok, sd.file_count,
         (unsigned long)sd.capacity_mb, esp_err_to_name(err));
```

注意 `sd_card_selftest()` 结束时会卸载文件系统并释放总线，因此它只适合台架手调。生产路径要长期持有卡，用第 2 章的 `storage_mount()`（保留 `sdmmc_card_t*` 与 SPI3 总线），不要每次访问都重跑自检——两者在同一 boot 内不得都跑。

---

## 4. 分页与渲染 `reader`

### 4.1 职责边界

`reader_open_dir()` 与 `reader_page_*()` **完全不碰面板**：没有 `epd_*` 调用、没有 SPI、没有刷新，只负责把目录里的 `.txt` 变成页。`reader_render_page()` 是唯一面板相关的入口：通过 `epd_canvas_*` / `epd_draw_char()` / `epd_canvas_blit_1bpp()` 把一页画到软件画布，**不刷屏**。刷新由调用方负责（`epd_flush()`，约 9 s），因此面板时序也由调用方掌握。

### 4.2 内存契约（核心设计）

整本书**不进 RAM**。`reader_open_dir()` 流式扫一遍文件建页索引（8 字节/页，按 `READER_PAGES_PER_BLOCK` = 64 页一块分配，单次分配不超过一块），画页时按需从卡回读到固定 `READER_TEXT_MAX` = 512 字节缓存。一本 1 MiB 的书最多占 64 KiB 页索引，而不是 1 MiB 连续堆，因此不受堆碎片影响。

文本以「指针 + 长度」交出，**不是 NUL 结尾**。指针在同一个 reader 请求下一页（或 `reader_close()`）之前有效；跨页使用必须先拷贝。

`reader_t` 自身约 1 KiB（含 `READER_TEXT_MAX` 文本缓冲），`main.c` 用 `static reader_t reader;` 放在 `.bss`，不要放到任务栈上。

### 4.3 接口

| API | 说明 |
|---|---|
| `esp_err_t reader_open_dir(reader_t *r, const char *dir)` | 打开 `dir` 下选中的 `.txt` 并分页。`dir` 必须是 VFS 路径（如 `/sdcard/ebook`） |
| `int reader_page_count(const reader_t *r)` | 总页数 |
| `int reader_page_kind(const reader_t *r, int page)` | `READER_PAGE_TITLE`(0) / `READER_PAGE_BODY`(1)，越界返回 -1 |
| `const char *reader_page_title(reader_t *r, int page, size_t *len)` | 标题页的标题；正文页或越界返回 `NULL` 且 `*len = 0` |
| `int reader_page_line_count(const reader_t *r, int page)` | 该页正文行数，标题页或越界为 0 |
| `const char *reader_page_line(reader_t *r, int page, int line_index, size_t *len)` | 第 `line_index` 行正文，越界返回 `NULL` |
| `const char *reader_book_path(const reader_t *r)` | 已打开书的完整路径，关闭时为 `NULL` |
| `esp_err_t reader_render_page(reader_t *r, int page)` | 把一页画到画布（清白 + 页脚 + 内容），**不刷屏** |
| `void reader_close(reader_t *r)` | 释放全部内存并清零。对已清零的结构调用安全 |

错误：`NULL` 指针或越界页 → `ESP_ERR_INVALID_ARG`；目录没有 `.txt`（或打不开）→ `ESP_ERR_NOT_FOUND`；超过 1 MiB 或超过页数上限 → `ESP_ERR_INVALID_SIZE`。任何错误下 `r` 都保持关闭状态，可安全再 `reader_close()`。

### 4.4 排版契约（固定，按产品规格）

- **选书**：目录里有 `READER_DEFAULT_BOOK`（`"BallLightning.txt"`，文件名比较不区分大小写）就打开它；否则回退到按文件名排序的第一个 `*.txt`。
- **上限**：输入硬顶 1 MiB、页数硬顶 `READER_MAX_PAGES`（8192），超了报 `ESP_ERR_INVALID_SIZE`，不做静默截断。
- **行过滤**：`\r` 丢弃；空行、以及只由 `-` `=` `*` 组成且至少 3 字符的分隔线（`---`、`===`、`***`）忽略，不占版面。
- **标题识别**：首字符既不是空格也不是制表符、且不是分隔线的行视为标题（`Volume 1`、`Cover`…）。每个标题单独占一页，该页只画标题。
- **正文折行**：其余行为正文，去掉行首空白后按 `READER_COLS`（26）显示列硬折行，每页 `READER_LINES_PER_PAGE`（5）个折行。段落首行缩进 `READER_PARA_INDENT`（4）列 = 两个汉字 = 16 px，并按 26-4=22 列折行，保证缩进不会把字顶出右边界；续行顶格。
- **页脚**：正文最后一行下方一行，左下为页码 `page/total`；正文页右下为所属章节标题（如 `第2章 序曲`），与页码即将相接时从右侧裁掉并以省略号收尾，两者永不重叠。
- **UTF-8 按整体处理**：可打印 ASCII 占 1 列（8 px）；在内嵌 16×16 汉字表里有字形的字符占 2 列（16 px）且不会被折行劈开；表里没有的字符跳过且不占列，因此脏 UTF-8 不会把排版撑坏，也不会崩溃。

### 4.5 渲染布局（画布 212×104，原点左上）

- 先把画布清成白色。
- 页脚固定在 `y = 17 × READER_LINES_PER_PAGE = 85`，scale 1。
- **标题页**：只画标题，`y = 40` 居中；标题能放进 13 列（212/16）时用 scale 2，否则 scale 1 硬折行、最多两行。标题页不画正文。
- **正文页**：最多 5 行，第 `i` 行在 `y = 17 × i`，左对齐，scale 1，26 列裁剪。
- **逐字符绘制**：ASCII 走固件字表（`font.h`）；汉字从内嵌 blob 取 16×16 字形贴图（占 2 列，比 ASCII 单元格下移 1 px 使基线对齐）；其它跳字。

### 4.6 关键常量（`reader.h`）

| 宏 | 值 | 含义 |
|---|---|---|
| `READER_COLS` | 26 | 正文行显示列数 |
| `READER_LINES_PER_PAGE` | 5 | 每页正文行数（画布 104 px 高 / 17 px 行 ≈ 6 行，第 6 行留给页脚） |
| `READER_PARA_INDENT` | 4 | 段首缩进列数 |
| `READER_CHAPTER_BYTES` | 40 | 页脚保留的章节标题字节数 |
| `READER_DEFAULT_BOOK` | `"BallLightning.txt"` | 优先打开的书名 |
| `READER_MAX_FILE_BYTES` | 1 MiB | 输入硬上限 |
| `READER_MAX_PAGES` | 8192 | 页索引硬上限（8192 × 8 B = 64 KiB） |
| `READER_TEXT_MAX` | 512 | 单页文本缓存字节数 |
| `READER_WIN_BYTES` | 256 | 单逻辑行的滑动窗口，超长行原地消费 |
| `READER_SEG_MAX_BYTES` | 96 | 单个折行段的字节上限 |
| `READER_PAGES_PER_BLOCK` | 64 | 页索引分配粒度 |

### 4.7 典型用法

```c
#include "reader.h"
#include "epd_il0376f.h"

reader_t r = {0};
esp_err_t err = reader_open_dir(&r, "/sdcard/ebook");
if (err == ESP_OK) {
    ESP_LOGI(TAG, "book %s, %d pages", reader_book_path(&r), reader_page_count(&r));
    if (reader_render_page(&r, 0) == ESP_OK) {
        epd_flush();                 /* 约 9 s，刷新由调用方负责 */
    }
} else {
    /* NO BOOK / TOO BIG / READ ERROR 错误页，退避 30 s */
}
reader_close(&r);
```

---

## 5. 字库

### 5.1 ASCII `font.h`

纯数据头文件，无函数。

- 尺寸 8×17，`1` = 点亮像素（与画布 `black=true` 对应）
- 覆盖 `0x20`–`0x7E`（95 个字形），空格也占位
- 访问：`font_ascii[ch - FONT_ASCII_FIRST_CHAR][y][x]`
- 由脚本生成，不建议手改

### 5.2 中文点阵 `zh_cn_font.h` + `zh_cn_font.bin`

- 由 `tools/cbm2header.py --blob` 从 `gb2312_16.cbm` 生成：16×16 px、32 字节/字形、7709 个字形槽，导出 **7443** 个按 Unicode 码位升序索引的字形。
- **字形数据不进头文件**：全部从内嵌在 flash `.rodata` 里的 `zh_cn_font.bin`（253110 字节）读取，IDE 与编译器都看不到大数组。嵌入方式是 `main/CMakeLists.txt` 里的 `target_add_binary_data(${COMPONENT_LIB} "zh_cn_font.bin" BIN ALIGN 4)`。
- blob 布局（小端）：magic `0x4243465A`（`'ZFCB'`）、version 1、48 字节头、码位表偏移 48、位图表偏移 14934；位图为行主序、MSB 前置、`1` = 前景。

访问器全部是 `static inline`，不占 RAM：

| 函数 | 说明 |
|---|---|
| `zh_font_blob()` / `zh_font_blob_size()` | blob 基地址与大小 |
| `zh_font_validate()` | O(1) 自检：magic、version、几何与表偏移是否与头文件宏一致。开机校验一次即可 |
| `zh_font_index(uint32_t cp)` | 码位 → 字形索引，在码位表上二分；**未覆盖返回 -1**，调用方据此跳字 |
| `zh_font_codepoint(int idx)` | 索引 → 码位，越界返回 0 |
| `zh_font_pixel(int idx, int x, int y)` | 取单点，越界读返回 `false`，不会越界访问 |

绘制路径：`zh_font_index()` → 取 32 字节字形 → `epd_canvas_blit_1bpp(x, y, 16, 16, glyph, 2, 1, black)`。

- 重新生成：`python tools/cbm2header.py gb2312_16.cbm --blob`，产物 `zh_cn_font.h` 与 `zh_cn_font.bin` **一起入库**（构建机不需要原始 `.cbm`）。
- 生成物不要手改；换字体、换码表一律改 `.cbm` 后重跑脚本。
- `epd_draw_char` / `epd_draw_string` 仍只接受单字节 ASCII；中文必须走 `reader` 的 UTF-8 路径，不要直接把 UTF-8 字节喂给 `epd_draw_string`。

---

## 6. 输入系统 `input` / `input_hall`（草案，未实现）

> **状态：API 草案。** `main/input.c/.h`、`main/input_hall.c/.h` 尚未创建，`main/CMakeLists.txt` 的 `SRCS` 里也没有它们。以下签名是落地时的目标接口；阈值与引脚分别以 [`input.toml`](input.toml)、[`pin.toml`](pin.toml) 为唯一来源，代码内不得另抄常量。结构与任务模型见 [ARCHITECTURE.md](ARCHITECTURE.md#输入系统)。

### 6.1 事件模型

```c
typedef enum {
    INPUT_EV_NONE = 0,
    INPUT_EV_PRESS,         /* 按下沿（已去抖） */
    INPUT_EV_RELEASE,       /* 抬起沿（已去抖） */
    INPUT_EV_CLICK,         /* 短按：抬起且按住时长 < long_press_ms */
    INPUT_EV_LONG_PRESS,    /* 按住超过 long_press_ms，每次按住只上报一次 */
    INPUT_EV_DOUBLE_CLICK,  /* 两次短按间隔 < double_click_ms，首次短按被吞掉 */
    INPUT_EV_COUNT,
} input_event_type_t;

typedef struct {
    input_event_type_t type;
    uint8_t            source_id;     /* input_register_source() 返回的编号 */
    uint8_t            _pad[3];       /* 对齐，别手动改 */
    uint32_t           timestamp_ms;  /* esp_timer 毫秒时间戳 */
    uint32_t           duration_ms;   /* PRESS/RELEASE 的持续时长，其它事件为 0 */
} input_event_t;
```

队列按值拷贝，`input_event_t` 必须保持平凡可拷贝：不得内嵌指针或变长字段。

### 6.2 输入源接口（`input_hall` 负责实现）

```c
typedef struct input_source {
    const char *name;                 /* 可打印名，如 "hall"，仅用于日志 */
    void       *ctx;                  /* 源私有状态，由源自己分配与释放 */
    /* 采样一帧，返回 true 表示"当前为有效电平"（已按 active_level 归一化）。
     * 在 input_task 的 20 ms 周期内调用，必须无阻塞、无 ESP_LOG、耗时 < 1 ms。 */
    bool      (*poll)(void *ctx);
} input_source_t;
```

`input_hall` 的 `ctx` 内容（`input_hall_ctx_t`，定义在 `input_hall.h`）：

| 字段 | 含义 |
|---|---|
| `gpio` | 采样脚，来自 `input.toml` `[InputHall] gpio` |
| `active_level` | 有效电平，`0` = 低有效（A3144 类开漏，磁场靠近输出低） |
| `pull` | `"up"` / `"down"` / `"none"`，决定 `gpio_config()` 的内部上下拉 |
| `last_raw` | 上一帧原始电平，供源侧做快速判断 |

分工要点：`input_hall` 只做「配置 GPIO + 读电平 + 归一化有效电平」，**去抖与多击识别全部在 `input` 管理层**，源内不得自己计时或缓存事件，否则两个源会出现不同的判定语义。`input_hall_init()` 只配置 GPIO，不创建任务；GPIO34–39 无内部上拉，若改到该区间必须 `pull = "none"` 并在板级外接上拉（同 `epd_il0376f` 的 BUSY 守卫逻辑）。

### 6.3 管理层接口

| API | 说明 |
|---|---|
| `esp_err_t input_init(void)` | 建事件队列（长度 8）并初始化内部状态。**幂等**，重复调用返回 `ESP_OK` |
| `esp_err_t input_register_source(const input_source_t *src, uint8_t *out_id)` | 注册输入源，编号写回 `out_id`；上限 `INPUT_MAX_SOURCES`（建议 4）。必须在 `input_start()` 之前调用 |
| `esp_err_t input_start(void)` | 创建 `input_task`：20 ms 轮询、优先级 5、栈 3072 B。已运行时返回 `ESP_OK` 且不重复创建 |
| `esp_err_t input_stop(void)` | 通知任务退出并删除任务句柄。队列保留，调用方仍需取空；未运行时返回 `ESP_OK` |
| `esp_err_t input_get_event(input_event_t *out, uint32_t timeout_ms)` | 取一个事件。`timeout_ms = 0` 非阻塞，`UINT32_MAX` 永久等待；超时返回 `ESP_ERR_TIMEOUT` |
| `const char *input_event_name(input_event_type_t type)` | 事件的可打印名字，供日志使用；类型越界返回 `"?"`，不返回 `NULL` |

错误约定：`input_init()` 之前调用 `input_start()` / `input_get_event()` → `ESP_ERR_INVALID_STATE`；`src == NULL`、`src->poll == NULL`、`out == NULL` → `ESP_ERR_INVALID_ARG`；注册数超过上限 → `ESP_ERR_NO_MEM`（不回滚已注册的源）；队列满不属于错误，由采样侧丢弃最旧事件。

`input_get_event()` 的 `timeout_ms` 也是应用层"无输入时的心跳"：`main.c` 用它替代 `vTaskDelay` 来做 SD / 书籍的慢重试。

### 6.4 典型用法（落地后的 `main.c`）

```c
#include "input.h"
#include "input_hall.h"

ESP_ERROR_CHECK(epd_init());
ESP_ERROR_CHECK(input_init());
uint8_t hall_id = 0;
ESP_ERROR_CHECK(input_register_source(&input_hall_source, &hall_id));
ESP_ERROR_CHECK(input_start());

input_event_t ev;
for (;;) {
    if (input_get_event(&ev, 30000) != ESP_OK) {   /* 30 s 无事件：兼作无卡/无书的心跳重试 */
        retry_mount_and_book();
        continue;
    }
    if (ev.type == INPUT_EV_CLICK) {
        page = (page + 1) % total;                 /* 磁场靠近一次 = 翻一页 */
    } else if (ev.type == INPUT_EV_LONG_PRESS) {
        page = 0;                                  /* 长按回目录/首页 */
    }
    reader_render_page(&reader, page);
    epd_flush();                                   /* 一次事件一次全刷，约 9 s */
}
```

要点：`epd_flush()` 的 9 s 阻塞期间产生的输入由长度 8 的队列吸收，应用层按净方向消费，不连锁全刷；具体策略见 [ARCHITECTURE.md](ARCHITECTURE.md#输入系统)。

## 7. 归档实验代码 `experiments/epaper_sparkfun`

`main.cpp` 是另一条技术路线：用 `sparkfun/sparkfun_ssd168x_library`（Arduino 风格 C++ 库）驱动 SSD1680 面板，验证硬件握手（`begin()` 返回 true）。
它**不参与默认构建**（不在 `main` 组件的 SRCS 里，`idf_component.yml` 也放在该目录内）。要试验时把两个文件拷回 `main/` 并把组件改成 C++ 源，或单独建组件。相关结论见 [archive/BRANCHES.md](archive/BRANCHES.md)。
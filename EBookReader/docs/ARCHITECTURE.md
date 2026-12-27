---
AIGC:
    Label: "1"
    ContentProducer: 001191440300708461136T1XGW3
    ProduceID: 9402c18aa37537e73c8147051d320866_1e93931e012711f2b8f452540038ca45
    ReservedCode1: OlnJ393DBMKfJK54vo458BfZIw+I5LCAI7sYuEMEqQMfihVHsWKgEpvwaA+QmzV6eYBAKFCCo0nlhSyVxlpUAUZs8sQPLHOnno2hg2hnE1f5MeAZtfxIq1hB9qLmoCM1gVG6ioENn3vSGzjYp5kiY6rcTplUOTq1S4cHNCuGQYuyR6cT2X3Rfz3RtB0=
    ContentPropagator: 001191440300708461136T1XGW3
    PropagateID: 9402c18aa37537e73c8147051d320866_1e93931e012711f2b8f452540038ca45
    ReservedCode2: OlnJ393DBMKfJK54vo458BfZIw+I5LCAI7sYuEMEqQMfihVHsWKgEpvwaA+QmzV6eYBAKFCCo0nlhSyVxlpUAUZs8sQPLHOnno2hg2hnE1f5MeAZtfxIq1hB9qLmoCM1gVG6ioENn3vSGzjYp5kiY6rcTplUOTq1S4cHNCuGQYuyR6cT2X3Rfz3RtB0=
---

# 架构说明

## 仓库结构

```
ESP_Projects/                 # 根仓库（git 根目录在此，不在 EBookReader 内）
├── EBookReader/              # ESP-IDF 工程（阅读器）
│   ├── CMakeLists.txt        # project(EBookReader)
│   ├── dependencies.lock     # 组件依赖锁（当前无第三方组件）
│   ├── sdkconfig             # 本地生成、被 .gitignore 忽略；配置变更靠 build_*/config/ 落地
│   ├── main/
│   │   ├── CMakeLists.txt    # 组件注册：SRCS / INCLUDE_DIRS / REQUIRES + blob 嵌入
│   │   ├── main.c            # 应用入口 app_main()：挂载 → 选书 → 渲染 → 刷新 → 翻页
│   │   ├── epd_il0376f.c/.h  # 墨水屏驱动 + 软件画布 + 1bpp blit
│   │   ├── storage.c/.h      # 常驻存储层：挂载 /sdcard，持有卡与 SPI3 总线
│   │   ├── reader.c/.h       # 分页与渲染：扫目录、建页索引、按页回读、排版
│   │   ├── sd_card_test.c/.h # MicroSD bring-up 自检（台架用，不参与生产路径）
│   │   ├── font.h            # 8x17 ASCII 点阵表
│   │   ├── zh_cn_font.h      # 中文点阵 blob 的只读访问器（static inline）
│   │   ├── zh_cn_font.bin    # 16x16 中文点阵 blob（253110 B），由 cbm2header.py 生成并入库
│   │   └── README_IL0376F.md # 墨水屏驱动原始说明（历史文档，已过时）
│   ├── tools/
│   │   └── cbm2header.py     # gb2312_16.cbm → zh_cn_font.h + zh_cn_font.bin
│   ├── docs/                 # 本文档目录（README/ARCHITECTURE/MODULES/DEVELOPMENT/pin.toml/input.toml + archive/）
│   ├── experiments/          # 归档的实验代码，不参与构建
│   │   └── epaper_sparkfun/  # SparkFun SSD168x C++ 验证代码
│   ├── .workbuddy/memory/    # 开发过程备忘（MEMORY.md + 每日记录）
│   └── .vscode/ .devcontainer/
└── MagnetDetector/           # 另一个工程（gitlink，见下方"已知问题"）
```

## 组件划分

`main` 是唯一组件，`main/CMakeLists.txt`：

```cmake
idf_component_register(
    SRCS "main.c" "epd_il0376f.c" "storage.c" "sd_card_test.c" "reader.c"
    INCLUDE_DIRS "."
    REQUIRES freertos esp_driver_gpio esp_driver_spi esp_driver_sdspi sdmmc fatfs vfs esp_rom)

# 中文点阵以预编译 blob 嵌入 .rodata，编译器与 IDE 都不解析大数组。
target_add_binary_data(${COMPONENT_LIB} "zh_cn_font.bin" BIN ALIGN 4)
```

`zh_cn_font.bin` 缺失时 `CMakeLists.txt` 会 `FATAL_ERROR` 并打印重新生成的命令，不会静默降级成"没有中文可用"。

分层关系：

| 层 | 文件 | 职责 | 依赖 |
|---|---|---|---|
| 应用层 | `main.c` | boot 流程、错误页与退避、翻页节奏、日志汇总 | 下面全部模块 |
| 业务层 | `reader.c/.h` | 扫描目录、流式建页索引、按页回读文本、排版与渲染到画布（不刷屏） | `storage` `epd_il0376f` `zh_cn_font.h` 的 blit 路径 |
| 面板驱动层 | `epd_il0376f.c/.h` | SPI2/GPIO 初始化、IL0376F 指令与 LUT、1bpp→2bpp、软件画布、ASCII 绘制、1bpp blit、全刷 | `esp_driver_spi` `esp_driver_gpio` `freertos` |
| 存储驱动层 | `storage.c/.h` | 常驻挂载 `/sdcard`，持有 `sdmmc_card_t*` 与 SPI3 总线，卸载前不释放 | `esp_driver_sdspi` `sdmmc` `fatfs` `vfs` `esp_driver_spi` |
| 台架自检 | `sd_card_test.c/.h` | bit-bang 探针、bit-bang 上电、一次性挂载/列举/读写校验、用完即卸载 | 同上 |
| 资源 | `font.h`、`zh_cn_font.bin` + `.h` | 纯数据：8×17 ASCII 表、16×16 中文 blob 与其只读访问器 | 无 |

三层依赖是单向的：`main` → `reader` → {`storage`, `epd_il0376f`}，驱动层不反向依赖上层，两个驱动之间也不互相依赖。因此墨水屏与 SD 卡可以在同一 boot 内任意顺序初始化。

`storage` 与 `sd_card_test` 是两条互斥的路径：生产 boot 走 `storage`（常驻持有），`sd_card_test` 只在台架上手调。**同一 boot 内不得两者都跑**——会争用 SPI3 总线，bit-bang 探针还会打断已被驱动持有的总线。`main.c` 因此刻意不调用 `sd_card_selftest()`。

## 总线与资源分配

具体引脚一律以 [`pin.toml`](pin.toml) 为唯一权威，本文只描述主机归属与电气约束。

| 外设 | 主机 | 时钟 | 信号构成 | 说明 |
|---|---|---|---|---|
| 墨水屏 | `SPI2_HOST` | 由驱动侧配置 | SCK / MOSI(SDA) / CS1 / DC / RST / BUSY | 单向写，无 MISO |
| MicroSD | `SPI3_HOST` | 识别 50 kHz，挂载后由 SDSPI 驱动管理 | CS / SCK / MOSI / MISO | 必须启用 DMA |

两条总线互不重叠，因此面板与 SD 的初始化顺序无关，也不需要释放/复用总线。

生产路径上 SPI3 由 `storage` **常驻持有**：`storage_mount()` 成功后卡与总线一直存活，直到显式 `storage_unmount()`。台架自检 `sd_card_selftest()` 走的是相反策略——自己挂载、写完读校验后立刻 `esp_vfs_fat_sdcard_unmount` + `spi_bus_free`，不残留状态。两者不可在同一 boot 内混用（见上节）。

## 硬件约束

### 供电

- 墨水屏面板 3.3V，电流小，**严禁 5V**。
- MicroSD 卡座 5V（VIN），峰值电流大。卡座为 AMS1117 稳压模块，接 3.3V 会在 ACMD41 阶段掉线，现象极像 SPI 时序问题（根因见 [archive/BRINGUP_NOTES.md](archive/BRINGUP_NOTES.md)）。
- 若换板后卡座无 5V 可用，替代方案是就近在卡座 VCC/GND 并 10 uF + 100 nF 去耦，优先解决瞬态跌落。

### GPIO 使用禁区

| 约束 | 原因 |
|---|---|
| GPIO34-39 **只能输入** | 内部无输出驱动，做 SCK/CS/MOSI 会在 `spi_bus_initialize` 报 `sclk not valid` 并无限重启；同时无内部上拉，做 BUSY 需外部上拉 |
| 避开 **GPIO12** 做 SD 信号线 | 它是启动配置脚 MTDI，上电被拉高会把 flash 电压选成 1.8V，导致烧录失败 |
| GPIO6-11 | 接内部 SPI flash，禁用 |
| GPIO0/2/15 | 启动模式与启动日志相关，占用需谨慎（会影响进入下载模式） |

当前占用见 [`pin.toml`](pin.toml)：面板与 SD 两套信号互不冲突，也无禁区占用。

### 总线拓扑

```
ESP32
├── SPI2_HOST ── 面板（单向写：SCK/MOSI/CS，加 DC/RST/BUSY 三根控制线，无 MISO）
└── SPI3_HOST ── MicroSD（CS/SCK/MOSI/MISO，需 DMA）
```

两条主机独立，因此不需要在面板与 SD 之间切换总线，可以同一次启动内依次初始化。

## 启动流程（`app_main`）

```
app_main()
 ├─ epd_init()                       # 面板先起，错误页才有地方画；幂等
 ├─ vTaskDelay(500 ms)               # 等面板供电稳定
 └─ for (;;)                         # 单循环，每轮推进一页
      ├─ storage_mount()             # 未挂载时挂载 /sdcard；失败 → "NO SD" + 30 s 慢重试
      ├─ reader_open_dir("/sdcard/ebook")   # 页数为 0 时扫描目录并建页索引
      │    ├─ 目录内无 .txt        → "NO BOOK"   + 30 s 慢重试
      │    ├─ 超 1 MiB / 超页数上限 → "TOO BIG"   + 30 s 慢重试
      │    ├─ 打不开或读错         → "READ ERROR" + 30 s 慢重试
      │    └─ 无可打印内容         → "EMPTY"     + 30 s 慢重试
      ├─ LOG: book <path>, N pages   # 首次成功打开时打一行
      ├─ reader_render_page(&reader, page)  # 只画到软件画布，不刷屏
      ├─ epd_flush()                 # 一次全刷，约 9 s
      └─ vTaskDelay(30 s); page = (page + 1) % total
```

书籍选择与排版规则由 `reader` 决定（优先 `READER_DEFAULT_BOOK`，回退到目录内按文件名排序的第一个 `.txt`），契约见 [MODULES.md](MODULES.md)。

失败隔离原则：

- **SD 缺失 / 书籍缺失或不可读**只画错误页并退避 30 s 重试，不阻塞、不重启。热插卡或重新拷贝文件后下一轮自动生效。
- **刷新失败**打印 BUSY 电平并等 10 s 后重画同一页，不连刷；`page` 不前进，避免跳过内容。
- **`sd_card_selftest()` 不在生产路径里**：SPI3 由 `storage` 持有，台架自检只用于手调（见「组件划分」末段）。

## 输入系统

> 状态：**结构已定，代码未落地**。当前 `main/CMakeLists.txt` 的 `SRCS` 里还没有 `input.c` / `input_hall.c`，本节描述的是输入接入后的目标结构；API 草案见 [MODULES.md](MODULES.md#6-输入系统-input--input_hall草案未实现)，阈值与引脚见 [`input.toml`](input.toml)。

### 分层

```
input_hall             input_manager                    app
硬件采样 ──────────> 事件识别 + 队列 + 分发 ──────────> 模式映射
（单源）              （与硬件无关）                    （main.c）
```

| 层 | 文件 | 职责 | 依赖 |
|---|---|---|---|
| 输入源层 | `input_hall.c/.h` | 霍尔 GPIO 采样：上拉配置、`active_level` 归一化、原始电平输出 | `esp_driver_gpio` |
| 输入管理层 | `input.c/.h` | 输入源注册、20 ms 轮询任务、去抖/长按/双击识别、事件队列、事件取出 | `freertos` |
| 应用层 | `main.c` | `xQueueReceive` 取事件，映射为翻页、回目录、重刷等模式动作 | `reader` `epd_il0376f` `storage` |

管理层不认识具体硬件：输入源以 `{ name, ctx, poll }` 三元组注册，`poll` 只回答"这一帧的原始有效电平"。新增输入源（按键、编码器）只需实现 `poll` 并注册一次，管理层与任务模型不动。

引脚与阈值分工：**接在哪根脚**看 [`pin.toml`](pin.toml) 的 `[HallSensor]`（D0 = GPIO15），**怎么判事件**看 [`input.toml`](input.toml)；两处不同步视为配置错误。

### 任务模型

| 项 | 值 | 说明 |
|---|---|---|
| `input_task` 轮询周期 | 20 ms（50 Hz） | `vTaskDelay` 定时；`debounce_ms = 40` 需要至少 2 个连续一致的采样点才能确认一次跳变 |
| 任务优先级 / 栈 | 5 / 3072 B | 高于空闲任务、低于面板刷新；栈只需容纳一次 `poll` 调用 |
| 事件队列长度 | 8 | `xQueueCreate(8, sizeof(input_event_t))`；不占堆栈，占用约 8 × 16 B |
| 去抖 | 40 ms | 电平连续稳定该时长才认为状态变化 |
| 长按 | 800 ms | 按住期间只上报一次 `INPUT_EV_LONG_PRESS`，抬起不再补发 `CLICK` |
| 双击 | 350 ms | 两次短按间隔小于该值合并为双击，期间首次短按延迟上报 |

所有阈值来自 [`input.toml`](input.toml)，不得在代码里另抄一份。

### 与 `epd_flush()` 阻塞的冲突及处理

`epd_flush()` 单次约 9 s，是全系统最长的阻塞点。`input_task` 独立运行，采样本身不受影响，但这 9 s 内产生的事件会在队列里堆积。处理策略（四条缺一不可）：

1. **生产者永不阻塞**：`input_task` 用非阻塞发送；队列满时丢弃**最旧**事件、保留最新状态。采样任务绝不因面板阻塞而卡住。
2. **按净方向消费**：应用层在一次刷新结束后才重新取事件，翻页类事件按净次数合并——9 s 内连点 5 次只翻 1 页、只做 1 次全刷，避免"9 s 刷一次 × 5"的连锁刷新。
3. **刷新前清空积压**：开始一次渲染前把队列取空并折算成净方向，排队长度永远不会变成额外的刷新延迟。
4. **事件回调里不刷屏**：长按、双击只改模式状态与软件画布内容，全刷仍由应用层在事件处理末尾统一发起一次。面板只支持全刷，刷新次数直接决定寿命与功耗，这条是硬约束。

### 与现有 `main.c` 的关系

现在的 `main.c` 是自驱动的展示循环：`while (1)` 内渲染一页 → `epd_flush()` → `vTaskDelay(PAGE_INTERVAL_MS = 30 s)` → `page = (page + 1) % total`。翻页完全由时间驱动，没有任何人机交互入口。

输入系统落地后，`app_main` 从"定时播放器"改为"事件消费者"：

- **保留**：`epd_init()` / `storage_mount()` / `reader_open_dir()` 的初始化顺序，以及 `NO SD` / `NO BOOK` / `TOO BIG` / `READ ERROR` / `EMPTY` 五条错误页与退避逻辑。
- **删除**：`PAGE_INTERVAL_MS` 与循环末尾的 `vTaskDelay(30 s)`；翻页不再由定时触发。
- **新增**：`input_init()` → `input_register_source(&input_hall_source, &id)` → `input_start()`，随后主任务阻塞在 `input_get_event()` / `xQueueReceive()` 上。
- **重试路径改造**：SD 缺失、书籍缺失的慢重试不再用 `vTaskDelay(SLOW_RETRY_INTERVAL_MS)` 独占主任务，改为带超时的取事件（超时即重试挂载或重扫目录），使"无卡等待"期间仍有输入响应。
- **刷新路径保持单点**：一次事件 → 改 `page`/模式 → `reader_render_page()` → 一次 `epd_flush()`；失败仍沿用 `RETRY_INTERVAL_MS` 退避且不连续重刷。

即：翻页由"每 30 s 自动"变为"事件驱动，按键/磁场触发"。`epd_flush()` 的 9 s 阻塞期间产生的输入由队列吸收，既不丢事件，也不放大刷新次数。

## 线程与阻塞

生产路径目前只有 `app_main` 一个任务。`epd_flush()` 单次约 9 s，SD 页回读还有磁盘延迟，两者都是长阻塞操作，全部串行发生在这个任务里。

已确定的约束：

- 墨水屏（SPI2）与 SD 卡（SPI3）分属不同主机，可以交错访问；同一主机上的设备必须串行。
- 一次 `epd_flush()` 之后到下一个 `vTaskDelay` 之间不追加任何长阻塞工作，否则单页周期会失控，面板也会被拖成连续刷新。
- 引入输入后 `app_main` 从"定时播放器"变成"事件消费者"，任务模型、队列长度与阻塞处理见[输入系统](#输入系统)。在那之前不要在 `app_main` 里再叠第二个长阻塞循环。

## 已知问题

1. **`MagnetDetector` 是悬空 gitlink**：根仓库把 `MagnetDetector` 记录为 mode 160000（子模块），但仓库没有 `.gitmodules`，克隆后会得到一个空目录且 `git submodule` 无法初始化。处理方式二选一：补 `.gitmodules`，或 `git rm --cached MagnetDetector` 后作为普通目录纳入。
*（内容由AI生成，仅供参考）*

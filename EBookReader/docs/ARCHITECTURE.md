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
│   ├── main/
│   │   ├── CMakeLists.txt    # 组件注册：SRCS/REQUIRES
│   │   ├── main.c            # 应用入口 app_main()
│   │   ├── epd_il0376f.c/.h  # 墨水屏驱动 + 软件画布
│   │   ├── font.h            # 8x17 ASCII 点阵表
│   │   ├── sd_card_test.c/.h # MicroSD bring-up 自检
│   │   └── README_IL0376F.md # 墨水屏驱动原始说明（历史文档，已过时）
│   ├── docs/                 # 本文档目录（README/ARCHITECTURE/MODULES/DEVELOPMENT/pin.toml + archive/）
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
    SRCS "main.c" "epd_il0376f.c" "sd_card_test.c"
    INCLUDE_DIRS "."
    REQUIRES freertos esp_driver_gpio esp_driver_spi esp_driver_sdspi sdmmc fatfs vfs esp_rom)
```

分层关系：

| 层 | 文件 | 职责 | 依赖 |
|---|---|---|---|
| 应用层 | `main.c` | 上电自检流程、演示循环、日志汇总 | 两个驱动层模块 |
| 面板驱动层 | `epd_il0376f.c/.h` | SPI2/GPIO 初始化、IL0376F 指令与 LUT、1bpp->2bpp、软件画布、ASCII 绘制、全刷 | `esp_driver_spi` `esp_driver_gpio` `freertos` |
| 存储驱动层 | `sd_card_test.c/.h` | bit-bang 探针、bit-bang 上电、SDSPI 挂载、目录列举、读写校验 | `esp_driver_sdspi` `sdmmc` `fatfs` `vfs` `esp_driver_spi` |
| 资源 | `font.h` | 纯数据点阵表 | 无 |

驱动层不反向依赖应用层，也不互相依赖：墨水屏与 SD 卡在同一 boot 内可以并行初始化。

## 总线与资源分配

具体引脚一律以 [`pin.toml`](pin.toml) 为唯一权威，本文只描述主机归属与电气约束。

| 外设 | 主机 | 时钟 | 信号构成 | 说明 |
|---|---|---|---|---|
| 墨水屏 | `SPI2_HOST` | 由驱动侧配置 | SCK / MOSI(SDA) / CS1 / DC / RST / BUSY | 单向写，无 MISO |
| MicroSD | `SPI3_HOST` | 识别 50 kHz，挂载后由 SDSPI 驱动管理 | CS / SCK / MOSI / MISO | 必须启用 DMA |

两条总线互不重叠，因此 `app_main()` 可以先跑 SD 自检再初始画面板，不需要释放/复用总线。
SD 自检结束时会把 SPI3 总线与挂载点卸载（`esp_vfs_fat_sdcard_unmount` + `spi_bus_free`），不残留状态。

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
 ├─ LOG: 面板型号/尺寸/BUSY 引脚
 ├─ sd_card_selftest(&sd)        # 完整自检，结果写入 sd_card_report_t
 │    ├─ [可选] 裸总线 CMD0 探针（MOSI/MISO 两向都试）
 │    ├─ [可选] bit-bang CMD0/CMD8/ACMD41 上电
 │    ├─ SDSPI 挂载 /sdcard（DMA=SPI_DMA_CH_AUTO）
 │    ├─ 打印卡信息 + 列举根目录
 │    ├─ 写 /sdcard/sd_test.txt 并回读比对
 │    └─ 卸载 + 释放总线
 ├─ LOG: SD summary / SD detail（一行汇总 + 一行映射与上电备注）
 ├─ epd_init()                   # GPIO + SPI2 设备，幂等
 └─ while(1)
      ├─ epd_canvas_clear(false)          # 白底
      ├─ epd_draw_string(x, y, 文本, scale, true)
      ├─ epd_flush()                      # 全刷，约 9 s
      └─ vTaskDelay(30 s)                # 保护面板
```

失败隔离原则：SD 自检的返回值只写日志，不阻塞面板流程；面板刷新失败时打印 BUSY 电平并退避 10 s 重试，不做连续重刷。

## 线程与阻塞

当前所有工作都在 `app_main`（主任务）中串行执行。`epd_flush()` 单次约 9 s、SD 自检含 bit-bang（50 kHz）耗时更长，都属于长阻塞操作。

后续引入业务逻辑时的建议：

- 面板刷新放到独立任务（优先级低、栈 >= 4 KB），避免阻塞输入/文件任务。
- 墨水屏与 SD 卡分属不同 SPI 主机，可以并行；同一主机的设备必须串行。
- 不要在 `app_main` 里再追加长阻塞循环，`app_main` 只做调度与初始化。

## 已知问题

1. **`MagnetDetector` 是悬空 gitlink**：根仓库把 `MagnetDetector` 记录为 mode 160000（子模块），但仓库没有 `.gitmodules`，克隆后会得到一个空目录且 `git submodule` 无法初始化。处理方式二选一：补 `.gitmodules`，或 `git rm --cached MagnetDetector` 后作为普通目录纳入。
*（内容由AI生成，仅供参考）*

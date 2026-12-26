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
│   │   ├── font.h            # 8×17 ASCII 点阵表
│   │   ├── sd_card_test.c/.h # MicroSD bring-up 自检
│   │   └── README_IL0376F.md # 墨水屏驱动原始说明（历史文档）
│   ├── docs/                 # 本文档目录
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
| 面板驱动层 | `epd_il0376f.c/.h` | SPI2/GPIO 初始化、IL0376F 指令与 LUT、1bpp→2bpp、软件画布、ASCII 绘制、全刷 | `esp_driver_spi` `esp_driver_gpio` `freertos` |
| 存储驱动层 | `sd_card_test.c/.h` | bit-bang 探针、bit-bang 上电、SDSPI 挂载、目录列举、读写校验 | `esp_driver_sdspi` `sdmmc` `fatfs` `vfs` `esp_driver_spi` |
| 资源 | `font.h` | 纯数据点阵表 | 无 |

驱动层不反向依赖应用层，也不互相依赖：墨水屏与 SD 卡在同一 boot 内可以并行初始化。

## 总线与资源分配

| 外设 | 主机 | 时钟 | 引脚 | 说明 |
|---|---|---|---|---|
| 墨水屏 | `SPI2_HOST` | 由驱动侧配置 | SCK 14 / MOSI(SDA) 13 / CS1 33 / DC 25 / RST 26 / BUSY 32 | 单向写，无 MISO |
| MicroSD | `SPI3_HOST` | 识别 50 kHz，挂载后由 SDSPI 驱动管理 | CS 5 / SCK 18 / MOSI 23 / MISO 19 | 需 DMA |

两条总线互不重叠，因此 `app_main()` 可以先跑 SD 自检再初始画面板，不需要释放/复用总线。
SD 自检结束时会把 SPI3 总线与挂载点卸载（`esp_vfs_fat_sdcard_unmount` + `spi_bus_free`），不残留状态。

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

- 面板刷新放到独立任务（优先级低、栈 ≥ 4 KB），避免阻塞输入/文件任务。
- 墨水屏与 SD 卡分属不同 SPI 主机，可以并行；同一主机的设备必须串行。
- 不要在 `app_main` 里再追加长阻塞循环，`app_main` 只做调度与初始化。

## 已知问题

1. **`MagnetDetector` 是悬空 gitlink**：根仓库把 `MagnetDetector` 记录为 mode 160000（子模块），但仓库没有 `.gitmodules`，克隆后会得到一个空目录且 `git submodule` 无法初始化。处理方式二选一：补 `.gitmodules`，或 `git rm --cached MagnetDetector` 后作为普通目录纳入。
2. **`.vscode/settings.json` 里是 Windows 路径**（`C:\esp\v6.1.1\esp-idf`、`COM3`）；在 macOS 上开发时需改为 `/Users/<user>/.espressif/v6.1/esp-idf` 与 `/dev/cu.*`，该文件属于本地环境配置，切换机器后按需改。macOS 侧的原始取值记录在 `DEVELOPMENT.md`。
3. **`main/README_IL0376F.md` 部分描述已过时**（例如写的是 "Hello World" + 2 倍缩放，当前 `main.c` 为 `ABCDEFG HIJKLMN` + 1 倍缩放）；以 `MODULES.md` 和代码为准。
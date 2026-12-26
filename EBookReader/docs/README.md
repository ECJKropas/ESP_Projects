# EBookReader 文档索引

本目录是 EBookReader（ESP32 墨水屏阅读器）正式开发的文档入口。所有文档以**当前 master 分支代码**为准，历史结论见 `BRANCHES.md` 与 `BRINGUP_NOTES.md`。

## 目录

| 文档 | 内容 | 面向 |
|---|---|---|
| [ARCHITECTURE.md](ARCHITECTURE.md) | 仓库结构、组件划分、总线资源分配、启动流程 | 全部开发者 |
| [MODULES.md](MODULES.md) | 每个模块的公开 API 与调用示例（墨水屏、SD 卡、字库） | 应用层开发 |
| [BOARD_WIRING.md](BOARD_WIRING.md) | 引脚定义（以 `pin.toml` 为权威）、供电要求、GPIO 禁区 | 硬件/驱动联调 |
| [BRINGUP_NOTES.md](BRINGUP_NOTES.md) | 墨水屏与 SD 卡的点亮/排障根因记录 | 排障、回归验证 |
| [BRANCHES.md](BRANCHES.md) | 各分支做了什么、合并进 master 的方式与结论 | 追溯历史 |
| [DEVELOPMENT.md](DEVELOPMENT.md) | 构建、烧录、串口、环境配置、常见坑 | 新环境搭建 |
| [pin.toml](pin.toml) | 硬件引脚清单（**唯一权威来源**，改硬件前先改这里） | 硬件/代码同步 |
| [2026-12-19-*.txt](.) | SD 卡 bring-up 的原始串口日志，排障证据 | 排障参考 |

## 快速开始

```bash
cd EBookReader
idf.py set-target esp32
idf.py build
idf.py -p <PORT> flash monitor
```

上电后串口会依次出现：

1. `SD_TEST` 标签的 MicroSD 自检日志（总线探测 → bit-bang 上电 → SDSPI 挂载 → 读写校验 → 卸载）
2. `EPD_TEST` 标签的墨水屏日志（初始化 → 绘制演示文本 → 全刷，之后每 30 s 一次）
3. 汇总行 `SD summary: bus_ok=... card_ready=... mounted=... write_read=... err=...`

## 现状速览

| 模块 | 状态 | 说明 |
|---|---|---|
| 墨水屏 WF0213T1PCZ04 / IL0376F | 可用 | 104×212 单色，SPI2，全刷约 9 s，软件画布 + ASCII 字库 |
| MicroSD（SDSPI） | 可用 | SPI3，需卡座 5V/VIN 供电，DMA 必须开启 |
| 字库 `font.h` | 可用 | 8×17 ASCII 0x20–0x7E，单/双倍缩放 |
| SparkFun SSD168x C++ 方案 | 已归档 | 见 `../experiments/epaper_sparkfun/`，不参与默认构建 |
| 阅读器业务逻辑（文件浏览、翻页、排版） | 未开始 | 后续开发主线 |
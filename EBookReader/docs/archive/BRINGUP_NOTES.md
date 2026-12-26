# Bring-up 排障记录（根因归档）

> **历史归档，不再随代码更新。** 本文只记录"当时为什么"；当前做法见 [../ARCHITECTURE.md](../ARCHITECTURE.md)、[../MODULES.md](../MODULES.md)、[../DEVELOPMENT.md](../DEVELOPMENT.md)，引脚见 [../pin.toml](../pin.toml)。

记录两个模块从"点不亮"到"稳定工作"的根因结论，避免后续重复走弯路。

---

## 一、MicroSD（SDSPI）：两个根因叠加

### 现象时间线

| 阶段 | 现象 |
|---|---|
| 硬件 SPI 首次 CMD0 | 返回 `0x09`（CRC 错），试遍 256 种 CRC 字节无效，需发 `0xBE` 才能恢复 |
| bit-bang 上电 | 卡停在 ACMD41 idle 1800 轮，`R1` 始终 `0x01`，从不 READY |
| 断电量测 | CMD0/CMD8 稳定正常（`00 00 01 AA`），一进 ACMD41 后 `round 0` 应答 `0x01/0x01`，`round 1` 起 CMD55/CMD41 全部 `0xFF`（MISO 无人驱动），需 CMD0 才能唤醒 → 典型 brown-out 签名 |
| 改接 5V 后 | 卡立即 READY（bit-bang 2 轮、raw 1 轮） |
| 改接 5V 后挂载 | 报 `ESP_FAIL`，日志 `sdspi_host_start_command: cmd=17 error=0x102` |

期间排除的变量（**均非根因**，不要再花时间在这上面）：CS-low 前导字节数量、ACMD41 的 OCR 参数（`0x40000000`/`0`/`0x40FF8000`）、SPI 采样模式（全 4 种）、DMA 通道选择、上拉电阻、引脚映射、`CMD1` 替代路径、任务看门狗。

### 根因 1：卡座供电不足（硬件）

卡座为 AMS1117 稳压模块，**需要 5V 输入**。接 3.3V 时稳压器压差不够，初始化大电流瞬间电压跌落，卡复位 → ACMD41 永远无法离开 idle。

修复：SD 卡座 VCC 改接 **VIN (5V)**。接上后卡立刻 READY，无需任何软件改动。

### 根因 2：SPI 禁用 DMA 导致扇区读写超限（软件）

`spi_bus_initialize(host, &bus_cfg, SPI_DMA_DISABLED)` 会把总线 `max_transfer_sz` 限制为 `SOC_SPI_MAXIMUM_BUFFER_SIZE`（ESP32 = 64 字节）。而 SD 读扇区 CMD17 需要 514 字节事务（6 字节命令 + 512 字节数据），被 `spi_device_transmit` 以 `ESP_ERR_INVALID_ARG (0x102)` 拒绝 → 挂载失败。

修复：改 `SPI_DMA_CH_AUTO`（commit `7855f40`）。

### 最终验证通过

```
bit-bang: 2 轮 READY, CMD17 sector 0 OK
mount: SD01G, 根目录 3 项
write/read: /sdcard/sd_test.txt PASSED
SD summary: bus_ok=1 card_ready=1 mounted=1 write_read=1 err=ESP_OK
```

### 回归检查清单

已迁至 [../DEVELOPMENT.md](../DEVELOPMENT.md)，此处不再保留副本。

---

## 二、墨水屏（WF0213T1PCZ04 / IL0376F）

### 现象与处理

| 现象 | 结论/处理 |
|---|---|
| BUSY 一直不高 | BUSY 接 GPIO32 有内部上拉；代码保留 `EPD_PIN_BUSY < 34` 守卫，改到 34–39 自动关内部上拉。早期专门有 `main_busy_pullup_test.c.bak` 验证 |
| 图案方向/位置不对 | 控制器要求竖屏 104×212 原生布局，而阅读场景需要横屏 212×104，驱动内部做 `xP = y`、`yP = 211 - x` 映射，画图 API 只用横屏坐标 |
| 位图黑白反了 | 与卖家样例一致：位值 **0 = 黑**、1 = 白。`epd_show_bitmap(bmp, invert)` 提供反相开关 |
| 刷新超时 | 卖家原始参数 `power_on_time=20 ms`、`full_refresh_time=7500 ms` 过于乐观；驱动放宽到上电 1 s、刷新 12 s 上限，实测全刷约 9 s |
| 引脚冲突 | SDA 原与无源蜂鸣器共用 GPIO13，蜂鸣器拆除后释放 |
| 面板不响应/花屏 | 检查是否误接 5V（面板只接受 3.3V），以及 DC/RST 是否与 CS 混淆 |

### 结论

墨水屏路径本身没有遗留故障，`main.c` 上电后能稳定输出 `ABCDEFG HIJKLMN`（1 倍缩放，居中），每 30 s 全刷一次。

### 另一条技术路线（已归档）

`epaper-check` 分支用 SparkFun SSD168x Arduino 风格 C++ 库驱动同款面板，`begin()` 握手成功，代码归档在 `experiments/epaper_sparkfun/`。它验证了硬件 SPI 链路可用，但没有画布/字库/中文排版能力，因此不作为主线。

---

## 三、工程侧遗留问题

| 问题 | 处理 |
|---|---|
| `build_sd/`、`build_sd_local/` 等 200 个构建产物曾被跟踪 | `e9539db` 加入 `.gitignore` 的 `build_*/` 并 `git rm --cached`，本地文件保留 |
| `idf_py_stdout_output_*` / `idf_py_stderr_output_*` 日志文件 | 属于构建日志，随 `build_*/` 一起忽略 |
| `docs/2026-12-19-12-35.txt` 等串口原始日志 | 作为排障证据保留在 `docs/`，不再新增同类原始 dump |
| 无意义提交信息（`？`、`10`、`9`、`Nothing`、`Failed with code:`） | 历史保留，不重写；后续提交统一用 `feat/fix/docs/test/chore(scope): 描述` |
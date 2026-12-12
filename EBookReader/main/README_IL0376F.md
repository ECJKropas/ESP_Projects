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
| CS1 | GPIO27 | 片选 |
| BUSY | GPIO34 | 忙标志，低电平=忙，高电平=空闲 |
| CS2 | 不连接 | — |

引脚宏定义在 `main/epd_il0376f.h`，可在编译时用 `-DEPD_PIN_xxx` 覆盖；`docs/pin.toml` 为只读硬件基准，不改动。

**注意**：GPIO34 属于仅输入引脚（34–39），没有内部上拉。驱动在 `EPD_PIN_BUSY < 34` 时才请求内部上拉，接在 GPIO34 时依赖驱动板上的外部上拉电阻。

## 文件

| 文件 | 作用 |
|---|---|
| `main.c` | 应用入口：初始化面板 → 发送诊断图案 → 全刷 → 每 30 s 重复一次 |
| `epd_il0376f.c/.h` | IL0376F 驱动：SPI/GPIO 初始化、8 张 15 字节 LUT、1bpp→2bpp 转换、全刷与掉电 |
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

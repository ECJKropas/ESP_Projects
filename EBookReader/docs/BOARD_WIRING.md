# 硬件与接线

`docs/pin.toml` 是**唯一权威引脚来源**。任何改线都先改它，再同步代码宏，不允许只改其中一边。

## 墨水屏驱动板 [EInkDriverBoard]

面板 WF0213T1PCZ04，104×212 单色，驱动 IC 标称 IL0376F。

| 驱动板 | ESP32 | 说明 |
|---|---|---|
| GND | GND | — |
| 3V3 | 3V3 | **严禁 5V** |
| SCK | GPIO14 | SPI2 SCK |
| SDA | GPIO13 | SPI MOSI（**不是 I2C**）。原蜂鸣器已拆除，不再冲突 |
| RST | GPIO26 | 复位 |
| DC | GPIO25 | 数据/命令选择 |
| CS1 | GPIO33 | 片选 |
| BUSY | GPIO32 | 低 = 忙，高 = 空闲（内部上拉可用） |
| CS2 | 不接 | — |

## MicroSD 卡座 [MicroSDReader]

| 卡座 | ESP32 | 说明 |
|---|---|---|
| CS | GPIO5 | 片选 |
| SCK | GPIO18 | SPI3 SCK |
| MOSI | GPIO23 | 主机出 |
| MISO | GPIO19 | 主机入 |
| VCC | **VIN (5V)** | 卡座为 AMS1117 稳压模块，**必须 5V 输入**，接 3.3V 会初始化失败 |
| GND | GND | — |

`sd_card_test.h` 注释中提到"探针显示实际是 MOSI=23 / MISO=19（VSPI 分配），两套映射都会试"，这是历史记录：早期 `pin.toml` 曾写成 CS25/SCK27/MOSI32/MISO33，与实测有效接线不符，现已统一为上面的 VSPI 组合。

## GPIO 使用禁区

| 约束 | 原因 |
|---|---|
| GPIO34–39 **只能输入** | 内部无输出驱动，做 SCK/CS/MOSI 会在 `spi_bus_initialize` 报 `sclk not valid` 并无限重启；同时无内部上拉，做 BUSY 需外部上拉 |
| 避开 **GPIO12** 做 SD 信号线 | 它是启动配置脚 MTDI，上电被拉高会把 flash 电压选成 1.8V，导致烧录失败 |
| GPIO6–11 | 接内部 SPI flash，禁用 |
| GPIO0/2/15 | 启动模式与启动日志相关，占用需谨慎（会影响进入下载模式） |

当前使用的 GPIO：13、14、25、26、32、33（面板）+ 5、18、19、23（SD），互不冲突，也无禁区占用。

## 供电

- 面板 3.3V，电流小。
- SD 卡座 5V（VIN），峰值电流大。**这是 bring-up 期间最大的坑**：3.3V 供电时卡会在 ACMD41 阶段掉线并需要 CMD0 唤醒，现象极像 SPI 时序问题。详见 [BRINGUP_NOTES.md](BRINGUP_NOTES.md)。
- 若换板后卡座无 5V 可用，替代方案是就近在卡座 VCC/GND 并 10 µF + 100 nF 去耦，优先解决瞬态跌落。

## 总线拓扑

```
ESP32
├── SPI2_HOST ── 面板（单向写：SCK/MOSI/CS，加 DC/RST/BUSY 三根控制线，无 MISO）
└── SPI3_HOST ── MicroSD（CS/SCK/MOSI/MISO，需 DMA）
```

两条主机独立，因此不需要在面板与 SD 之间切换总线，可以同一次启动内依次初始化。
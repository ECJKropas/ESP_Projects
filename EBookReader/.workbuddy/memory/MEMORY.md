# 项目长期备忘

## 引脚配置
- **最精确的 pin 位置一律从 `docs/pin.toml` 读取**，不要凭 `main.c` 里的旧宏定义或其他猜测判断。
- 当前 `[MicroSDReader]`（已同步为实测有效的 VSPI 组合）：CS = GPIO5、SCK = GPIO18、MOSI = GPIO23、MISO = GPIO19；卡座 VCC 必须接 **VIN(5V)**（AMS1117 稳压卡座，3.3V 输入会导致 ACMD41 阶段掉线）。
- 历史无效配置（2026-12-04 版）：CS = GPIO34、SCK = GPIO35、MOSI = GPIO32、MISO = GPIO33。**这组配置无效**：GPIO34/35 只能输入，不能做 SCK/CS。
- 改 pin 时先改 `docs/pin.toml`，再同步代码中的 `PIN_MOSI` / `PIN_MISO` / `PIN_CLK` / `PIN_CS`。
- 避开 GPIO12 作 SD 卡信号线：它是启动配置脚 MTDI，接 SD 卡时上电被拉高，会把 flash 电压选成 1.8V 导致烧录失败。
- ESP32 GPIO34~39 只能作输入，不能当 SPI 的 SCK/CS/MOSI 等输出脚；用 GPIO35 作 SCK 会在 `spi_bus_initialize` 报 `sclk not valid` 并无限重启。

## 环境
- ESP-IDF 位于 `/Users/cjkim/.espressif/v6.1/esp-idf`，`idf.py` 在 `tools/idf.py`；需先 `source .../export.sh` 才能用。
- 目标芯片 `esp32`，烧录串口 `/dev/cu.usbserial-10`。

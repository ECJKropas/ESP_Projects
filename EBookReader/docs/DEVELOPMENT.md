# 开发环境与构建

## 一、环境要求

| 项 | 值 |
|---|---|
| 框架 | ESP-IDF v6.1（本机路径 `/Users/cjkim/.espressif/v6.1/esp-idf`；Windows 曾用 `C:\esp\v6.1.1\esp-idf`） |
| 目标芯片 | `esp32` |
| 烧录串口 | macOS `/dev/cu.usbserial-10`；Windows `COM3`（以设备管理器实际为准） |
| 构建系统 | CMake ≥ 3.16 + idf.py |

先激活环境：

```bash
# macOS / Linux
source /Users/cjkim/.espressif/v6.1/esp-idf/export.sh
# Windows
C:\esp\v6.1.1\esp-idf\export.bat
```

## 二、构建与烧录

```bash
cd EBookReader
idf.py set-target esp32        # 只需执行一次（会生成/覆盖 sdkconfig）
idf.py build
idf.py -p <PORT> flash monitor
```

- 退出 monitor：`Ctrl+]`
- 只看日志不烧录：`idf.py -p <PORT> monitor`
- 清理：`idf.py fullclean`（会删 build 目录，慎用；普通改动用 `idf.py build` 增量即可）

## 三、仓库与提交

- **git 根目录在 `ESP_Projects/`，不是 `EBookReader/`**。所有 git 命令在根目录执行。
- 远端：`https://github.com/ECJKropas/ESP_Projects.git`
- 需要代理时（本机系统代理 `127.0.0.1:7890`）：`git -c http.proxy=http://127.0.0.1:7890 fetch/push`
- 构建产物不入库：`.gitignore` 已忽略 `build_*/`、`sdkconfig.old`、`*.bin`、`*.elf`、`*.map`

提交信息规范：

```
feat(sdcard): 常驻挂载接口
fix(epd): 修正横向映射边界
docs: 补充模块调用说明
test(epd): 增加灰度图案
chore: 忽略 build_local/
```

## 四、常见问题

| 问题 | 原因/处理 |
|---|---|
| 烧录失败、串口无响应 | 检查是否占用 GPIO12（MTDI 会被拉高导致 flash 电压 1.8V）；按住 BOOT 再复位进入下载模式 |
| `sclk not valid` 或无限重启 | SCK/CS 落到了 GPIO34–39（仅输入），换到输出可用脚 |
| SD 挂载 `ESP_ERR_INVALID_ARG (0x102)` on CMD17 | SPI 用了 `SPI_DMA_DISABLED`，改 `SPI_DMA_CH_AUTO` |
| SD 初始化卡在 ACMD41 | 卡座未接 5V/VIN（AMS1117 稳压卡座） |
| 面板刷新超时 | 先确认供电 3.3V、DC/RST/CS 未混淆；全刷正常耗时约 9 s |
| 面板显示内容旋转/错位 | 画图只用横屏 212×104 坐标，驱动内部做竖屏映射，不要自己再转动 |
| `idf.py set-target` 后配置丢失 | 每次 `set-target` 会重写 `sdkconfig`，自定义配置需重设或备份 `sdkconfig.defaults` |
| VS Code 提示 IDF 路径不存在 | `.vscode/settings.json` 是机器本地配置，换机后按实际 IDF 路径修改 |

## 五、调试手段

- 日志级别：`idf.py -p <PORT> monitor` 下按 TAG 过滤，运行期也可 `esp_log_level_set("storage", ESP_LOG_DEBUG)`。各模块 TAG：`EBOOK`（应用主流程）、`IL0376F`（面板驱动）、`storage`（常驻存储）、`reader`（分页渲染）、`SD_TEST`（台架自检，生产路径不出现）。
- 构建日志文件 `build/log/idf_py_stdout_output_*` 属于临时产物，不要提交。
- 串口原始 dump 归档在 `docs/2026-12-19-*.txt`，仅作历史证据，勿再堆积新 dump（新问题的根因结论追加到 [archive/BRINGUP_NOTES.md](archive/BRINGUP_NOTES.md)）。
## 六、硬件回归清单

换板、换卡、改线之后按序确认；根因背景见 [archive/BRINGUP_NOTES.md](archive/BRINGUP_NOTES.md)，引脚以 [`pin.toml`](pin.toml) 为准。

| 步骤 | 确认项 |
|---|---|
| 1 | 卡座 VCC 是否 5V/VIN（不是 3.3V） |
| 2 | `spi_bus_initialize` 是否仍用 `SPI_DMA_CH_AUTO` |
| 3 | SCK/CS 是否落在输出可用 GPIO（不是 GPIO34–39、不是 GPIO12） |
| 4 | 日志判读：`bus_ok=0` 先查线序与焊接；`bus_ok=1` 但 `card_ready=0` 先查供电 |
| 5 | 面板侧：3.3V 供电、DC/RST/CS 未混淆、全刷约 9 s 属正常 |
| 6 | 阅读链路：开机后应依次出现 `SD mounted at /sdcard` → `book <path>: N pages` → `page i/N shown (title|body)` |
| 7 | 中文页：正文汉字正常显示；个别字空白说明该码位不在 `zh_cn_font` 表内（被跳过且不占列），不是面板故障 |

期望的通过日志：

生产路径（`app_main`）的期望日志：

```
SD mounted at /sdcard: XXXXXXXX 7620 MiB
book /sdcard/ebook/BallLightning.txt: 431 pages
page 1/431 shown (title)
page 2/431 shown (body)
```

台架自检（手动调用 `sd_card_selftest()`）的期望日志：

```
SD summary: bus_ok=1 card_ready=1 mounted=1 write_read=1 err=ESP_OK
```

## 七、分支与提交约定

- 主干是 `master`，当前全部开发都在 `master` 上推进；特性分支只作短生命周期用（`feat/reader-ui`、`feat/input`），合并后即删。
- 历史分支 `sd-test`、`epaper-check`、`epaper-il0376f-test`、`integrate_all`、`reset_and_check` 均已并入 `master`，只作追溯保留，不要在其上继续开发；来龙去脉见 [archive/BRANCHES.md](archive/BRANCHES.md)。
- 提交信息：`feat|fix|docs|test|chore(scope): 描述`，避免 `？`、`10` 这类无信息量的信息。
- 当前进度：常驻存储层（`storage`）与「文件 → 分页 → 画布渲染」链路（`reader`）已落地，中文以 16×16 点阵 blob 内嵌。
- 下一步：输入系统（`input` / `input_hall`）落地——结构已定、代码未写，设计见 [ARCHITECTURE.md](ARCHITECTURE.md#输入系统)，API 草案与 `main.c` 改造点见 [MODULES.md](MODULES.md#6-输入系统-input--input_hall草案未实现)。

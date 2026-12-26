# 分支历史与合并记录

本文件说明仓库里出现过的每条分支做了什么、最终如何进入 master。

## 一、当前分支状态（整合完成后）

| 分支 | commit | 与 master 关系 | 是否已并入 master | 建议 |
|---|---|---|---|---|
| `master` | `50827de` | 远端 origin/master 之上 37 个 commit | — | **开发主线** |
| `integrate_all` | `50827de` | 与 master 同点 | 已并入 | 合并用临时分支，可删 |
| `epaper-il0376f-test` | `c627efd` | master 祖先 | 是 | 保留作里程碑标记 |
| `reset_and_check` | `3a0a89e` | master 祖先 | 是 | 内容已在 master，可删 |
| `epaper-check` | `bd954b5` | 旧分支（SparkFun 路线） | 是（内容已归档到 `experiments/`） | 可删 |
| `sd-test` | `4df2558` | 旧分支，领先远端 3 / 落后 25 | 是（内容已并入，调试提交也一并合入） | **不建议继续用**，后续在 master 上开发 |
| `origin/sd-test` | `7855f40` | 远端 | 是 | 远端可删 |

> 注：本地 `sd-test` 分支的 3 个额外 commit（`4df2558` 加大日志级别并追踪 R1、`bb1606c`、`2b48722` 两条未完成提交）属于排障期调试残留，已被一并合入 master。它们没有破坏功能，但后续如需清理可在 master 上做一次 `docs/`/日志级别的整理提交，而不是重写历史。

## 二、各分支内容说明

### 1. `epaper-il0376f-test` / `origin/master`（`c627efd`，2026-12-12 之前）
墨水屏主线基线。commit 说明为 `Test Epaper All OK! Very Good`。
内容：IL0376F 驱动 `epd_il0376f.c/.h`、8×17 ASCII 字库 `font.h`、测试图案、`README_IL0376F.md`，`main.c` 跑面板自检。

### 2. `epaper-check`（2026-12-12，`fc1659f`…`bd954b5`，6 个 commit）
另一条面板技术路线：**SparkFun SSD168x Arduino 风格 C++ 库**。

- `fc1659f You know what?` / `3ae3457 change pin` / `1a50d56 rewrite main` / `1b38371 test1` / `c7f3a4e 9` / `b2c11ae 10` / `bd954b5 ？`
- `main/main.cpp`（60 行）：`SPI2_HOST`，CS 27 / DC 25 / RST 26 / BUSY 34，`setDisplayWidth(200)`、`setDisplayHeight(200)`，`begin()` 返回 true 即握手成功
- `main/idf_component.yml` 引入 `sparkfun/sparkfun_ssd168x_library`，`main/CMakeLists.txt` 用 C++ 且设 `IDF_COMPONENT_OVERWRITE_MANAGED_COMPONENTS=1`
- 该分支 `main/` 只有 `main.cpp`，**没有** IL0376F 驱动和 SD 模块

**合并方式**：master 保留 C 版 IL0376F 主干（不引入 Arduino 依赖、不改组件语言），该分支的 `main.cpp` 与 `idf_component.yml` 原样归档到 `experiments/epaper_sparkfun/`，`dependencies.lock` 不引入 sparkfun 依赖。

### 3. `sd-test` / `origin/sd-test`（2026-12-26，26 个 commit）
MicroSD bring-up 的完整实验链，从"卡完全不响应"到"通过"。

| 阶段 | 代表性提交 | 做了什么 |
|---|---|---|
| 起点 | `7855f40 fix(sdcard): Enable SPI DMA...` | 恢复 CS 低电平前导 + 同步引脚映射（`f7d3c08`） |
| 工程清理 | `e9539db chore(git): Ignore and untrack ESP-IDF build directories` | `.gitignore` 加 `build_*/`，`git rm --cached` 移除 200 个构建产物 |
| 记录 | `b153410 docs(memory): Record power-cycle verification and git cleanup` | 断电量测结论入档 |
| 实验主体 | `9d0bc22`…`93b2d21`（约 20 个 `test(sdcard):` 提交） | 依次排查：SPI3+DMA、50 kHz 降速、命令阶段关 DMA、原始命令帧、原生总线上拉、TX/RX 缓冲分离、SPI mode 1、4 种采样模式扫描、CMD0 CRC 全扫、SD idle GPIO 状态、CS 释放后补时钟、ACMD41 去 HCS 重试、bit-bang 后读扇区 0、CMD1 探测、看门狗喂狗修正 |
| 人工检查点 | `91b7ea5`、`93b2d21`（`ckpt(...)`） | 阶段性快照 |
| 结论 | `7855f40` 之后与 `.workbuddy/memory/2026-12-26.md` | 双根因：卡座需 5V + 禁用 DMA 导致 514 字节事务被拒 |

这 26 个提交大多是开关式的实验性改动，最终以 `sd_card_test.c` 里保留的宏（`SD_RUN_BB_DIAGNOSTIC` / `SD_NATIVE_ONLY` / `SD_RAW_SPI_DIAGNOSTIC`）作为诊断能力沉淀下来。根因细节见 [BRINGUP_NOTES.md](BRINGUP_NOTES.md)。

### 4. `master` 自身领先 origin/master 的 2 个提交（`fb7a926`、`fadb16f`）
在 SD 分支之外对 `main.c` / `main/CMakeLists.txt` 的整合改动：把 IL0376F 面板与 SD 自检放进同一个 `app_main`（面板 SPI2、SD SPI3，互不冲突），`REQUIRES` 增加 `esp_driver_sdspi`、`sdmmc`、`fatfs`、`vfs`。

### 5. `reset_and_check`（`3a0a89e test1-1929`，2026-12-12）
`epaper-check` 之后的检查点分支，内容已被 master 覆盖（它是 master 的祖先），无需再处理。

## 三、本次整合执行记录（2026-12-26）

在 master（`fadb16f`）基础上：

1. 从远端拉取全部分支（`http.proxy=http://127.0.0.1:7890`），重建 `refs/remotes/origin/*`
2. `4387547` 合并 `origin/sd-test`（--no-ff）：带入 SD 双根因修复与实验历史
3. `ebb2395` 合并本地 `sd-test`（--no-ff）：带入 3 个调试提交，构建目录未入库
4. `50827de` 合并 `epaper-check`（--no-ff）：冲突处理为"主干保留 C 驱动 + main.cpp/idf_component.yml 归档到 experiments/"，`dependencies.lock` 保持主干版本
5. `master` 快进到 `50827de`，全部历史分支均成为 master 祖先
6. 新增本 `docs/` 文档集

冲突处理原则：**面板驱动以 C 版 IL0376F 为主线**（有画布、字库、全刷封装，可支撑阅读器业务），SparkFun 路线只作归档参考，不让第三种面板框架和 Arduino 依赖污染主干构建。

## 四、后续开发建议

1. **统一在 master 上开发**，用短生命周期的特性分支（`feat/reader-ui`、`feat/fatfs-storage`、`feat/book-parser`），合并后即删。
2. 远端清理：`origin/sd-test`、`origin/epaper-check` 已并入 master，可 `git push origin --delete` 移除，避免再被误 fetch 回来混淆。
3. `integrate_all` 临时分支可删。
4. 提交规范：`feat|fix|docs|test|chore(scope): 描述`，不要再用 `？`、`10` 这类信息量零的提交信息。
5. 下一步业务切入点：把 `sd_card_selftest()` 里的"挂载 + 目录列举"改造成常驻存储层（保留 `sdmmc_card_t*` 不卸载），再接"文件 → 文本流 → 分页 → 画布渲染"的阅读链路。
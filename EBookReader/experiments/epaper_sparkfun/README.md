# experiments/epaper_sparkfun — 归档实验

来源：`epaper-check` 分支（2026-12-12）。用 SparkFun SSD168x Arduino 风格 C++ 库驱动面板，验证硬件 SPI 链路握手成功。

## 文件

| 文件 | 说明 |
|---|---|
| `main.cpp` | 原 `EBookReader/main/main.cpp`，60 行。`SPI2_HOST`，CS 27 / DC 25 / RST 26 / BUSY 34，`setDisplayWidth(200)` / `setDisplayHeight(200)`，`begin()` 返回 true 即握手成功 |
| `idf_component.yml` | 原 `main/idf_component.yml`，声明 `sparkfun/sparkfun_ssd168x_library` |

## 为什么不在主干

- 主干面板驱动为 C 版 `epd_il0376f.c/.h`：带 212×104 横屏画布、8×17 ASCII 字库、全刷封装，可直接支撑阅读器业务。
- SparkFun 路线是 C++ + Arduino 依赖，只有底层刷屏能力，没有画布与排版，且会让 `main` 组件变成 C++ 并引入 `IDF_COMPONENT_OVERWRITE_MANAGED_COMPONENTS=1`。
- 因此把该分支代码原样归档在此，**不参与默认构建**（不在 `main/CMakeLists.txt` 的 SRCS 内，`idf_component.yml` 也不在组件扫描目录）。

## 如何使用这份归档

若要重新验证该路线：

1. 新建独立组件（例如 `components/epaper_sparkfun/`），把 `main.cpp` 与 `idf_component.yml` 放进去；
2. 该组件 `CMakeLists.txt` 使用 `idf_component_register(SRCS "main.cpp" INCLUDE_DIRS ".")` 并在 `idf_build_set_property(COMPONENT_REQUIRES_COMMON ...)` 中包含所需依赖；
3. 由 `main` 的 `app_main()` 调用该组件暴露的 `epaper_sparkfun_demo()`；
4. 保留主干 IL0376F 驱动不动，避免两套框架同时初始化 SPI2。

## 已知注意点

原始 `main.cpp` 使用 BUSY = GPIO 34（仅输入脚、无内部上拉），而当前 `docs/pin.toml` 的 `[EInkDriverBoard]` 权威值是 BUSY = GPIO32。若复用该代码，先按 `pin.toml` 改引脚。
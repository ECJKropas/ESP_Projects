---
AIGC:
    Label: "1"
    ContentProducer: 001191440300708461136T1XGW3
    ProduceID: 9402c18aa37537e73c8147051d320866_1cf5452b012711f2b8f452540038ca45
    ReservedCode1: hBfK5sJvhn1aC5tQE+r19jM65WvSejjcnwlnz9CE2JS3XwjoA6UIg0dq+s8dnD2VKcx2J14qtvllr8VdVdNOceEGFv9TFmBXOqEqPqJwkHR3DBuICD8ON6/aW80EHQcCUpyZ7h59mw+b1gRcqigG53CQS6Nq+0yR5XKH9H1UR18HJ6sRgMygZDRKb3U=
    ContentPropagator: 001191440300708461136T1XGW3
    PropagateID: 9402c18aa37537e73c8147051d320866_1cf5452b012711f2b8f452540038ca45
    ReservedCode2: hBfK5sJvhn1aC5tQE+r19jM65WvSejjcnwlnz9CE2JS3XwjoA6UIg0dq+s8dnD2VKcx2J14qtvllr8VdVdNOceEGFv9TFmBXOqEqPqJwkHR3DBuICD8ON6/aW80EHQcCUpyZ7h59mw+b1gRcqigG53CQS6Nq+0yR5XKH9H1UR18HJ6sRgMygZDRKb3U=
---

# EBookReader 文档索引

EBookReader 是 ESP32 墨水屏阅读器工程。本目录是唯一文档入口，内容以 **master 分支代码**为准。

## 文档清单

| 文档 | 管什么 | 面向 |
|---|---|---|
| [ARCHITECTURE.md](ARCHITECTURE.md) | 仓库结构、组件划分、总线与硬件约束、启动流程、线程模型 | 全部开发者 |
| [MODULES.md](MODULES.md) | 模块公开 API 与调用示例（墨水屏、常驻存储、SD 自检、分页渲染、字库、输入草案） | 应用层开发 |
| [DEVELOPMENT.md](DEVELOPMENT.md) | 环境、构建、烧录、常见问题、调试手段、硬件回归清单 | 新环境搭建、排障 |
| [pin.toml](pin.toml) | 引脚清单 | 硬件/代码同步 |
| [input.toml](input.toml) | 输入事件阈值（去抖/长按/双击，草案） | 输入系统落地时对齐 |
| [archive/BRINGUP_NOTES.md](archive/BRINGUP_NOTES.md) | 排障历史：根因与结论（冻结，只追加结论） | 追溯/回归 |
| [archive/BRANCHES.md](archive/BRANCHES.md) | 分支合并历史（冻结，不再维护） | 追溯历史 |
| `2026-12-19-*.txt` | SD 卡 bring-up 原始串口日志（历史证据） | 排障参考 |
| `945853b4577f3ca5cc3666c6216d4cd3.jpeg` | 硬件接线实拍（bring-up 证据） | 接线核对 |

## 单一事实源

维护文档前先看这张表：同一事实只在一个地方写，其他地方链接过去。

| 事实 | 唯一来源 |
|---|---|
| 引脚、接线 | [`pin.toml`](pin.toml) |
| 输入事件阈值（去抖/长按/双击） | [`input.toml`](input.toml) |
| 模块 API、调用示例 | [MODULES.md](MODULES.md) |
| 仓库结构、组件分层、总线、启动流程、线程模型、硬件约束 | [ARCHITECTURE.md](ARCHITECTURE.md) |
| 环境、构建、烧录、FAQ、常见坑 | [DEVELOPMENT.md](DEVELOPMENT.md) |
| 排障历史根因 | [archive/BRINGUP_NOTES.md](archive/BRINGUP_NOTES.md)，只读 |
| 分支合并历史 | [archive/BRANCHES.md](archive/BRANCHES.md)，只读 |

原则：**活跃文档只写"当前怎么做"，历史文档只写"当时为什么"；任何具体引脚、命令、状态表只出现一次，其他地方用链接。**

## 现状

墨水屏（WF0213T1PCZ04 / IL0376F）与 MicroSD（SDSPI）均已可用。`app_main` 已跑通完整阅读链路：常驻挂载 SD → 扫描 `/sdcard/ebook` 建页索引 → 流式回读分页 → 画布排版 → 全刷，中文以预编译 16×16 点阵 blob 内嵌，单页停留 30 s 后自动翻页。失败路径（无卡/无书/超限/读错/空书）画错误页并慢退避，不重启。**输入（霍尔翻页）目前只有设计，代码未落地**，见 [ARCHITECTURE.md](ARCHITECTURE.md#输入系统)。构建与烧录见 [DEVELOPMENT.md](DEVELOPMENT.md)。
*（内容由AI生成，仅供参考）*

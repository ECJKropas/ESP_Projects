/*
 * input_source.h - 输入源（source）接口。
 *
 * 一个「输入源」= 一块硬件产生的原始输入（霍尔按键、旋钮、触摸…）。
 * 源只负责两件事：把 GPIO/外设变成事件，并把事件交给 input 管理层。
 *
 * 两种交付路径：
 *   1) 事件驱动（默认，推荐）：源自建任务/ISR，判定出手势后调用
 *      input_post_event() 直接把事件塞进管理层队列，poll() 可为 NULL。
 *      这是 input_hall 采用的路径。
 *   2) 轮询（INPUT_ENABLE_POLLING=1 时）：input_task 每 INPUT_POLL_PERIOD_MS
 *      调用一次 poll()，由 poll() 非阻塞地取出一个事件。
 *
 * 约束：
 *   - poll() 语义是「非阻塞取一个事件」，不是「周期采样」；不得在内部阻塞等待。
 *   - 源内的 ISR 只允许做「读电平 + 投递到一个自建 queue」，不得调用
 *     input_post_event()（后者会进 FreeRTOS 队列，不能在 ISR 上下文使用）。
 *   - 回调都运行在任务上下文（init/deinit 在调用者上下文）。
 */

#ifndef INPUT_SOURCE_H
#define INPUT_SOURCE_H

#include <stdbool.h>

#include "esp_err.h"
#include "input_event.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 输入源的操作集。
 *
 * 除 name 外，其余回调均可为 NULL：poll 为 NULL 表示该源走事件驱动路径，
 * init/deinit 为 NULL 表示无需初始化/释放。
 */
typedef struct {
    /*! 源名字，仅用于日志。必填，非 NULL。 */
    const char *name;

    /*! 初始化（配置 GPIO、建队列/任务等）。注册时调用一次；可为 NULL。 */
    esp_err_t (*init)(void *ctx);

    /*!
     * 非阻塞取一个事件。
     * @param ctx      注册时传入的上下文
     * @param out      输出缓冲区，容量由 max_out 指定
     * @param max_out  out 可容纳的事件条数（当前恒为 1）
     * @return 实际写入条数（0 表示当前无事件），负值表示错误
     */
    int (*poll)(void *ctx, input_event_t *out, int max_out);

    /*! 释放资源，input_deinit() 时调用一次；可为 NULL。 */
    void (*deinit)(void *ctx);
} input_source_ops_t;

#ifdef __cplusplus
}
#endif

#endif /* INPUT_SOURCE_H */
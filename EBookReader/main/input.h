/*
 * input.h - 输入管理层（input manager）。
 *
 * 职责边界（修正后的设计）：
 *   - 输入源自己负责硬件、去抖、手势识别，判定完成后直接调 input_post_event()
 *     把事件投进本层队列；
 *   - 本层只做「汇总 + 命名 + 日志 + 排队」，不轮询、不去抖、不猜手势；
 *   - 应用层用 input_get_event() 阻塞读队列，无需关心事件来自哪个源。
 *
 * 因此默认（INPUT_ENABLE_POLLING=0）不再有 20 ms 周期轮询：input_task 只承担
 * 生命周期（等待 start / 等待 stop），不做周期采样。若将来确有轮询型输入源，
 * 把 INPUT_ENABLE_POLLING 置 1，input_task 才会按 INPUT_POLL_PERIOD_MS 遍历
 * 各源的 poll()。
 */

#ifndef INPUT_H
#define INPUT_H

#include <stdbool.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#include "input_event.h"
#include "input_source.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! 事件队列长度，队列按值拷贝 input_event_t。 */
#define INPUT_EVENT_QUEUE_LEN 8

/*! 轮询型输入的采样周期（仅 INPUT_ENABLE_POLLING=1 时生效）。 */
#define INPUT_POLL_PERIOD_MS 20

/*! 可同时注册的输入源上限，也是 input_source_id_t 的取值范围。 */
#define INPUT_MAX_SOURCES 4

/*! input_task 的参数。 */
#define INPUT_TASK_NAME "input"
#define INPUT_TASK_PRIORITY 5
#define INPUT_TASK_STACK_SIZE 3072

/**
 * @brief 初始化管理层：创建事件队列与 input_task。幂等，重复调用返回 ESP_OK。
 *
 * 初始化完成后不会自动处理任何源，需要先 input_register_source() 再 input_start()。
 *
 * @return ESP_OK 成功；ESP_ERR_NO_MEM 队列或任务创建失败。
 */
esp_err_t input_init(void);

/**
 * @brief 反初始化：停止任务、调用各源 deinit()、销毁队列。可重复调用。
 */
void input_deinit(void);

/**
 * @brief 注册一个输入源到编号 id 的槽位。
 *
 * 必须在 input_start() 之前调用；若 ops->init 非 NULL，注册时立即调用它，
 * 返回失败则不占用槽位。最多 INPUT_MAX_SOURCES 个源。
 *
 * @param id   槽位号，[0, INPUT_MAX_SOURCES)
 * @param ops  操作集，ops 与 ops->name 不得为 NULL
 * @param ctx  传给各回调的上下文，可为 NULL
 * @return ESP_OK 成功；ESP_ERR_INVALID_STATE 未初始化/已启动/槽位已占用；
 *         ESP_ERR_INVALID_ARG 参数非法或 id 越界；其它为 ops->init 的错误码。
 */
esp_err_t input_register_source(input_source_id_t id, const input_source_ops_t *ops, void *ctx);

/**
 * @brief 启动输入处理。
 *
 * 默认配置下仅置位运行标志并唤醒 input_task（事件由 source 直接投递）；
 * INPUT_ENABLE_POLLING=1 时任务开始按 INPUT_POLL_PERIOD_MS 轮询各源。
 *
 * @return ESP_OK 成功；ESP_ERR_INVALID_STATE 未初始化；ESP_ERR_NO_MEM 任务重建失败。
 */
esp_err_t input_start(void);

/**
 * @brief 停止输入处理。队列与已注册源保留，未运行时调用无副作用。
 */
void input_stop(void);

/**
 * @brief 从事件队列取一个事件。
 *
 * @param ev       输出，不得为 NULL
 * @param timeout  等待时长（tick）。0 为非阻塞，portMAX_DELAY 为永久等待。
 * @return ESP_OK 取到事件；ESP_ERR_TIMEOUT 超时；ESP_ERR_INVALID_STATE 未初始化；
 *         ESP_ERR_INVALID_ARG ev 为 NULL。
 */
esp_err_t input_get_event(input_event_t *ev, TickType_t timeout);

/**
 * @brief 投递一个事件到管理层队列（输入源 → 管理层的唯一入口）。
 *
 * 非阻塞：队列满时丢弃该事件并返回 ESP_ERR_TIMEOUT，只打印一条告警（恢复后重置），
 * 保证调用者（可能持有源的内部状态机）不会被卡住。
 * timestamp_ms 为 0 时由本函数补当前毫秒时间戳。
 * 只能在任务上下文调用，禁止在 ISR 中调用。
 *
 * @param ev  待投递事件，type 必须为合法事件类型
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 参数非法；ESP_ERR_INVALID_STATE 未初始化；
 *         ESP_ERR_TIMEOUT 队列满被丢弃。
 */
esp_err_t input_post_event(const input_event_t *ev);

/**
 * @brief 事件类型的可打印名字，供日志使用。越界返回 "?"，永不返回 NULL。
 */
const char *input_event_name(input_event_type_t t);

#ifdef __cplusplus
}
#endif

#endif /* INPUT_H */
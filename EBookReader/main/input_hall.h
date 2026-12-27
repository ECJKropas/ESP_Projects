/*
 * input_hall.h - 霍尔（磁场）输入源。
 *
 * 方案：边沿中断 + 时间戳。
 *   ISR 只做「读电平 + 打时间戳 + 投 edge_queue」；
 *   手势判定（去抖 / 单击 / 双击 / 长按）全部在 input_hall_task 与 one-shot timer 中完成，
 *   判定结果通过 input_post_event() 投进 input_manager 的事件队列。
 *
 * 引脚与阈值来源（本文件的宏只是「同样的值」的编译期入口，不是第二份权威）：
 *   - 引脚：docs/pin.toml [HallSensor] D0 = "GPIO15"
 *   - 电气：docs/input.toml [InputHall] gpio = 15 / active_level = 0 / pull = "up"
 *   - 阈值：docs/input.toml 根表 debounce_ms = 40 / long_press_ms = 800 / double_click_ms = 350
 * 任何一处改动都必须改那两个文件并同步此处的默认值。
 */

#ifndef INPUT_HALL_H
#define INPUT_HALL_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "input_event.h"
#include "input_source.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 引脚与电气属性：来源 docs/pin.toml [HallSensor]、docs/input.toml [InputHall] ---- */
#ifndef INPUT_HALL_GPIO
#define INPUT_HALL_GPIO 15          /* pin.toml [HallSensor] D0 = "GPIO15"; input.toml [InputHall] gpio = 15 */
#endif
#ifndef INPUT_HALL_ACTIVE_LEVEL
#define INPUT_HALL_ACTIVE_LEVEL 0   /* input.toml [InputHall] active_level = 0（A3144 类开路输出，磁铁靠近拉低）*/
#endif
#ifndef INPUT_HALL_PULLUP
#define INPUT_HALL_PULLUP 1         /* input.toml [InputHall] pull = "up"（开路输出需上拉）*/
#endif

/* ---- 时间阈值：来源 docs/input.toml 根表 ---- */
#define INPUT_HALL_DEBOUNCE_MS 40       /* input.toml debounce_ms = 40 */
#define INPUT_HALL_LONG_PRESS_MS 800    /* input.toml long_press_ms = 800 */
#define INPUT_HALL_DOUBLE_CLICK_MS 350  /* input.toml double_click_ms = 350 */

/* ---- 连发（本版默认关闭，input.toml 未定义该阈值）---- */
#ifndef INPUT_HALL_ENABLE_REPEAT
#define INPUT_HALL_ENABLE_REPEAT 0
#endif
#ifndef INPUT_HALL_REPEAT_MS
#define INPUT_HALL_REPEAT_MS 200       /* 相邻两次 REPEAT 的最小间隔 */
#endif
#ifndef INPUT_HALL_REPEAT_DELAY_MS
#define INPUT_HALL_REPEAT_DELAY_MS 500 /* 按下后多久开始连发 */
#endif

/* ---- 运行时参数 ---- */
#ifndef INPUT_HALL_SOURCE_ID
#define INPUT_HALL_SOURCE_ID 0      /* 注册到 input_manager 的槽位号，须与 input_register_source() 一致 */
#endif

/*! hall 在 input_manager 中的槽位号，供 input_register_source(INPUT_SOURCE_HALL, ...) 使用。
 *  与 INPUT_HALL_SOURCE_ID 是同一个值，只是应用层的可读别名。 */
#define INPUT_SOURCE_HALL ((input_source_id_t)INPUT_HALL_SOURCE_ID)

#define INPUT_HALL_TASK_NAME "input_hall"
#define INPUT_HALL_TASK_PRIORITY 5
#define INPUT_HALL_TASK_STACK_SIZE 3072
#define INPUT_HALL_EDGE_QUEUE_LEN 8

/*! 一个边沿样本，ISR → input_hall_task 的唯一数据。 */
typedef struct {
    uint32_t level;    /*!< 边沿后读到的原始 GPIO 电平（0/1） */
    int64_t  ts_us;    /*!< esp_timer_get_time()，单位 µs */
} input_hall_edge_t;

/**
 * @brief 霍尔源上下文。字段单位统一为 µs（v1 轮询版用的是 ms）。
 *
 * 单一硬件实例，故可静态分配；由 input_hall_context() 交出。
 */
typedef struct {
    int gpio;                 /*!< 采样脚（默认 INPUT_HALL_GPIO） */
    int active_level;         /*!< 有效电平（默认 INPUT_HALL_ACTIVE_LEVEL） */
    input_source_id_t source_id; /*!< 事件里回填的源编号 */

    /* 状态机 */
    int     raw_state;        /*!< 最近一次边沿读到的原始状态：1 = 有磁场 */
    int     stable_state;     /*!< 去抖确认后的状态：1 = 有磁场 */
    bool    long_fired;       /*!< 本次按住是否已发过 LONG_PRESS */
    bool    pending_click;    /*!< 有一次短按待定 CLICK */
    bool    second_press;     /*!< 本次按下落在双击窗口内（抬起即判 DOUBLE_CLICK） */
    int64_t last_edge_us;     /*!< 最后被采纳（去抖后）的边沿时刻 */
    int64_t press_us;         /*!< 本次按下时刻 */
    int64_t pending_click_us; /*!< 那次短按的抬起时刻 */
    int64_t last_repeat_us;   /*!< 上次 REPEAT 的时刻 */

    /* 运行时资源 */
    QueueHandle_t      edge_queue;
    TaskHandle_t       task;
    esp_timer_handle_t long_timer;
    volatile bool      running;
    uint32_t           dropped_edges; /*!< ISR 侧 edge_queue 满而丢弃的边沿数 */
    uint32_t           dropped_events;/*!< manager 队列满而丢弃的事件数 */
} input_hall_ctx_t;

/*! 供 input_register_source() 使用的操作集：name="hall" + init/poll/deinit。 */
extern const input_source_ops_t input_hall_ops_t;

/*! 取得静态上下文（单实例）。传 NULL 时各回调也按该实例处理。 */
input_hall_ctx_t *input_hall_context(void);

/**
 * @brief 启动边沿处理任务。init() 之后调用；重复调用返回 ESP_OK。
 */
esp_err_t input_hall_start(void);

/**
 * @brief 停止边沿处理任务（GPIO/ISR/timer 保留，由 deinit 释放）。
 */
void input_hall_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* INPUT_HALL_H */
/*
 * input_event.h - 输入事件的纯数据类型定义。
 *
 * 本头文件不依赖 FreeRTOS、不依赖任何驱动，只描述「事件是什么」，
 * 便于输入源（input_hall 等）与应用层共同引用而互不牵连。
 *
 * 事件在队列中按值拷贝，因此 input_event_t 必须保持平凡可拷贝（POD）：
 * 不得内嵌指针、变长字段或非平凡构造的类型。
 */

#ifndef INPUT_EVENT_H
#define INPUT_EVENT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 输入事件类型。
 *
 * 语义统一由 input 管理层给出，输入源只允许上报 PRESS / RELEASE 级别的
 * 原始边沿（或 CW / CCW 这类天然离散的步进），CLICK / LONG_PRESS /
 * DOUBLE_CLICK 由管理层按阈值合成，避免不同源出现不同的判定语义。
 */
typedef enum {
    INPUT_EV_NONE = 0,      /*!< 占位/无效事件，不应出现在队列中 */
    INPUT_EV_PRESS,         /*!< 按下（已去抖） */
    INPUT_EV_RELEASE,       /*!< 抬起（已去抖） */
    INPUT_EV_CLICK,         /*!< 短按：抬起且按住时长 < long_press_ms */
    INPUT_EV_LONG_PRESS,    /*!< 长按：按住超过 long_press_ms，每次按住只上报一次 */
    INPUT_EV_DOUBLE_CLICK,  /*!< 双击：两次短按间隔 < double_click_ms */
    INPUT_EV_REPEAT,        /*!< 连发：按住期间的周期重复 */
    INPUT_EV_CW,            /*!< 顺时针步进一格（编码器/旋钮） */
    INPUT_EV_CCW,           /*!< 逆时针步进一格（编码器/旋钮） */
    INPUT_EV_COUNT,         /*!< 类型总数，仅作边界判断，不是合法事件 */
} input_event_type_t;

/**
 * @brief 输入源编号。
 *
 * 由注册方显式指定，取值范围 [0, INPUT_MAX_SOURCES)，每个编号对应表中一个槽位。
 * 该类型是事件字段 source 的类型，也用于 input_register_source()。
 */
typedef uint8_t input_source_id_t;

/*! 事件不属于任何已注册源时的 source 取值。 */
#define INPUT_SOURCE_ID_NONE ((input_source_id_t)0xFF)

/**
 * @brief 一个输入事件。
 */
typedef struct {
    input_event_type_t type;          /*!< 事件类型 */
    input_source_id_t  source;        /*!< 产生该事件的输入源编号 */
    uint32_t           timestamp_ms;  /*!< 事件时间戳，单位 ms，与开机时刻对齐 */
    int32_t            value;         /*!< 源自定义附加值：旋钮步长、按住时长 ms、原始电平… */
} input_event_t;

#ifdef __cplusplus
}
#endif

#endif /* INPUT_EVENT_H */
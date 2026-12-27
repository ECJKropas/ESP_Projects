/*
 * input_hall.c - 霍尔（磁场）输入源，边沿中断 + 时间戳方案。
 *
 * 数据流：
 *   GPIO 边沿 → ISR（只读电平 + 打时间戳 + 投 edge_queue）
 *            → input_hall_task（去抖 / 单击 / 双击 / 长按兜底判定）
 *            → one-shot esp_timer（长按定时判定）
 *            → input_post_event()（input_manager 事件队列）
 *            → 应用层 input_get_event()
 *
 * 硬约束：
 *   - ISR 内不判断手势、不打日志、不动态分配，只投 edge_queue。
 *   - 磁铁长时间停留只上报一次 LONG_PRESS，之后等 RELEASE；松手不再补 CLICK。
 *   - 本版无中断在 34–39 上使用（GPIO15 支持任意上下沿中断）。
 */

#include "input_hall.h"

#include <stddef.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "input.h"

static const char *TAG = "input_hall";

#define HALL_DEBOUNCE_US     ((int64_t)INPUT_HALL_DEBOUNCE_MS * 1000)
#define HALL_LONG_PRESS_US   ((int64_t)INPUT_HALL_LONG_PRESS_MS * 1000)
#define HALL_DOUBLE_CLICK_US ((int64_t)INPUT_HALL_DOUBLE_CLICK_MS * 1000)
#define HALL_REPEAT_US       ((int64_t)INPUT_HALL_REPEAT_MS * 1000)
#define HALL_REPEAT_DELAY_US ((int64_t)INPUT_HALL_REPEAT_DELAY_MS * 1000)

/* input_hall_stop() 等待任务退出的轮询次数（每次 2 ms，需 > 队列超时 350 ms）。 */
#define HALL_STOP_WAIT_ROUNDS 250

/* 状态机互斥：input_hall_task 与 esp_timer 回调都会改状态，ISR 不改状态机。 */
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;

static input_hall_ctx_t s_hall_ctx = {
    .gpio = INPUT_HALL_GPIO,
    .active_level = INPUT_HALL_ACTIVE_LEVEL,
    .source_id = INPUT_HALL_SOURCE_ID,
};

static void input_hall_task_entry(void *arg);

/* ------------------------------------------------------------------------- */
/* 投递                                                                       */
/* ------------------------------------------------------------------------- */

static void hall_post(input_hall_ctx_t *ctx, input_event_type_t type, int32_t value, int64_t ts_us)
{
    input_event_t ev;

    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.source = ctx->source_id;
    ev.timestamp_ms = (uint32_t)(ts_us / 1000);
    ev.value = value;

    if (input_post_event(&ev) != ESP_OK) {
        /* manager 队列满：事件丢弃，只计数，不阻塞状态机。 */
        ctx->dropped_events++;
    }
}

/* ------------------------------------------------------------------------- */
/* ISR：只做「读电平 + 打时间戳 + 投队列」                                     */
/* ------------------------------------------------------------------------- */

static void IRAM_ATTR input_hall_isr(void *arg)
{
    input_hall_ctx_t *ctx = (input_hall_ctx_t *)arg;
    BaseType_t woken = pdFALSE;
    input_hall_edge_t edge;

    edge.level = (uint32_t)gpio_get_level((gpio_num_t)ctx->gpio);
    edge.ts_us = esp_timer_get_time();

    if (xQueueSendFromISR(ctx->edge_queue, &edge, &woken) != pdTRUE) {
        ctx->dropped_edges++;
    }

    portYIELD_FROM_ISR(woken);
}

/* ------------------------------------------------------------------------- */
/* one-shot 长按定时器回调（运行在 esp_timer 任务上下文，非 ISR）              */
/* ------------------------------------------------------------------------- */

static void input_hall_long_timer_cb(void *arg)
{
    input_hall_ctx_t *ctx = (input_hall_ctx_t *)arg;
    int64_t now_us = esp_timer_get_time();
    int64_t press_us = 0;
    bool fire = false;

    portENTER_CRITICAL(&s_state_mux);
    if (ctx->stable_state == 1 && !ctx->long_fired && (now_us - ctx->press_us) >= HALL_LONG_PRESS_US) {
        ctx->long_fired = true;
        press_us = ctx->press_us;
        fire = true;
    }
    portEXIT_CRITICAL(&s_state_mux);

    if (fire) {
        hall_post(ctx, INPUT_EV_LONG_PRESS, (int32_t)((now_us - press_us) / 1000), now_us);
    }
}

/* ------------------------------------------------------------------------- */
/* 边沿处理                                                                   */
/* ------------------------------------------------------------------------- */

static void hall_handle_edge(input_hall_ctx_t *ctx, const input_hall_edge_t *edge)
{
    bool fire_press = false;
    bool fire_release = false;
    bool fire_long = false;
    bool fire_double = false;
    bool start_timer = false;
    bool stop_timer = false;
    int64_t press_us = 0;
    int64_t dur_ms = 0;

    portENTER_CRITICAL(&s_state_mux);

    do {
        /* __ 去抖：距离上一个被采纳的边沿不足 debounce_ms，视为抖动。 */
        if (ctx->last_edge_us != 0 && (edge->ts_us - ctx->last_edge_us) < HALL_DEBOUNCE_US) {
            break;
        }
        ctx->last_edge_us = edge->ts_us;

        const bool active = ((int)edge->level == ctx->active_level);
        ctx->raw_state = active ? 1 : 0;

        if (active) {
            /* __ 第二次按下落在双击窗口内：停掉 CLICK 倒计时，改为等抬起判双击。 */
            if (ctx->pending_click && (edge->ts_us - ctx->pending_click_us) < HALL_DOUBLE_CLICK_US) {
                ctx->pending_click = false;
                ctx->second_press = true;
            }

            if (ctx->stable_state == 0) {
                ctx->stable_state = 1;
                ctx->press_us = edge->ts_us;
                ctx->last_repeat_us = edge->ts_us;
                ctx->long_fired = false;
                fire_press = true;
                start_timer = true;
                press_us = edge->ts_us;
            }
        } else {
            if (ctx->stable_state == 1) {
                ctx->stable_state = 0;
                stop_timer = true;
                fire_release = true;

                const int64_t dur = edge->ts_us - ctx->press_us;
                dur_ms = dur / 1000;

                if (dur >= HALL_LONG_PRESS_US) {
                    /* 长按松手：只在计时器漏发时兜底补一次，且绝不补 CLICK。 */
                    if (!ctx->long_fired) {
                        ctx->long_fired = true;
                        fire_long = true;
                    }
                    ctx->pending_click = false;
                    ctx->second_press = false;
                } else if (dur >= HALL_DEBOUNCE_US) {
                    if (ctx->second_press) {
                        ctx->second_press = false;
                        ctx->pending_click = false;
                        fire_double = true;
                    } else {
                        ctx->pending_click = true;
                        ctx->pending_click_us = edge->ts_us;
                    }
                }
                /* dur < debounce_ms：抖动，什么都不发。 */
            }
        }
    } while (0);

    portEXIT_CRITICAL(&s_state_mux);

    if (start_timer) {
        esp_err_t err = esp_timer_start_once(ctx->long_timer, (uint64_t)HALL_LONG_PRESS_US);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "long timer start failed: %s", esp_err_to_name(err));
        }
    }
    if (stop_timer && ctx->long_timer != NULL) {
        (void)esp_timer_stop(ctx->long_timer);
    }

    if (fire_press) {
        hall_post(ctx, INPUT_EV_PRESS, 0, press_us);
    }
    if (fire_release) {
        hall_post(ctx, INPUT_EV_RELEASE, (int32_t)dur_ms, edge->ts_us);
    }
    if (fire_long) {
        hall_post(ctx, INPUT_EV_LONG_PRESS, (int32_t)dur_ms, edge->ts_us);
    }
    if (fire_double) {
        hall_post(ctx, INPUT_EV_DOUBLE_CLICK, (int32_t)dur_ms, edge->ts_us);
    }
}

/* ------------------------------------------------------------------------- */
/* 超时检查（队列无新边沿时也要推进状态机）                                    */
/* ------------------------------------------------------------------------- */

static void hall_check_timeouts(input_hall_ctx_t *ctx, int64_t now_us)
{
    bool fire_click = false;
    bool fire_long = false;
    bool fire_repeat = false;
    int64_t held_ms = 0;

    portENTER_CRITICAL(&s_state_mux);

    if (ctx->pending_click && (now_us - ctx->pending_click_us) >= HALL_DOUBLE_CLICK_US) {
        ctx->pending_click = false;
        fire_click = true;
    }

    if (ctx->stable_state == 1 && !ctx->long_fired && (now_us - ctx->press_us) >= HALL_LONG_PRESS_US) {
        /* 轮询兜底：timer 没起来也能发出 LONG_PRESS。 */
        ctx->long_fired = true;
        held_ms = (now_us - ctx->press_us) / 1000;
        fire_long = true;
    }

#if INPUT_HALL_ENABLE_REPEAT
    if (ctx->stable_state == 1 && ctx->long_fired &&
        (now_us - ctx->press_us) >= HALL_REPEAT_DELAY_US &&
        (now_us - ctx->last_repeat_us) >= HALL_REPEAT_US) {
        ctx->last_repeat_us = now_us;
        held_ms = (now_us - ctx->press_us) / 1000;
        fire_repeat = true;
    }
#endif

    portEXIT_CRITICAL(&s_state_mux);

    if (fire_click) {
        hall_post(ctx, INPUT_EV_CLICK, 0, now_us);
    }
    if (fire_long) {
        hall_post(ctx, INPUT_EV_LONG_PRESS, (int32_t)held_ms, now_us);
    }
    if (fire_repeat) {
        hall_post(ctx, INPUT_EV_REPEAT, (int32_t)held_ms, now_us);
    }
}

/* ------------------------------------------------------------------------- */
/* 任务                                                                       */
/* ------------------------------------------------------------------------- */

static void input_hall_task_entry(void *arg)
{
    input_hall_ctx_t *ctx = (input_hall_ctx_t *)arg;
    const TickType_t wait = pdMS_TO_TICKS(INPUT_HALL_DOUBLE_CLICK_MS);
    input_hall_edge_t edge;

    ESP_LOGI(TAG, "task started: gpio=%d active_level=%d debounce=%dms long=%dms double=%dms",
             ctx->gpio, ctx->active_level, INPUT_HALL_DEBOUNCE_MS,
             INPUT_HALL_LONG_PRESS_MS, INPUT_HALL_DOUBLE_CLICK_MS);

    while (ctx->running) {
        if (xQueueReceive(ctx->edge_queue, &edge, wait) == pdTRUE) {
            hall_handle_edge(ctx, &edge);
        }
        hall_check_timeouts(ctx, esp_timer_get_time());
    }

    ESP_LOGI(TAG, "task stopped (dropped edges=%u events=%u)",
             (unsigned)ctx->dropped_edges, (unsigned)ctx->dropped_events);
    ctx->task = NULL;
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------------- */
/* source ops                                                                 */
/* ------------------------------------------------------------------------- */

static esp_err_t hall_init(void *arg)
{
    input_hall_ctx_t *ctx = (arg != NULL) ? (input_hall_ctx_t *)arg : &s_hall_ctx;

    if (ctx->edge_queue == NULL) {
        ctx->edge_queue = xQueueCreate(INPUT_HALL_EDGE_QUEUE_LEN, sizeof(input_hall_edge_t));
        if (ctx->edge_queue == NULL) {
            ESP_LOGE(TAG, "edge queue create failed (len=%d)", INPUT_HALL_EDGE_QUEUE_LEN);
            return ESP_ERR_NO_MEM;
        }
    }

    if (ctx->long_timer == NULL) {
        const esp_timer_create_args_t targs = {
            .callback = input_hall_long_timer_cb,
            .arg = ctx,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "hall_long",
        };
        esp_err_t err = esp_timer_create(&targs, &ctx->long_timer);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "one-shot timer create failed: %s", esp_err_to_name(err));
            vQueueDelete(ctx->edge_queue);
            ctx->edge_queue = NULL;
            return err;
        }
    }

    if (ctx->gpio >= 34 && INPUT_HALL_PULLUP) {
        ESP_LOGW(TAG, "gpio %d has no internal pull-up (34-39), external pull-up required", ctx->gpio);
    }

    gpio_config_t io = {
        .pin_bit_mask = (1ULL << ctx->gpio),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = INPUT_HALL_PULLUP ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config(%d) failed: %s", ctx->gpio, esp_err_to_name(err));
        return err;
    }

    /* ISR 服务可能已被其它模块安装（返回 ESP_ERR_INVALID_STATE），此处忽略。 */
    err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "gpio_install_isr_service failed: %s", esp_err_to_name(err));
        return err;
    }

    err = gpio_isr_handler_add((gpio_num_t)ctx->gpio, input_hall_isr, ctx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_isr_handler_add(%d) failed: %s", ctx->gpio, esp_err_to_name(err));
        return err;
    }

    err = gpio_intr_enable((gpio_num_t)ctx->gpio);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_intr_enable(%d) failed: %s", ctx->gpio, esp_err_to_name(err));
        gpio_isr_handler_remove((gpio_num_t)ctx->gpio);
        return err;
    }

    /* 状态机复位；配置字段（gpio/active_level/source_id）保持调用方给的值。 */
    portENTER_CRITICAL(&s_state_mux);
    ctx->raw_state = 0;
    ctx->stable_state = 0;
    ctx->long_fired = false;
    ctx->pending_click = false;
    ctx->second_press = false;
    ctx->last_edge_us = 0;
    ctx->press_us = 0;
    ctx->pending_click_us = 0;
    ctx->last_repeat_us = 0;
    ctx->dropped_edges = 0;
    ctx->dropped_events = 0;
    ctx->running = false;
    portEXIT_CRITICAL(&s_state_mux);

    ESP_LOGI(TAG, "init done: gpio=%d active_level=%d pullup=%d (pin.toml [HallSensor] D0)",
             ctx->gpio, ctx->active_level, INPUT_HALL_PULLUP);
    return ESP_OK;
}

static int hall_poll(void *arg, input_event_t *out, int max_out)
{
    /* 本版事件由 input_hall_task 直接投递给 input_manager，不走轮询路径。
     * 保留实现以兼容 INPUT_ENABLE_POLLING=1，恒返回 0（无待取事件）。 */
    (void)arg;
    (void)out;
    (void)max_out;
    return 0;
}

static void hall_deinit(void *arg)
{
    input_hall_ctx_t *ctx = (arg != NULL) ? (input_hall_ctx_t *)arg : &s_hall_ctx;

    input_hall_stop();

    (void)gpio_intr_disable((gpio_num_t)ctx->gpio);
    (void)gpio_isr_handler_remove((gpio_num_t)ctx->gpio);

    if (ctx->long_timer != NULL) {
        (void)esp_timer_stop(ctx->long_timer);
        (void)esp_timer_delete(ctx->long_timer);
        ctx->long_timer = NULL;
    }

    if (ctx->edge_queue != NULL) {
        vQueueDelete(ctx->edge_queue);
        ctx->edge_queue = NULL;
    }

    ESP_LOGI(TAG, "deinit done");
}

const input_source_ops_t input_hall_ops_t = {
    .name = "hall",
    .init = hall_init,
    .poll = hall_poll,
    .deinit = hall_deinit,
};

input_hall_ctx_t *input_hall_context(void)
{
    return &s_hall_ctx;
}

esp_err_t input_hall_start(void)
{
    input_hall_ctx_t *ctx = &s_hall_ctx;

    if (ctx->edge_queue == NULL || ctx->long_timer == NULL) {
        ESP_LOGE(TAG, "start before init");
        return ESP_ERR_INVALID_STATE;
    }
    if (ctx->task != NULL) {
        return ESP_OK;
    }

    ctx->running = true;
    if (xTaskCreate(input_hall_task_entry, INPUT_HALL_TASK_NAME, INPUT_HALL_TASK_STACK_SIZE,
                    ctx, INPUT_HALL_TASK_PRIORITY, &ctx->task) != pdPASS) {
        ctx->running = false;
        ctx->task = NULL;
        ESP_LOGE(TAG, "task create failed");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "started");
    return ESP_OK;
}

void input_hall_stop(void)
{
    input_hall_ctx_t *ctx = &s_hall_ctx;

    if (ctx->task == NULL) {
        ctx->running = false;
        return;
    }

    ctx->running = false;

    /* 任务阻塞在 edge_queue 上，最多等一个 double_click_ms 超时后自行退出。 */
    for (int i = 0; i < HALL_STOP_WAIT_ROUNDS && ctx->task != NULL; ++i) {
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    if (ctx->task != NULL) {
        ESP_LOGW(TAG, "task did not exit in time, deleting it");
        vTaskDelete(ctx->task);
        ctx->task = NULL;
    }
}
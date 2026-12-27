/*
 * input.c - 输入管理层实现。
 *
 * 设计要点（对齐修正后的方案）：
 *   1. 输入源自己建 edge_queue + task，做完去抖/单击/双击/长按判定后，直接调用
 *      input_post_event() 把事件塞进本队列；本层不轮询、不去抖。
 *   2. 默认 INPUT_ENABLE_POLLING = 0，INPUT_POLL_PERIOD_MS 的强制轮询逻辑被移除；
 *      input_task 只做生命周期（等 start、等 stop），不产生周期 CPU 负载。
 *   3. input_source_ops_t 保留，poll() 语义改为「非阻塞取一个事件」，且允许为 NULL。
 *   4. 队列满不阻塞：丢掉该事件并只告警一次（队列恢复后重新武装），
 *      调用者（源的状态机）永远不会被入队操作卡住。
 */

#include "input.h"

#include <stddef.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "input";

/*! 1 = 每产生一个事件打一条 INFO 日志；0 = 静默（便于量产时关掉）。 */
#ifndef INPUT_DEBUG_LOG_EVENTS
#define INPUT_DEBUG_LOG_EVENTS 1
#endif

/*! 1 = input_task 周期轮询各源的 poll()；0 = 事件驱动（默认）。 */
#ifndef INPUT_ENABLE_POLLING
#define INPUT_ENABLE_POLLING 0
#endif

/*! 轮询模式下单次从某个源最多取走的事件条数。 */
#define INPUT_POLL_BATCH 4

/*! input_stop() 等待任务退出的最大轮询次数（每次 2 ms）。 */
#define INPUT_STOP_WAIT_ROUNDS 50

typedef struct {
    const input_source_ops_t *ops;
    void                     *ctx;
} input_slot_t;

static QueueHandle_t s_queue;
static TaskHandle_t  s_task;

static input_slot_t s_slots[INPUT_MAX_SOURCES];

static volatile bool s_inited;
static volatile bool s_running;
static volatile bool s_stop_requested;

/* 队列满告警的「只报一次」闸门，队列恢复后重新武装。 */
static bool s_queue_full_warned;
/* 轮询模式下 poll() 报错的「只报一次」闸门。 */
static bool s_poll_error_warned;

static void input_task(void *arg);

/* ------------------------------------------------------------------------- */
/* 任务生命周期                                                               */
/* ------------------------------------------------------------------------- */

static esp_err_t input_task_create(void)
{
    BaseType_t rc = xTaskCreate(input_task,
                                INPUT_TASK_NAME,
                                INPUT_TASK_STACK_SIZE,
                                NULL,
                                INPUT_TASK_PRIORITY,
                                &s_task);
    if (rc != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "create task failed (stack=%d prio=%d)", INPUT_TASK_STACK_SIZE, INPUT_TASK_PRIORITY);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

#if INPUT_ENABLE_POLLING
static void input_poll_all_sources(void)
{
    for (int i = 0; i < INPUT_MAX_SOURCES; ++i) {
        const input_source_ops_t *ops = s_slots[i].ops;
        if (ops == NULL || ops->poll == NULL) {
            continue;
        }

        input_event_t batch[INPUT_POLL_BATCH];
        int n = ops->poll(s_slots[i].ctx, batch, INPUT_POLL_BATCH);
        if (n < 0) {
            if (!s_poll_error_warned) {
                ESP_LOGW(TAG, "source %d (%s) poll error %d", i, ops->name, n);
                s_poll_error_warned = true;
            }
            continue;
        }
        s_poll_error_warned = false;

        if (n > INPUT_POLL_BATCH) {
            n = INPUT_POLL_BATCH;
        }
        for (int k = 0; k < n; ++k) {
            batch[k].source = (input_source_id_t)i;
            input_post_event(&batch[k]);
        }
    }
}
#endif /* INPUT_ENABLE_POLLING */

static void input_task(void *arg)
{
    (void)arg;

    /* 等 input_start()：未启动前不占用 CPU，也不需要任何源已注册。 */
    while (!s_running && !s_stop_requested) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }

#if INPUT_ENABLE_POLLING
    while (!s_stop_requested) {
        input_poll_all_sources();
        vTaskDelay(pdMS_TO_TICKS(INPUT_POLL_PERIOD_MS));
    }
#else
    /* 事件驱动：源自己投递事件，本任务只需挂起等待停止信号。
     * 无源注册时同样安全：这里就是一个纯阻塞的等待点。 */
    if (!s_stop_requested) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
#endif

    ESP_LOGI(TAG, "task stopped");
    s_task = NULL;
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------------- */
/* 公开接口                                                                   */
/* ------------------------------------------------------------------------- */

esp_err_t input_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    memset(s_slots, 0, sizeof(s_slots));
    s_running = false;
    s_stop_requested = false;
    s_queue_full_warned = false;
    s_poll_error_warned = false;

    s_queue = xQueueCreate(INPUT_EVENT_QUEUE_LEN, sizeof(input_event_t));
    if (s_queue == NULL) {
        ESP_LOGE(TAG, "queue create failed (len=%d)", INPUT_EVENT_QUEUE_LEN);
        return ESP_ERR_NO_MEM;
    }

    s_inited = true;
    esp_err_t err = input_task_create();
    if (err != ESP_OK) {
        vQueueDelete(s_queue);
        s_queue = NULL;
        s_inited = false;
        return err;
    }

    ESP_LOGI(TAG, "init done: queue=%d sources=%d polling=%d",
             INPUT_EVENT_QUEUE_LEN, INPUT_MAX_SOURCES, INPUT_ENABLE_POLLING);
    return ESP_OK;
}

void input_deinit(void)
{
    if (!s_inited) {
        return;
    }

    input_stop();

    for (int i = 0; i < INPUT_MAX_SOURCES; ++i) {
        if (s_slots[i].ops != NULL) {
            if (s_slots[i].ops->deinit != NULL) {
                s_slots[i].ops->deinit(s_slots[i].ctx);
            }
            s_slots[i].ops = NULL;
            s_slots[i].ctx = NULL;
        }
    }

    if (s_queue != NULL) {
        vQueueDelete(s_queue);
        s_queue = NULL;
    }

    s_queue_full_warned = false;
    s_poll_error_warned = false;
    s_inited = false;
    ESP_LOGI(TAG, "deinit done");
}

esp_err_t input_register_source(input_source_id_t id, const input_source_ops_t *ops, void *ctx)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ops == NULL || ops->name == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (id >= INPUT_MAX_SOURCES) {
        ESP_LOGE(TAG, "source id %d out of range (max %d)", id, INPUT_MAX_SOURCES);
        return ESP_ERR_INVALID_ARG;
    }
    if (s_running) {
        /* 启动后表被 input_task 读取，此时挂载新源会让两处并发访问同一个槽位。 */
        return ESP_ERR_INVALID_STATE;
    }
    if (s_slots[id].ops != NULL) {
        ESP_LOGE(TAG, "source slot %d already taken by %s", id, s_slots[id].ops->name);
        return ESP_ERR_INVALID_STATE;
    }

    if (ops->init != NULL) {
        esp_err_t err = ops->init(ctx);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "source %d (%s) init failed: %s", id, ops->name, esp_err_to_name(err));
            return err;
        }
    }

    s_slots[id].ops = ops;
    s_slots[id].ctx = ctx;
    ESP_LOGI(TAG, "source %d registered: %s (poll=%s)", id, ops->name, ops->poll != NULL ? "yes" : "no");
    return ESP_OK;
}

esp_err_t input_start(void)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_task == NULL) {
        /* 上一次 input_stop() 已把任务删除，这里重建。 */
        esp_err_t err = input_task_create();
        if (err != ESP_OK) {
            return err;
        }
    }

    s_stop_requested = false;
    s_running = true;
    xTaskNotifyGive(s_task);
    ESP_LOGI(TAG, "started (polling=%d)", INPUT_ENABLE_POLLING);
    return ESP_OK;
}

void input_stop(void)
{
    if (!s_inited || s_task == NULL) {
        s_running = false;
        s_stop_requested = true;
        return;
    }

    s_running = false;
    s_stop_requested = true;
    xTaskNotifyGive(s_task);

    /* 等任务自行退出（它会把自己置 NULL）。任务此时只会阻塞在 notify 上，
     * 不持有队列/堆资源，超时后强制删除也不会泄漏。 */
    for (int i = 0; i < INPUT_STOP_WAIT_ROUNDS && s_task != NULL; ++i) {
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    if (s_task != NULL) {
        ESP_LOGW(TAG, "task did not exit in time, deleting it");
        vTaskDelete(s_task);
        s_task = NULL;
    }
    ESP_LOGI(TAG, "stopped");
}

esp_err_t input_get_event(input_event_t *ev, TickType_t timeout)
{
    if (!s_inited || s_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ev == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return (xQueueReceive(s_queue, ev, timeout) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t input_post_event(const input_event_t *ev)
{
    if (!s_inited || s_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ev == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((int)ev->type <= (int)INPUT_EV_NONE || (int)ev->type >= (int)INPUT_EV_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }

    input_event_t out = *ev;
    if (out.source >= INPUT_MAX_SOURCES) {
        out.source = INPUT_SOURCE_ID_NONE;
    }
    if (out.timestamp_ms == 0) {
        /* 兜底时间戳：源应自带更高精度（如 esp_timer 微秒转 ms），
         * 这里只在源没填时给一个与开机时刻对齐的粗值。 */
        out.timestamp_ms = (uint32_t)(xTaskGetTickCount() * (TickType_t)portTICK_PERIOD_MS);
    }

    if (xQueueSend(s_queue, &out, 0) != pdTRUE) {
        /* 队列满：丢弃事件，不阻塞调用者；只报一次，避免刷屏。 */
        if (!s_queue_full_warned) {
            ESP_LOGW(TAG, "queue full, drop evt=%s src=%d", input_event_name(out.type), (int)out.source);
            s_queue_full_warned = true;
        }
        return ESP_ERR_TIMEOUT;
    }
    s_queue_full_warned = false;

#if INPUT_DEBUG_LOG_EVENTS
    ESP_LOGI(TAG, "evt=%s src=%d", input_event_name(out.type), (int)out.source);
#endif
    return ESP_OK;
}

const char *input_event_name(input_event_type_t t)
{
    switch (t) {
        case INPUT_EV_NONE:         return "NONE";
        case INPUT_EV_PRESS:        return "PRESS";
        case INPUT_EV_RELEASE:      return "RELEASE";
        case INPUT_EV_CLICK:        return "CLICK";
        case INPUT_EV_LONG_PRESS:   return "LONG_PRESS";
        case INPUT_EV_DOUBLE_CLICK: return "DOUBLE_CLICK";
        case INPUT_EV_REPEAT:       return "REPEAT";
        case INPUT_EV_CW:           return "CW";
        case INPUT_EV_CCW:          return "CCW";
        default:                    return "?";
    }
}
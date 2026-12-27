#include "luat_base.h"
#include "luat_msgbus.h"

#ifdef LUAT_FREERTOS_FULL_INCLUDE
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#else
#include "FreeRTOS.h"
#include "queue.h"
#endif

/* 队列深度: 256 -> 512。LVGL 10ms 定时器 + 各模块事件在渲染卡顿时会短时突发，
   加深队列降低丢消息概率；真正的根因修复见 luat_timer_callback 的 put_wait
   与 main/idf5_main.c 的 lv_task_handler 消息合并 */
#define LUAT_MSGBUS_DEPTH 512
static QueueHandle_t xQueue = {0};

void luat_msgbus_init(void) {
    if (!xQueue) {
        xQueue = xQueueCreate(LUAT_MSGBUS_DEPTH, sizeof(rtos_msg_t));
    }
}
uint32_t luat_msgbus_put(rtos_msg_t* msg, size_t timeout) {
    if (xQueue == NULL)
        return 1;
    return xQueueSendFromISR(xQueue, msg, NULL) == pdTRUE ? 0 : 1;
}
uint32_t luat_msgbus_put_wait(rtos_msg_t* msg, size_t timeout_ms) {
    if (xQueue == NULL)
        return 1;
    TickType_t ticks = (timeout_ms == 0) ? 0 : pdMS_TO_TICKS(timeout_ms);
    return xQueueSend(xQueue, msg, ticks) == pdTRUE ? 0 : 1;
}
uint32_t luat_msgbus_get(rtos_msg_t* msg, size_t timeout) {
    if (xQueue == NULL)
        return 1;
    return xQueueReceive(xQueue, msg, timeout) == pdTRUE ? 0 : 1;
}
uint32_t luat_msgbus_freesize(void) {
    return 1;
}

uint8_t luat_msgbus_is_empty(void) {
    return uxQueueMessagesWaiting(xQueue) == 0 ? 1 : 0;
}

uint8_t luat_msgbus_is_ready(void) {
	return xQueue?1:0;
}

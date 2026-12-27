#include "luat_base.h"
#include "luat_msgbus.h"

#ifdef LUAT_FREERTOS_FULL_INCLUDE
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#else
#include "FreeRTOS.h"
#include "queue.h"
#endif

/* 队列深度保持 256: FreeRTOS 队列必须分配在内部 RAM(见 heap_idf.c),
   本固件 Lua VM/LVGL 已占大量内存, 深度加到 512 会多占约 4KB 内部 RAM,
   导致 WiFi SoftAP 启动时 ieee80211_beacon_alloc 分配失败(空指针崩溃)。
   丢消息根因由 luat_timer_callback 的 put_wait 与 main/idf5_main.c 的
   lv_task_handler 消息合并解决, 无需靠加深队列。 */
#define LUAT_MSGBUS_DEPTH 256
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

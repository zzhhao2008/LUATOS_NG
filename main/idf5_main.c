
#include "luat_base.h"
#include "luat_timer.h"

#include <string.h>
#include <stdlib.h>
#include "esp_event.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "luat_rtos.h"

#include <time.h>
#include <sys/time.h>

#define LUAT_LOG_TAG "main"
#include "luat_log.h"

#ifdef LUAT_USE_LVGL
#include <stdbool.h>
#include "lvgl.h"
#include "luat_lvgl.h"
#include "luat_msgbus.h"
#endif

extern int luat_main (void);
extern void bootloader_random_enable(void);
extern void luat_heap_init(void);

#ifdef LUAT_USE_LVGL
/* 合并投递 lv_task_handler:
   原实现每 10ms 无脑投一条 msgbus 消息(100 条/秒)。当一帧渲染耗时超过 10ms 时，
   队列里会堆积大量重复的 lv_task_handler 消息，把共用的 msgbus 队列(定时器唤醒、
   按键、BLE 事件都走它)挤满；队列满后 luat_msgbus_put 静默丢消息，一次性定时器
   消息一丢，sys.wait 的协程就永久挂起 -> 界面卡在当前帧/连接卡住。
   这里改为"已有待处理消息就不再重复投"，队列中最多只有 1 条 lv_task_handler；
   lv_tick_inc 仍每 10ms 累加，不影响动画/刷新计时。 */
static volatile bool s_lvgl_task_msg_pending = false;

static int luat_lvgl_task_msg_handler(lua_State *L, void *ptr) {
    (void)L;
    (void)ptr;
    s_lvgl_task_msg_pending = false;
    lv_task_handler();
    return 0;
}

static void luat_lvgl_callback(TimerHandle_t xTimer){
    lv_tick_inc(10);
    if (s_lvgl_task_msg_pending) {
        return; /* 上一条 lv_task_handler 还没被 Lua 任务消费，合并掉本次 */
    }
    s_lvgl_task_msg_pending = true;
    rtos_msg_t msg = {0};
    msg.handler = luat_lvgl_task_msg_handler;
    if (luat_msgbus_put(&msg, 0) != 0) {
        s_lvgl_task_msg_pending = false; /* 未入队, 下个 10ms 再试 */
    }
}
#endif

#ifdef LUAT_USE_NETWORK
#include "luat_network_adapter.h"
#endif

void app_main(void){
    vTaskPrioritySet( NULL, 10);
    void luat_mcu_us_timer_init();
    luat_mcu_us_timer_init();
#if defined(LUAT_USE_SHELL) || defined(LUAT_USE_REPL)
    extern void luat_shell_poweron(int _drv);
	luat_shell_poweron(0);
#endif
    bootloader_random_enable();
    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        //ESP_LOGI("no free pages or nvs version mismatch, erase...");
        nvs_flash_erase();
        r = nvs_flash_init();
    }

    setenv("TZ", "CST-8", 1);
    tzset();

    luat_heap_init();
    esp_event_loop_create_default();
#ifdef LUAT_USE_LVGL
    lv_init();
    TimerHandle_t os_timer = xTimerCreate("lvgl_timer", 10 / portTICK_PERIOD_MS, true, NULL, luat_lvgl_callback);
    xTimerStart(os_timer, 0);
#endif

    luat_main();
}

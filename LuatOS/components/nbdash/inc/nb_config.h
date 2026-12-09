// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NB_VERSION_STR "1.0.0"

/* ---------------- 运行期参数（可被 Kconfig 覆盖） ---------------- */

#ifndef CONFIG_NB_JSON_PERIOD_MS
#define CONFIG_NB_JSON_PERIOD_MS 200
#endif

#ifndef CONFIG_NB_POLL_INTERVAL_MS
#define CONFIG_NB_POLL_INTERVAL_MS 40
#endif

#ifndef CONFIG_NB_REQ_TIMEOUT_MS
#define CONFIG_NB_REQ_TIMEOUT_MS 450
#endif

#ifndef CONFIG_NB_ENABLE_TIRE
#define CONFIG_NB_ENABLE_TIRE 1
#endif

#ifndef CONFIG_NB_ENABLE_GEAR
#define CONFIG_NB_ENABLE_GEAR 1
#endif

#ifndef CONFIG_NB_ENABLE_NOS
#define CONFIG_NB_ENABLE_NOS 0
#endif

#ifndef CONFIG_NB_BAT_DIV_X100
#define CONFIG_NB_BAT_DIV_X100 200
#endif

#ifndef CONFIG_NB_OUTPUT_UART
#define CONFIG_NB_OUTPUT_UART 0
#endif

#ifndef CONFIG_NB_UART_BAUD
#define CONFIG_NB_UART_BAUD 115200
#endif

#ifndef CONFIG_NB_LOG_HEX
#define CONFIG_NB_LOG_HEX 0
#endif

/* ---------------- 派生常量 ---------------- */

#define NB_JSON_PERIOD_MS   ((uint32_t)CONFIG_NB_JSON_PERIOD_MS)
#define NB_POLL_INTERVAL_MS ((uint32_t)CONFIG_NB_POLL_INTERVAL_MS)
#define NB_REQ_TIMEOUT_MS   ((uint32_t)CONFIG_NB_REQ_TIMEOUT_MS)
#define NB_BAT_DIV_RATIO    ((float)CONFIG_NB_BAT_DIV_X100 / 100.0f)

/* 轮询调度 */
#define NB_HF_PER_LF          8       /* 每 8 次高频插 1 次低频 */
#define NB_SPEED_STARVE_MS    300     /* 车速防饿死 */
#define NB_GEAR_INTERVAL_MS   420
#define NB_NOS_INTERVAL_MS    420

/* 失败冷却 */
#define NB_COOLDOWN_MIN_MS    15000
#define NB_COOLDOWN_MAX_MS    300000

/* 重连退避 */
#define NB_RECONNECT_MIN_MS   2000
#define NB_RECONNECT_MAX_MS   15000

/* 连续 MAC 失败阈值 */
#define NB_MAC_FAIL_LIMIT     2

/* 扫描 */
#define NB_SCAN_ITVL          0x50   /* 50 ms */
#define NB_SCAN_WINDOW        0x30   /* 30 ms */

/* 连接 */
#define NB_CONNECT_TIMEOUT_MS 8000

/* 电池 */
#define NB_BAT_MIN_MV         3000
#define NB_BAT_MAX_MV         4300
#define NB_BAT_SAMPLE_MS      5000

/* 按键 */
#define NB_KEY_LONG_PRESS_MS  2000
#define NB_KEY_SCAN_MS        20

#ifdef __cplusplus
}
#endif

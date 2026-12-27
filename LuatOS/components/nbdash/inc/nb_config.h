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

/* 轮询节拍: 原 40ms = 25 请求/秒, 在单射频 WiFi/BLE 共存时会挤占 WiFi。
   200ms(5Hz) 对车速/功率显示足够, 且给 WiFi 留出射频时隙;
   运行期可用 nbdash.interval(ms) 调整。 */
#ifndef CONFIG_NB_POLL_INTERVAL_MS
#define CONFIG_NB_POLL_INTERVAL_MS 200
#endif

#ifndef CONFIG_NB_REQ_TIMEOUT_MS
#define CONFIG_NB_REQ_TIMEOUT_MS 450
#endif

/* WiFi 正在扫描/连接/重连时, NBDASH 轮询至少放慢到该间隔（共存让路） */
#ifndef CONFIG_NB_WIFI_BUSY_POLL_MS
#define CONFIG_NB_WIFI_BUSY_POLL_MS 600
#endif

/* 自动重连时单次扫描时长: 超时后停扫, 由上层退避后再试,
   避免连不上时 BLE 持续占空扫描把 WiFi 饿死（配对重连仍为不限时） */
#ifndef CONFIG_NB_RECON_SCAN_MS
#define CONFIG_NB_RECON_SCAN_MS 5000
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
#define NB_SCAN_ITVL          0x80   /* 80 ms */
#define NB_SCAN_WINDOW        0x10   /* 10 ms */

/* 连接 */
#define NB_CONNECT_TIMEOUT_MS 8000

/* 连接参数（1.25ms 单位）: 60~100ms 间隔, 降低蓝牙空口占空与连接事件密度,
   给 WiFi 共存留出更多射频时间; 对端请求更短间隔时会被钳制到该下限 */
#define NB_CONN_ITVL_MIN      48      /* 60 ms */
#define NB_CONN_ITVL_MAX      80      /* 100 ms */
#define NB_CONN_SUPERVISION   500     /* 10ms 单位 = 5s */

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

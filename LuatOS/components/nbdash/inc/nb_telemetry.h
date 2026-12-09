// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only
// Ported from NinebotDash NinebotBLEProfile / TelemetryModels (GPL-3.0-only).

#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 遥测字段 */
typedef enum {
    NB_F_SPEED = 0,     /**< 车速 km/h */
    NB_F_POWER,         /**< 功率 W（负=回收） */
    NB_F_BATTERY,       /**< 电量 % */
    NB_F_VOLTAGE,       /**< 电压 V */
    NB_F_DIS_STATUS,    /**< 仪表状态（锁车位） */
    NB_F_MAIN_POWER,    /**< VCU 主电源 */
    NB_F_RANGE_REMAIN,  /**< 剩余续航 km */
    NB_F_RANGE_EST,     /**< 预估续航 km */
    NB_F_TRIP_DIST,     /**< 单次里程 km */
    NB_F_TRIP_TIME,     /**< 运行时长 s */
    NB_F_TIRE,          /**< 胎压胎温 */
    NB_F_TRIP_MAX,      /**< 本次极速 */
    NB_F_TRIP_AVG,      /**< 本次均速 */
    NB_F_GEAR,          /**< 档位 */
    NB_F_NOS,           /**< 氮气 */
    NB_F_COUNT
} nb_field_t;

typedef struct {
    uint8_t board;
    uint8_t reg;
    uint8_t len;
} nb_reg_t;

/** 字段 → 寄存器映射 */
const nb_reg_t *nb_field_reg(nb_field_t f);

/** 字段名称（日志用） */
const char *nb_field_name(nb_field_t f);

/** 有效值范围（用于判定是否为真实数据） */
bool nb_field_plausible(nb_field_t f, const uint8_t *p, uint8_t len);

/** 遥测快照 */
typedef struct {
    bool     valid[NB_F_COUNT];
    uint32_t ts_ms[NB_F_COUNT];   /**< 各字段最后更新时间 */

    float    speed_kmh;
    float    power_w;
    float    voltage_v;
    float    range_km;
    float    trip_km;
    uint32_t trip_sec;

    int      battery_pct;         /**< -1 表示无效 */
    int      gear;                /**< -1 表示无效 */
    bool     locked;
    bool     powered_on;

    float    tp_front_bar;
    float    tp_rear_bar;
    float    tt_front_c;
    float    tt_rear_c;
} nb_telemetry_t;

void nb_telemetry_reset(nb_telemetry_t *t);

/**
 * 解码并写入一个字段。
 * @return true 表示数据有效并已写入
 */
bool nb_telemetry_apply(nb_telemetry_t *t, nb_field_t f,
                        const uint8_t *payload, uint8_t len, uint32_t now_ms);

/** 字段是否仍在新鲜度窗口内 */
bool nb_telemetry_fresh(const nb_telemetry_t *t, nb_field_t f, uint32_t now_ms);

#ifdef __cplusplus
}
#endif

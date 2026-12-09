// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only

#include "nb_telemetry.h"

#include <string.h>

/* 车辆板地址（与 nb_board.h 保持一致，此处独立以便协议层自洽） */
#define NB_BOARD_DIS 0x01
#define NB_BOARD_BLE 0x04
#define NB_BOARD_VCU 0x09

static const nb_reg_t k_regs[NB_F_COUNT] = {
    [NB_F_SPEED]        = { NB_BOARD_DIS, 0x26, 2 },
    [NB_F_POWER]        = { NB_BOARD_DIS, 0xBD, 2 },
    [NB_F_BATTERY]      = { NB_BOARD_DIS, 0xB5, 2 },
    [NB_F_VOLTAGE]      = { NB_BOARD_DIS, 0x33, 2 },
    [NB_F_DIS_STATUS]   = { NB_BOARD_DIS, 0xB2, 2 },
    [NB_F_MAIN_POWER]   = { NB_BOARD_VCU, 0x03, 2 },
    [NB_F_RANGE_REMAIN] = { NB_BOARD_DIS, 0x25, 2 },
    [NB_F_RANGE_EST]    = { NB_BOARD_DIS, 0xAF, 2 },
    [NB_F_TRIP_DIST]    = { NB_BOARD_DIS, 0xB9, 2 },
    [NB_F_TRIP_TIME]    = { NB_BOARD_DIS, 0xBA, 2 },
    [NB_F_TIRE]         = { NB_BOARD_BLE, 0x8A, 10 },
    [NB_F_TRIP_MAX]     = { NB_BOARD_DIS, 0x24, 2 },
    [NB_F_TRIP_AVG]     = { NB_BOARD_DIS, 0x27, 2 },
    [NB_F_GEAR]         = { NB_BOARD_DIS, 0x09, 2 },
    [NB_F_NOS]          = { NB_BOARD_DIS, 0x5E, 2 },
};

static const char *const k_names[NB_F_COUNT] = {
    [NB_F_SPEED] = "speed",
    [NB_F_POWER] = "power",
    [NB_F_BATTERY] = "battery",
    [NB_F_VOLTAGE] = "voltage",
    [NB_F_DIS_STATUS] = "dis_status",
    [NB_F_MAIN_POWER] = "main_power",
    [NB_F_RANGE_REMAIN] = "range_remain",
    [NB_F_RANGE_EST] = "range_est",
    [NB_F_TRIP_DIST] = "trip_dist",
    [NB_F_TRIP_TIME] = "trip_time",
    [NB_F_TIRE] = "tire",
    [NB_F_TRIP_MAX] = "trip_max",
    [NB_F_TRIP_AVG] = "trip_avg",
    [NB_F_GEAR] = "gear",
    [NB_F_NOS] = "nos",
};

/* 新鲜度窗口（毫秒） */
static const uint32_t k_fresh_ms[NB_F_COUNT] = {
    [NB_F_SPEED] = 6000,
    [NB_F_POWER] = 3000,
    [NB_F_BATTERY] = 15000,
    [NB_F_VOLTAGE] = 15000,
    [NB_F_DIS_STATUS] = 15000,
    [NB_F_MAIN_POWER] = 15000,
    [NB_F_RANGE_REMAIN] = 15000,
    [NB_F_RANGE_EST] = 15000,
    [NB_F_TRIP_DIST] = 15000,
    [NB_F_TRIP_TIME] = 15000,
    [NB_F_TIRE] = 75000,
    [NB_F_TRIP_MAX] = 15000,
    [NB_F_TRIP_AVG] = 15000,
    [NB_F_GEAR] = 15000,
    [NB_F_NOS] = 6000,
};

const nb_reg_t *nb_field_reg(nb_field_t f)
{
    if ((int)f < 0 || f >= NB_F_COUNT) {
        return NULL;
    }
    return &k_regs[f];
}

const char *nb_field_name(nb_field_t f)
{
    if ((int)f < 0 || f >= NB_F_COUNT) {
        return "?";
    }
    return k_names[f];
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

bool nb_field_plausible(nb_field_t f, const uint8_t *p, uint8_t len)
{
    if (!p) {
        return false;
    }
    switch (f) {
    case NB_F_SPEED:
        return len >= 2 && le16(p) <= 3000;
    case NB_F_POWER:
        return len >= 2;
    case NB_F_BATTERY:
        return len >= 1 && p[0] <= 100;
    case NB_F_VOLTAGE: {
        if (len < 2) {
            return false;
        }
        double v = (double)le16(p) * 0.01;
        return v >= 25.0 && v <= 115.0;
    }
    case NB_F_GEAR:
        if (len < 1) {
            return false;
        }
        if (len >= 2 && p[1] != 0) {
            return false;
        }
        return p[0] <= 15;
    case NB_F_NOS:
        return len >= 2 && le16(p) != 0xFFFF && p[0] <= 100 && p[1] <= 1;
    case NB_F_DIS_STATUS:
    case NB_F_MAIN_POWER:
        return len >= 2;
    case NB_F_TIRE:
        return len >= 10;
    case NB_F_RANGE_REMAIN:
    case NB_F_RANGE_EST:
    case NB_F_TRIP_DIST:
    case NB_F_TRIP_TIME:
    case NB_F_TRIP_MAX:
    case NB_F_TRIP_AVG:
        return len >= 2 && le16(p) != 0xFFFF;
    default:
        return false;
    }
}

void nb_telemetry_reset(nb_telemetry_t *t)
{
    if (!t) {
        return;
    }
    memset(t, 0, sizeof(*t));
    t->battery_pct = -1;
    t->gear = -1;
}

static void mark(nb_telemetry_t *t, nb_field_t f, uint32_t now)
{
    t->valid[f] = true;
    t->ts_ms[f] = now;
}

bool nb_telemetry_apply(nb_telemetry_t *t, nb_field_t f,
                        const uint8_t *payload, uint8_t len, uint32_t now_ms)
{
    if (!t || !payload || len == 0) {
        return false;
    }
    if (!nb_field_plausible(f, payload, len)) {
        return false;
    }

    switch (f) {
    case NB_F_SPEED:
        t->speed_kmh = (float)le16(payload) * 0.1f;
        break;
    case NB_F_POWER:
        t->power_w = (float)(int16_t)le16(payload);
        break;
    case NB_F_BATTERY:
        t->battery_pct = payload[0];
        break;
    case NB_F_VOLTAGE:
        t->voltage_v = (float)le16(payload) * 0.01f;
        break;
    case NB_F_DIS_STATUS: {
        uint16_t raw = le16(payload);
        t->locked = (raw & 0x0002u) != 0;
        break;
    }
    case NB_F_MAIN_POWER:
        t->powered_on = le16(payload) != 0;
        break;
    case NB_F_RANGE_REMAIN:
        t->range_km = (float)le16(payload) * 0.1f;
        break;
    case NB_F_RANGE_EST:
        if (!t->valid[NB_F_RANGE_REMAIN]) {
            t->range_km = (float)le16(payload) * 0.1f;
        }
        break;
    case NB_F_TRIP_DIST:
        t->trip_km = (float)le16(payload) * 0.1f;
        break;
    case NB_F_TRIP_TIME:
        t->trip_sec = le16(payload);
        break;
    case NB_F_TIRE: {
        /* 前 6 字节有效；低字节后轮、高字节前轮；0 表示无采样 */
        uint8_t b2 = payload[2], b3 = payload[3], b4 = payload[4], b5 = payload[5];
        t->tp_rear_bar = b2 ? (float)b2 / 50.0f : 0.0f;
        t->tp_front_bar = b3 ? (float)b3 / 50.0f : 0.0f;
        t->tt_rear_c = b4 ? (float)b4 - 40.0f : 0.0f;
        t->tt_front_c = b5 ? (float)b5 - 40.0f : 0.0f;
        break;
    }
    case NB_F_TRIP_MAX:
    case NB_F_TRIP_AVG:
        /* 仅保留原始值判断，当前不上屏，忽略具体数值 */
        break;
    case NB_F_GEAR:
        t->gear = payload[0];
        break;
    case NB_F_NOS:
        /* 低字节百分比、高字节开关；当前仅记录有效性 */
        break;
    default:
        return false;
    }

    mark(t, f, now_ms);
    return true;
}

bool nb_telemetry_fresh(const nb_telemetry_t *t, nb_field_t f, uint32_t now_ms)
{
    if (!t || (int)f < 0 || f >= NB_F_COUNT) {
        return false;
    }
    if (!t->valid[f]) {
        return false;
    }
    return (uint32_t)(now_ms - t->ts_ms[f]) < k_fresh_ms[f];
}

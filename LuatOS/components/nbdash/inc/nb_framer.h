// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only
// Ported from NinebotDash NinebotFrameAccumulator (GPL-3.0-only).

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 接收环形缓冲大小。胎压帧仅 23 字节，512 足以容纳多帧堆积 */
#ifndef NB_RX_BUF
#define NB_RX_BUF 512
#endif

/** 帧重组器：把 BLE 通知的任意分片拼回完整的 5A A5 帧 */
typedef struct {
    uint8_t buf[NB_RX_BUF];
    size_t  len;
    uint32_t dropped_bytes;   /**< 统计：因缓冲溢出丢弃的字节数 */
    uint32_t resync_count;    /**< 统计：假同步头重同步次数 */
} nb_framer_t;

void nb_framer_init(nb_framer_t *f);

/** 追加收到的一片数据（可任意长度） */
void nb_framer_feed(nb_framer_t *f, const uint8_t *data, size_t n);

/**
 * 取出一个完整帧。
 * @param out 输出缓冲，容量需 >= 255
 * @param cap 输出缓冲容量
 * @return 帧长度（>0）；0 表示暂无完整帧
 */
int nb_framer_pop(nb_framer_t *f, uint8_t *out, size_t cap);

/** 丢弃缓冲内容（重连时调用） */
void nb_framer_reset(nb_framer_t *f);

#ifdef __cplusplus
}
#endif

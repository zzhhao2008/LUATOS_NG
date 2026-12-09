// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /** 连接到已发现的目标（配对模式下定为目标前触发，便于上层保存广播名） */
    void (*on_found)(const char *name);
    void (*on_connected)(uint16_t mtu);
    void (*on_disconnected)(int reason);
    void (*on_data)(const uint8_t *data, size_t len);
} nb_ble_cb_t;

/** 初始化 NimBLE（调用一次） */
void nb_ble_init(const nb_ble_cb_t *cb);

/**
 * 设置目标车机。
 * @param name      广播名（用于扫描匹配，同时是 KDF 材料）；传 NULL/空串表示自动发现
 * @param mac       6 字节地址，可为 NULL
 * @param have_mac  true 则跳过扫描直接连接
 */
void nb_ble_set_target(const char *name, const uint8_t *mac, bool have_mac);

/**
 * 开始扫描/连接。
 * @return 1 已启动；0 已在扫描/连接中；-1 协议栈尚未就绪（稍后重试）
 */
int nb_ble_start(void);

/** 主动断开并停止扫描 */
void nb_ble_stop(void);

bool nb_ble_connected(void);

/** 向 NUS 写入特征发送数据（自动按 MTU 分片） */
int nb_ble_write(const uint8_t *data, size_t len);

/** 当前协商 MTU */
uint16_t nb_ble_mtu(void);

/** 取得当前/最近一次连接的对端地址；无则返回 false */
bool nb_ble_peer_addr(uint8_t out[6]);

/** 当前目标广播名（自动发现后即为发现到的名字） */
const char *nb_ble_target_name(void);

#ifdef __cplusplus
}
#endif

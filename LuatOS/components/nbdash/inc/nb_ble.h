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
    /** 发现候选设备（扫描模式或自动发现时）；mac 为 6 字节对端地址 */
    void (*on_found)(const char *name, int rssi, const uint8_t *mac);
    /** 仅扫描模式自然结束（超时） */
    void (*on_scan_done)(void);
    void (*on_connected)(uint16_t mtu);
    void (*on_disconnected)(int reason);
    void (*on_data)(const uint8_t *data, size_t len);
    /**
     * 每条广播的原始 Manufacturer Data（可选, 不注册则不回调）。
     * mfr 为厂商自定义数据段原样字节, 扫描/连接模式都会回调,
     * 由上层自行按名字过滤（比亚迪电池可在免连接时解析电压/电量）。
     */
    void (*on_adv)(const char *name, int rssi, const uint8_t *mac,
                   const uint8_t *mfr, size_t mfr_len);
} nb_ble_cb_t;

/** 初始化 NimBLE（调用一次） */
void nb_ble_init(const nb_ble_cb_t *cb);

/**
 * 带所有权的初始化/接管（多个协议库共用同一条 NimBLE 主机时使用）。
 * NimBLE 主机全局只能初始化一次, nbdash/bydble 等库互斥复用本传输层:
 *   - 首次 attach: 初始化 NimBLE 并登记所有者
 *   - 重复 attach: 仅替换回调（同一所有者重入合法）
 *   - 被其他所有者占用时返回 false（提示先让对方 stop）
 * @param owner  所有者标签（如 "nbdash" / "bydble"）
 * @param cb     回调表（attach 期间生效）
 */
bool nb_ble_attach(const char *owner, const nb_ble_cb_t *cb);

/** 释放所有权（停止扫描/断开链路）; 仅当当前所有者匹配时生效 */
void nb_ble_detach(const char *owner);

/** 当前所有者标签, 无人占用返回空串 */
const char *nb_ble_owner(void);

/**
 * 设置目标车机。
 * @param name      广播名（用于扫描匹配，同时是 KDF 材料）；传 NULL/空串表示自动发现
 * @param mac       6 字节地址，可为 NULL
 * @param have_mac  true 则尝试免扫描直连（仅当本开机周期扫描到过该地址、
 *                  已记住其地址类型时生效；否则退回定点扫描匹配，名字或 MAC
 *                  命中即连接，直连失败也会自动退回扫描）
 */
void nb_ble_set_target(const char *name, const uint8_t *mac, bool have_mac);

/**
 * 设置广播名前缀匹配目标（如 "FD" 匹配比亚迪骑行堡垒电池）。
 * 扫描/自动连接时, 广播名以该前缀开头的设备即视为命中。
 * 会清除 nb_ble_set_target 设置的目标; 反之 set_target 也会清除前缀。
 * @param prefix 前缀字符串; 传 NULL/空串清除前缀模式
 */
void nb_ble_set_target_prefix(const char *prefix);

/**
 * 仅扫描：发现候选即回调 on_found（带名字/RSSI/MAC），不自动连接。
 * 每个地址一次扫描会话内只上报一次。
 * @param duration_ms 扫描时长，0 表示一直扫到 nb_ble_scan_stop()
 * @return 1 已启动；2 已在仅扫描中（运行中）；0 连接流程占用（稍后重试）；
 *         -1 协议栈尚未就绪（稍后重试）
 */
int nb_ble_scan_start(uint32_t duration_ms);

/** 停止仅扫描（不会触发 on_scan_done） */
void nb_ble_scan_stop(void);

/**
 * 开始扫描/连接（连接流程）。
 * @return 1 已启动；0 已在扫描/连接中；-1 协议栈尚未就绪（稍后重试）
 */
int nb_ble_start(void);

/**
 * 设置连接流程中普通扫描（start_scan）的单次时长。
 * 0 = 一直扫到命中/取消（默认, 兼容旧行为）; >0 = 超时自然结束后交给上层重试,
 * 用于避免连不上设备时 BLE 持续占空扫描影响 WiFi 共存。
 */
void nb_ble_set_scan_timeout(uint32_t ms);

/** 主动断开并停止扫描 */
void nb_ble_stop(void);

bool nb_ble_connected(void);

/** 当前是否处于扫描状态（含仅扫描与连接流程扫描） */
bool nb_ble_is_scanning(void);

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

// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "nb_crypto.h"
#include "nb_framer.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 车机凭证（持久化到 NVS） */
typedef struct {
    char    ble_name[33];  /**< 配对时的广播名（KDF 材料，不可修改） */
    uint8_t sn[64];        /**< 车辆 SN 原始字节（原版上限 64B） */
    uint8_t sn_len;
    uint8_t key[32];       /**< 0x5C 写入的 32 字节密钥 */
    uint8_t key_len;
    uint8_t ble_board;     /**< BLE 板地址，默认 0x04 */
    uint8_t mac[6];        /**< 车机 BLE 地址（用于免扫描直连） */
    bool    mac_valid;
} nb_credentials_t;

/** 会话状态 */
typedef enum {
    NB_SESS_IDLE = 0,
    NB_SESS_PRECOMM,        /**< 已发 0x5B，等待响应 */
    NB_SESS_AUTH,           /**< 已发 0x5D，等待认证结果 */
    NB_SESS_READY,          /**< 认证通过，可读寄存器 */
    NB_SESS_PAIR_WAIT_READY,/**< 已发 0x5C，等待车机进入就绪 */
    NB_SESS_PAIR_WAIT_KEY,  /**< 车机就绪，等待按 P 键 */
    NB_SESS_PAIR_VERIFY,    /**< 已收到 P 键确认，验证新密钥 */
} nb_sess_state_t;

/** 会话回调（由应用层实现） */
typedef struct {
    /** 发送一段字节到 BLE 写入特征；返回 0 成功 */
    int (*write)(const uint8_t *data, size_t len);
    /** 取当前毫秒时钟 */
    uint32_t (*now_ms)(void);
    /** 状态变化 */
    void (*on_state)(nb_sess_state_t st, const char *msg);
    /** 会话失败（需上层断开重连） */
    void (*on_fail)(const char *reason);
    /** 认证通过，可以开始轮询 */
    void (*on_ready)(void);
    /** 一次读请求成功 */
    void (*on_read)(uint8_t board, uint8_t reg, const uint8_t *payload, uint8_t len);
    /** 一次读请求超时 */
    void (*on_read_timeout)(uint8_t board, uint8_t reg);
    /** 配对：车机已就绪，提示用户按 P 键 */
    void (*on_pair_ready)(void);
    /** 配对成功 */
    void (*on_pair_done)(const uint8_t key[32]);
    /** 配对失败 */
    void (*on_pair_fail)(const char *reason);
} nb_session_io_t;

/** 初始化（不发起连接） */
void nb_session_init(const nb_credentials_t *cred, const nb_session_io_t *io);

/** 更新凭证（如从 NVS 重新加载） */
void nb_session_set_credentials(const nb_credentials_t *cred);

/** BLE 链路建立后调用：重置状态并发送 0x5B */
void nb_session_on_connected(uint32_t now_ms);

/** BLE 链路断开后调用：清理挂起请求 */
void nb_session_on_disconnected(void);

/** 收到通知数据 */
void nb_session_on_data(const uint8_t *data, size_t len);

/** 周期调用（建议 20 ms），处理超时与配对重发 */
void nb_session_tick(uint32_t now_ms);

/**
 * 发起一次只读寄存器请求。
 * @return 0 已发出；-1 未就绪；-2 已有请求在飞
 */
int nb_session_read(uint8_t board, uint8_t reg, uint8_t len, uint32_t now_ms);

/** 是否有未完成的读请求 */
bool nb_session_busy(void);

nb_sess_state_t nb_session_state(void);

/** 当前凭证（只读） */
const nb_credentials_t *nb_session_credentials(void);

/** 发起配对流程（需已连接） */
void nb_session_begin_pairing(uint32_t now_ms);

/** 中止配对 */
void nb_session_abort_pairing(void);

#ifdef __cplusplus
}
#endif

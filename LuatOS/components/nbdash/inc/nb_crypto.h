// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only
// Ported from NinebotDash (https://github.com/zyfzsi/NinebotDash), GPL-3.0-only.

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 最大 payload 长度（协议规定） */
#define NB_MAX_PAYLOAD 242

/** 单条加密帧的最大长度 = LEN + 13 */
#define NB_MAX_FRAME (NB_MAX_PAYLOAD + 13)

/** 解析后的回包 */
typedef struct {
    uint8_t  src;                      /**< 源板地址（如 0x01 DIS / 0x04 BLE） */
    uint8_t  dst;                      /**< 目的板地址（通常 0x3E App） */
    uint8_t  cmd;                      /**< 命令字（读回包为 0x04） */
    uint8_t  idx;                      /**< 寄存器地址 / index */
    uint8_t  len;                      /**< payload 长度 */
    uint8_t  payload[NB_MAX_PAYLOAD];  /**< 数据区 */
    uint32_t serial;                   /**< 帧序列号 */
} nb_resp_t;

/** 会话加密上下文 */
typedef struct {
    uint8_t  key[16];   /**< 会话 AES 密钥 */
    uint8_t  ap8[8];    /**< authParam 前 8 字节，参与 nonce */
    uint32_t tx;        /**< 已发送的最大 serial */
    uint32_t rx;        /**< 已接收的最大 serial */
} nb_cipher_t;

/* ---------------- 基础算法 ---------------- */

/** SHA-1，输出 20 字节 */
void nb_sha1(const uint8_t *data, size_t len, uint8_t out[20]);

/** AES-128 ECB 加密单个 16 字节块 */
void nb_aes128_encrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);

/**
 * 九号通用密钥派生：K = SHA1(pad16(a) || pad16(b))[0..16]
 * pad16 取前 16 字节并补零；a/b 为 NULL 时使用固定种子。
 */
void nb_derive_key(const uint8_t *a, size_t alen,
                   const uint8_t *b, size_t blen,
                   uint8_t out[16]);

/** 取广播名 UTF-8 后 16 字节并 pad16（0x5B 的密钥材料） */
void nb_name_key16(const char *name, uint8_t out[16]);

/* ---------------- 会话上下文 ---------------- */

/** 重置为 0x5B 预通信状态（serial 从 0 开始） */
void nb_cipher_precomm(nb_cipher_t *c, const char *ble_name);

/** 进入加密会话：key 取前 16 字节与 ap 派生；serial 从 base 起 */
void nb_cipher_session(nb_cipher_t *c, const uint8_t *key, size_t keylen,
                       const uint8_t *ap16, uint32_t base);

/** 仅更换密钥，保留当前 serial（配对确认后调用） */
void nb_cipher_swap_key(nb_cipher_t *c, const uint8_t *key, size_t keylen,
                        const uint8_t *ap16);

/* ---------------- 帧编解码 ---------------- */

/**
 * 构造一帧。
 * @param c      上下文（serial 与密钥来源）
 * @param dst    目的板地址
 * @param cmd    命令字（0x01 读 / 0x5B / 0x5C / 0x5D）
 * @param idx    寄存器地址或 index
 * @param payload 数据区，可为 NULL
 * @param plen   数据区长度
 * @param out    输出缓冲
 * @param cap    输出缓冲容量，需 >= plen + 13
 * @return 帧长（>0）或负错误码
 */
int nb_frame_build(nb_cipher_t *c, uint8_t dst, uint8_t cmd, uint8_t idx,
                   const uint8_t *payload, uint8_t plen,
                   uint8_t *out, size_t cap);

/**
 * 解析并校验一帧（自动区分 serial==0 的明文帧与加密帧）。
 * @return 0 成功；-1 格式错误；-2 序列号过期/重放；-3 校验失败；-4 长度不足
 */
int nb_frame_parse(nb_cipher_t *c, const uint8_t *pkt, size_t n, nb_resp_t *out);

/**
 * 解析 0x5B 响应（明文帧）。
 * @param ble_board 期望的源板地址（通常 0x04）；校验 src == ble_board 且 dst == 0x3E
 * @param ap16    输出 authParam（16 字节）
 * @param sn      输出车辆 SN（缓冲至少 64 字节）
 * @param sn_len  输出 SN 实际长度
 * @param idx     输出配对索引：0 = 未配对，非 0 = 已配对
 * @return 0 成功；负值失败
 */
int nb_precomm_parse(const uint8_t *pkt, size_t n, const char *ble_name, uint8_t ble_board,
                     uint8_t ap16[16], uint8_t *sn, uint8_t *sn_len, uint8_t *idx);

#ifdef __cplusplus
}
#endif

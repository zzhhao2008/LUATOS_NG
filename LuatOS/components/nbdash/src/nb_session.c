// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only
// Ported from NinebotDash NinebotV2ReadOnlySession / NinebotBLETelemetryClient (GPL-3.0-only).

#include "nb_session.h"

#include <string.h>
#include <stdlib.h>

#include "nb_config.h"
#include "nb_log.h"

#if defined(ESP_PLATFORM)
#include "esp_random.h"
#endif

#define TAG "NB_SESS"

#define NB_AUTH_TIMEOUT_MS      2500
/* NB_REQ_TIMEOUT_MS 来自 nb_config.h（CONFIG_NB_REQ_TIMEOUT_MS） */
#define NB_PAIR_READY_WAIT_MS   20000
#define NB_PAIR_KEY_WAIT_MS     60000
#define NB_PAIR_RETRY_READY_MS  1500
#define NB_PAIR_RETRY_KEY_MS    2000
#define NB_PAIR_VERIFY_MS       3000

/* 0x5B 预通信同链重发（对齐原版 App: 2s 一次, 最多 3 次） */
#define NB_PRECOMM_RETRY_MS     2000
#define NB_PRECOMM_MAX_TRIES    3

/* 原始字节日志（CONFIG_NB_LOG_HEX 开启时生效） */
#if CONFIG_NB_LOG_HEX
static void log_hex(const char *dir, const uint8_t *d, size_t n)
{
    static char line[3 * NB_MAX_FRAME + 1];

    nb_hex_dump(line, sizeof(line), d, n);
    NB_LOGI(TAG, "%s(%u) %s", dir, (unsigned)n, line);
}
#define LOG_HEX(dir, d, n) log_hex(dir, d, n)
#else
#define LOG_HEX(dir, d, n) do { } while (0)
#endif

static struct {
    nb_credentials_t cred;
    nb_session_io_t  io;
    nb_cipher_t      cipher;
    nb_framer_t      framer;
    nb_sess_state_t  state;

    bool     pairing;
    uint8_t  newkey[32];
    uint8_t  ap16[16];

    bool     pend;
    uint8_t  pend_board;
    uint8_t  pend_reg;
    uint32_t pend_deadline;

    uint32_t auth_deadline;
    uint32_t pair_deadline;
    uint32_t last_5c_ms;
    uint8_t  precomm_tries;   /* 0x5B 已发送次数 */
    uint8_t  auth_tries;      /* 0x5D 已发送次数 */
} S;

/* ------------------------------------------------------------------ */

static void nb_random_bytes(uint8_t *p, size_t n)
{
#if defined(ESP_PLATFORM)
    esp_fill_random(p, n);
#else
    for (size_t i = 0; i < n; i++) {
        p[i] = (uint8_t)(rand() & 0xFF);
    }
#endif
}

static uint32_t clock_now(void)
{
    return S.io.now_ms ? S.io.now_ms() : 0;
}

static void set_state(nb_sess_state_t st, const char *msg)
{
    S.state = st;
    NB_LOGI(TAG, "%s", msg);
    if (S.io.on_state) {
        S.io.on_state(st, msg);
    }
}

static int send_frame(uint8_t dst, uint8_t cmd, uint8_t idx,
                      const uint8_t *payload, uint8_t plen)
{
    uint8_t wire[NB_MAX_FRAME];
    int n;

    n = nb_frame_build(&S.cipher, dst, cmd, idx, payload, plen, wire, sizeof(wire));
    if (n <= 0) {
        NB_LOGE(TAG, "构造帧失败 cmd=0x%02X rc=%d", cmd, n);
        return -1;
    }
    if (!S.io.write) {
        return -1;
    }
    if (S.io.write(wire, (size_t)n) != 0) {
        NB_LOGE(TAG, "BLE 写入失败 cmd=0x%02X", cmd);
        return -1;
    }
    NB_LOGI(TAG, "tx dst=0x%02X cmd=0x%02X idx=0x%02X len=%d serial=%u",
            dst, cmd, idx, n, (unsigned)S.cipher.tx);
    if (cmd != 0x01) {
        /* 握手帧(0x5B/0x5C/0x5D)强制打印完整 hex, 便于对比配对时与重启后的差异;
           轮询读(0x01)只在 CONFIG_NB_LOG_HEX 下输出, 避免刷屏 */
        static char hexbuf[3 * NB_MAX_FRAME + 1];
        nb_hex_dump(hexbuf, sizeof(hexbuf), wire, (size_t)n);
        NB_LOGI(TAG, "tx-hex %s", hexbuf);
    } else {
        LOG_HEX("TX", wire, (size_t)n);
    }
    return 0;
}

static void session_fail(const char *reason)
{
    NB_LOGW(TAG, "会话失败：%s", reason);
    S.pend = false;
    S.pairing = false;
    S.state = NB_SESS_IDLE;
    if (S.io.on_state) {
        S.io.on_state(NB_SESS_IDLE, reason);
    }
    if (S.io.on_fail) {
        S.io.on_fail(reason);
    }
}

static void pair_fail(const char *reason)
{
    NB_LOGW(TAG, "配对失败：%s", reason);
    S.pairing = false;
    S.pend = false;
    S.state = NB_SESS_IDLE;
    if (S.io.on_state) {
        S.io.on_state(NB_SESS_IDLE, reason);
    }
    if (S.io.on_pair_fail) {
        S.io.on_pair_fail(reason);
    }
}

/* ------------------------------------------------------------------ */

static void handle_precomm(const uint8_t *pkt, size_t n, uint32_t now)
{
    uint8_t ap[16];
    uint8_t sn[64] = {0};
    uint8_t sn_len = 0;
    uint8_t idx = 0;
    int rc;

    rc = nb_precomm_parse(pkt, n, S.cred.ble_name, S.cred.ble_board,
                          ap, sn, &sn_len, &idx);
    if (rc != 0) {
        NB_LOGW(TAG, "0x5B 解析失败 rc=%d（检查广播名是否与配对时一致）", rc);
        session_fail("0x5B 校验失败：广播名不匹配");
        return;
    }

    memcpy(S.ap16, ap, 16);
    if (sn_len > 0) {
        memcpy(S.cred.sn, sn, sn_len);
        S.cred.sn_len = sn_len;
    }
    NB_LOGI(TAG, "0x5B ok idx=%u sn_len=%u sn=%02X%02X%02X%02X ap=%02X%02X%02X%02X",
            idx, sn_len, sn[0], sn[1], sn[2], sn[3], ap[0], ap[1], ap[2], ap[3]);

    if (S.pairing) {
        uint8_t name16[16];

        /* 与原版 App 一致: 不检查 0x5B 回包 idx, 已配对车辆同样可以
           通过 P 键确认流程重新配对（覆盖密钥） */

        /* 0x5D 验证帧需要 SN; 无 SN 说明回包格式异常 */
        if (sn_len == 0) {
            pair_fail("车辆握手回包缺少 SN");
            return;
        }

        /* 配对会话密钥 = SHA1(pad16(广播名后16B) || pad16(authParam)) */
        nb_name_key16(S.cred.ble_name, name16);
        nb_cipher_session(&S.cipher, name16, 16, ap, 1);

        nb_random_bytes(S.newkey, sizeof(S.newkey));

        set_state(NB_SESS_PAIR_WAIT_READY, "已发送 0x5C，等待车机就绪");
        if (send_frame(S.cred.ble_board, 0x5C, 0x00, S.newkey, sizeof(S.newkey)) != 0) {
            pair_fail("发送 0x5C 失败");
            return;
        }
        S.last_5c_ms = now;
        S.pair_deadline = now + NB_PAIR_READY_WAIT_MS;
        return;
    }

    /* 本地没有密钥: 无论车机 idx 是多少, 这都是"等待配对"的场景。
       此时不能 fail —— fail 会让上层断链, 把 connected→pair() 的时间窗口
       破坏掉, 表现为"刚连上就报本地无密钥, 永远进不了配对"。 */
    if (S.cred.key_len == 0) {
        S.state = NB_SESS_IDLE;
        if (S.io.on_state) {
            S.io.on_state(NB_SESS_IDLE, "本地无密钥，等待发起配对");
        }
        return;
    }

    if (idx == 0) {
        session_fail("车辆未配对（0x5B idx=0），请先执行配对");
        return;
    }
    if (S.cred.sn_len == 0) {
        session_fail("无 SN，无法认证");
        return;
    }

    /* 关键：计数器从 1 起，0x5D 的 serial 将是 2 */
    nb_cipher_session(&S.cipher, S.cred.key, S.cred.key_len, ap, 1);

    S.pend = false;
    set_state(NB_SESS_AUTH, "0x5B 完成，发送 0x5D");
    S.auth_tries = 1;
    if (send_frame(S.cred.ble_board, 0x5D, 0x00, S.cred.sn, S.cred.sn_len) != 0) {
        session_fail("发送 0x5D 失败");
        return;
    }
    S.auth_deadline = now + NB_AUTH_TIMEOUT_MS;
}

static void handle_auth(const nb_resp_t *r)
{
    if (r->cmd != 0x5D) {
        return;
    }
    /* 原版严格校验回包来源与去向，避免误认其它板/设备的同 cmd 帧 */
    if (r->src != S.cred.ble_board || r->dst != 0x3E) {
        NB_LOGW(TAG, "忽略异常 0x5D 回包 src=0x%02X dst=0x%02X", r->src, r->dst);
        return;
    }
    if (r->idx != 1) {
        session_fail("密钥不匹配（0x5D idx != 1）");
        return;
    }
    S.pend = false;
    set_state(NB_SESS_READY, "认证通过，进入只读模式");
    if (S.io.on_ready) {
        S.io.on_ready();
    }
}

static void handle_pair(const nb_resp_t *r, uint32_t now)
{
    if (r->cmd == 0x5C) {
        if (r->src != S.cred.ble_board || r->dst != 0x3E) {
            NB_LOGW(TAG, "忽略异常 0x5C 回包 src=0x%02X dst=0x%02X", r->src, r->dst);
            return;
        }
        if (r->idx == 0) {
            if (S.state == NB_SESS_PAIR_WAIT_READY) {
                S.pair_deadline = now + NB_PAIR_KEY_WAIT_MS;
                set_state(NB_SESS_PAIR_WAIT_KEY, "车机已就绪，请短按车上的 P 键");
                if (S.io.on_pair_ready) {
                    S.io.on_pair_ready();
                }
            }
            return;
        }
        if (r->idx == 1) {
            if (S.state != NB_SESS_PAIR_WAIT_KEY && S.state != NB_SESS_PAIR_WAIT_READY) {
                return;
            }
            NB_LOGI(TAG, "收到 P 键确认，切换到新密钥验证");
            nb_cipher_swap_key(&S.cipher, S.newkey, sizeof(S.newkey), S.ap16);
            set_state(NB_SESS_PAIR_VERIFY, "验证新密钥");
            if (send_frame(S.cred.ble_board, 0x5D, 0x00, S.cred.sn, S.cred.sn_len) != 0) {
                pair_fail("发送验证帧失败");
                return;
            }
            S.auth_deadline = now + NB_PAIR_VERIFY_MS;
            return;
        }
        return;
    }

    if (r->cmd == 0x5D && S.state == NB_SESS_PAIR_VERIFY) {
        if (r->idx != 1) {
            pair_fail("新密钥验证失败（0x5D idx != 1）");
            return;
        }
        memcpy(S.cred.key, S.newkey, sizeof(S.newkey));
        S.cred.key_len = sizeof(S.newkey);
        S.pairing = false;
        set_state(NB_SESS_READY, "配对完成");
        if (S.io.on_pair_done) {
            S.io.on_pair_done(S.newkey);
        }
    }
}

static void handle_ready(const nb_resp_t *r)
{
    if (!S.pend) {
        return; /* 未请求的回包（车机主动上报）忽略 */
    }
    if (r->src != S.pend_board || r->idx != S.pend_reg) {
        return;
    }
    S.pend = false;
    if (S.io.on_read) {
        S.io.on_read(r->src, r->idx, r->payload, r->len);
    }
}

/* ------------------------------------------------------------------ */

void nb_session_init(const nb_credentials_t *cred, const nb_session_io_t *io)
{
    memset(&S, 0, sizeof(S));
    if (cred) {
        S.cred = *cred;
    }
    if (io) {
        S.io = *io;
    }
    if (S.cred.ble_board == 0) {
        S.cred.ble_board = 0x04;
    }
    nb_framer_init(&S.framer);
    S.state = NB_SESS_IDLE;
}

void nb_session_set_credentials(const nb_credentials_t *cred)
{
    if (!cred) {
        return;
    }
    S.cred = *cred;
    if (S.cred.ble_board == 0) {
        S.cred.ble_board = 0x04;
    }
}

const nb_credentials_t *nb_session_credentials(void)
{
    return &S.cred;
}

void nb_session_on_connected(uint32_t now_ms)
{
    nb_framer_reset(&S.framer);
    S.pend = false;

    if (S.cred.ble_name[0] == '\0') {
        session_fail("缺少广播名，无法派生密钥");
        return;
    }

    nb_cipher_precomm(&S.cipher, S.cred.ble_name);
    S.precomm_tries = 1;
    set_state(NB_SESS_PRECOMM, "发送 0x5B 预通信");
    if (send_frame(S.cred.ble_board, 0x5B, 0x00, NULL, 0) != 0) {
        session_fail("发送 0x5B 失败");
        return;
    }
    S.auth_deadline = now_ms + NB_PRECOMM_RETRY_MS;
}

void nb_session_on_disconnected(void)
{
    nb_framer_reset(&S.framer);
    S.pend = false;
    /* 注意：不清除 S.pairing，否则配对中途断链会丢失配对意图 */
    S.state = NB_SESS_IDLE;
    if (S.io.on_state) {
        S.io.on_state(NB_SESS_IDLE, "链路断开");
    }
}

void nb_session_on_data(const uint8_t *data, size_t len)
{
    uint8_t pkt[NB_MAX_FRAME];
    int n;

    if (!data || len == 0) {
        return;
    }
    LOG_HEX("RX", data, len);
    nb_framer_feed(&S.framer, data, len);

    while ((n = nb_framer_pop(&S.framer, pkt, sizeof(pkt))) > 0) {
        nb_resp_t r;
        int rc = nb_frame_parse(&S.cipher, pkt, (size_t)n, &r);
        uint32_t now;

        if (rc != 0) {
            if (rc == -3) {
                NB_LOGW(TAG, "帧校验失败（MAC/校验和）");
                if (S.pairing) {
                    pair_fail("校验失败，请重新配对（不要提前按 P 键）");
                } else {
                    session_fail("帧校验失败，需重连");
                }
            } else if (rc != -2) {
                NB_LOGW(TAG, "帧解析失败 rc=%d", rc);
            }
            continue;
        }

        now = clock_now();

        if (r.cmd == 0x5B || r.cmd == 0x5C || r.cmd == 0x5D) {
            static char hexbuf[3 * NB_MAX_FRAME + 1];
            nb_hex_dump(hexbuf, sizeof(hexbuf), pkt, (size_t)n);
            NB_LOGI(TAG, "rx-hex %s", hexbuf);
        }

        switch (S.state) {
        case NB_SESS_PRECOMM:
            handle_precomm(pkt, (size_t)n, now);
            break;
        case NB_SESS_AUTH:
            handle_auth(&r);
            break;
        case NB_SESS_READY:
            handle_ready(&r);
            break;
        case NB_SESS_PAIR_WAIT_READY:
        case NB_SESS_PAIR_WAIT_KEY:
        case NB_SESS_PAIR_VERIFY:
            handle_pair(&r, now);
            break;
        default:
            break;
        }
    }
}

void nb_session_tick(uint32_t now_ms)
{
    if (S.pend && (int32_t)(now_ms - S.pend_deadline) >= 0) {
        S.pend = false;
        if (S.io.on_read_timeout) {
            S.io.on_read_timeout(S.pend_board, S.pend_reg);
        }
    }

    switch (S.state) {
    case NB_SESS_PRECOMM:
        if ((int32_t)(now_ms - S.auth_deadline) >= 0) {
            if (S.precomm_tries < NB_PRECOMM_MAX_TRIES) {
                S.precomm_tries++;
                NB_LOGW(TAG, "0x5B 无响应，同链重发 (%u/%u)",
                        (unsigned)S.precomm_tries, (unsigned)NB_PRECOMM_MAX_TRIES);
                if (send_frame(S.cred.ble_board, 0x5B, 0x00, NULL, 0) != 0) {
                    session_fail("发送 0x5B 失败");
                    break;
                }
                S.auth_deadline = now_ms + NB_PRECOMM_RETRY_MS;
            } else {
                session_fail("握手超时");
            }
        }
        break;

    case NB_SESS_AUTH:
        if ((int32_t)(now_ms - S.auth_deadline) >= 0) {
            /* 0x5D 偶发丢包/车机稍慢: 同链重发一次（serial 递增, 车机视为新请求） */
            if (S.auth_tries < 2) {
                S.auth_tries++;
                NB_LOGW(TAG, "0x5D 无响应, 同链重发 (%u/2)", (unsigned)S.auth_tries);
                if (send_frame(S.cred.ble_board, 0x5D, 0x00,
                               S.cred.sn, S.cred.sn_len) != 0) {
                    session_fail("发送 0x5D 失败");
                    break;
                }
                S.auth_deadline = now_ms + NB_AUTH_TIMEOUT_MS;
            } else {
                session_fail("握手超时");
            }
        }
        break;

    case NB_SESS_PAIR_WAIT_READY:
    case NB_SESS_PAIR_WAIT_KEY: {
        uint32_t retry = (S.state == NB_SESS_PAIR_WAIT_READY)
                             ? NB_PAIR_RETRY_READY_MS
                             : NB_PAIR_RETRY_KEY_MS;
        if ((int32_t)(now_ms - S.pair_deadline) >= 0) {
            pair_fail((S.state == NB_SESS_PAIR_WAIT_KEY) ? "等待 P 键超时"
                                                         : "等待车机就绪超时");
            break;
        }
        if ((int32_t)(now_ms - S.last_5c_ms) >= (int32_t)retry) {
            if (send_frame(S.cred.ble_board, 0x5C, 0x00, S.newkey, sizeof(S.newkey)) == 0) {
                S.last_5c_ms = now_ms;
            }
        }
        break;
    }

    case NB_SESS_PAIR_VERIFY:
        if ((int32_t)(now_ms - S.auth_deadline) >= 0) {
            pair_fail("验证新密钥超时");
        }
        break;

    default:
        break;
    }
}

int nb_session_read(uint8_t board, uint8_t reg, uint8_t len, uint32_t now_ms)
{
    uint8_t plen = len;

    if (S.state != NB_SESS_READY) {
        return -1;
    }
    if (S.pend) {
        return -2;
    }
    if (send_frame(board, 0x01, reg, &plen, 1) != 0) {
        return -1;
    }
    S.pend = true;
    S.pend_board = board;
    S.pend_reg = reg;
    S.pend_deadline = now_ms + NB_REQ_TIMEOUT_MS;
    return 0;
}

bool nb_session_busy(void)
{
    return S.pend;
}

nb_sess_state_t nb_session_state(void)
{
    return S.state;
}

void nb_session_begin_pairing(uint32_t now_ms)
{
    (void)now_ms;
    S.pairing = true;
    S.pend = false;
    S.state = NB_SESS_IDLE;
    NB_LOGI(TAG, "进入配对模式（等待重新建链后发 0x5B）");
}

void nb_session_abort_pairing(void)
{
    S.pairing = false;
    S.pend = false;
    if (S.state != NB_SESS_READY) {
        S.state = NB_SESS_IDLE;
    }
}

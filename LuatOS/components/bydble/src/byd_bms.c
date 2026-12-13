// 比亚迪骑行堡垒电池 BMS 蓝牙读取组件 - 协议核
//
// 协议要点（以 https://byd.joytech.fun/ 实测代码为准）:
//   · 传输: NUS(6E400001-...) 通知特征回数据, 写特征发命令
//   · 帧格式: 全 ASCII hex 文本
//       命令: "F403" + addr(4hex) + len(2hex) + CRC(4hex)
//       响应: "F403" + len(2hex) + payload(len*2hex) + CRC(4hex)
//         ⚠ 响应不带 addr 回显, 第 4-5 字符是数据长度（docs/05-byd-bms.md 写错了）
//         ⚠ 完整帧长度 = 10 + len*2 字符
//   · CRC: Modbus CRC16（0xA001/0xFFFF）, 传输时小端序（低字节在前）
//   · 批量读: 0x1000 起 124 字节; 分块首选 60, 失败按 32/20/12/4 降级
//   · 广播 manufacturer data: ASCII 序列号 + LE16 电压(×0.01V) + LE16 电量(×0.1%)
//
// 线程模型:
//   · byd_bms_on_notify  —— NimBLE host 任务（BLE 收包）
//   · byd_bms_tick       —— worker 任务（轮询调度）
//   两者共享状态, 统一用内部互斥锁保护; 对外回调在锁外调用。

#include "byd_bms.h"

#include <string.h>
#include <stdio.h>
#include <ctype.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define TAG "BYD_BMS"

/* 单次最大响应帧: 6(F403+len) + 120(60B payload) + 4(CRC) = 130 字符 */
#define LINE_BUF_LEN 192

/* 分块尺寸降级表（对齐 byd.joytech.fun: [60,32,20,12,4]） */
static const uint8_t k_chunk_sizes[] = { 60, 32, 20, 12, 4 };
#define CHUNK_SIZE_COUNT (sizeof(k_chunk_sizes) / sizeof(k_chunk_sizes[0]))

#define RAW_TIMEOUT_MS        3000
#define CHUNK_TIMEOUT_MS      3000
#define DEGRADE_AFTER_FAILS   2       /* 连续作废几轮后降级分块 */
#define POLL_INTERVAL_DEFAULT 3000
#define POLL_INTERVAL_MIN     100     /* 5Hz 需要 200ms; 留点余量给更快刷新 */
#define POLL_INTERVAL_MAX     60000

/*
 * 快/慢双速轮询（为了 5Hz 的实时电压/电流/SoC）:
 *   · 快轮询: 只读 0x1000 起 60 字节(0..59), 覆盖 flags/时间戳/电压/电流/
 *     温度/压差/SoC/SoH/容量 —— 一次请求一次响应, 200ms 一轮很容易达成;
 *   · 慢轮询: 每 FULL_ROUND_EVERY 轮插一次 124 字节全量, 补齐电芯电压/
 *     均衡位图/温度探针/循环次数(这几个字段刷太快没意义)。
 * 快轮询只覆盖部分字段, 解析时保留上一轮全量的电芯/探针数据不覆盖。
 */
#define FAST_ROUND_LEN        60
#define FULL_ROUND_EVERY      10
#define FAST_CHUNK_TIMEOUT_MS 400     /* 快轮超时下限; 实际取 interval+200, 上限 3s */

/* 电芯电压合理性窗口（mV） */
#define CELL_MV_MIN 100
#define CELL_MV_MAX 5000
/* 总压合理性窗口（mV）: 5V ~ 90V */
#define PACK_MV_MIN 5000
#define PACK_MV_MAX 90000
/* 温度探针合理性窗口（℃, 对齐 Web 端过滤 |t|<100） */
#define PROBE_ABS_MAX 100
/* 电流 ±0.05A 以上判定充放电（对齐 Web 端） */
#define CURRENT_DEADBAND_CA 5
/* BLE 广播 manufacturer data 头部的 Company ID 长度（NimBLE 的
   adv_fields.mfg_data 含公司 ID, 序列号在其后） */
#define ADV_COMPANY_ID_LEN 2

typedef enum {
    POLL_IDLE = 0,      /* 无挂起分块 */
    POLL_WAIT,          /* 已发出分块, 等响应 */
} poll_state_t;

static struct {
    byd_bms_cb_t cb;
    SemaphoreHandle_t lock;

    /* notify 帧重组缓冲（ASCII hex） */
    char    line[LINE_BUF_LEN];
    int     line_len;

    /* 轮询状态 */
    poll_state_t st;
    uint8_t  chunk_size_idx;    /* 当前分块尺寸档位 */
    uint16_t round_off;         /* 本轮已收字节数 */
    uint16_t round_len;         /* 本轮目标长度: 60(快) / 124(全量) */
    uint8_t  fast_rounds;       /* 距上次全量轮已过的快轮数 */
    uint32_t round_start_ms;    /* 本轮起始时刻(用于等周期调度) */
    bool     retried;           /* 当前分块已重试过一次 */
    bool     round_active;      /* 一轮读取进行中 */
    uint8_t  consec_fails;      /* 连续作废轮数（触发降级） */
    uint32_t sent_at;           /* 当前分块发出时刻 */
    uint32_t next_round_at;     /* 下一轮起始时刻 */
    uint32_t interval_ms;

    /* 用户原始读请求 */
    bool     raw_pend;
    bool     raw_sent;
    bool     raw_retried;
    uint16_t raw_addr;
    uint8_t  raw_len;
    uint32_t raw_sent_at;

    /* 寄存器缓冲与快照 */
    uint8_t  regbuf[BYD_REG_BUF_LEN];
    byd_bms_data_t snap;
    bool     snap_valid;

    /* 原始读结果延迟投递（notify 在锁内解析, 回调必须放到锁外） */
    bool     raw_evt;
    bool     raw_evt_ok;
    uint16_t raw_evt_addr;
    uint8_t  raw_evt_len;
    uint8_t  raw_evt_buf[60];
} S;

/* ------------------------------------------------------------------ */
/* 基础工具                                                            */
/* ------------------------------------------------------------------ */

static uint32_t now_ms(void)
{
    return (uint32_t)(((uint64_t)xTaskGetTickCount()) * portTICK_PERIOD_MS);
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool hex_eq4(const char *s, const char *lit)
{
    for (int i = 0; i < 4; i++) {
        if (toupper((unsigned char)s[i]) != lit[i]) {
            return false;
        }
    }
    return true;
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int16_t le16s(const uint8_t *p)
{
    return (int16_t)le16(p);
}

uint16_t byd_modbus_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            if (crc & 1) {
                crc = (uint16_t)((crc >> 1) ^ 0xA001);
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

/** 组一帧读命令: "F403" + addr(4) + len(2) + CRC(4), 返回字符数 */
static int build_read_frame(uint16_t addr, uint8_t len, char *out, size_t outsz)
{
    uint8_t b[5] = { 0xF4, 0x03, (uint8_t)(addr >> 8), (uint8_t)(addr & 0xFF), len };
    uint16_t crc = byd_modbus_crc16(b, sizeof(b));
    int n = snprintf(out, outsz, "F403%04X%02X%02X%02X",
                     (unsigned)addr, (unsigned)len,
                     (unsigned)(crc & 0xFF), (unsigned)(crc >> 8));
    return (n > 0 && (size_t)n < outsz) ? n : 0;
}

static void send_cmd(const char *hex, size_t len)
{
    if (S.cb.on_cmd) {
        S.cb.on_cmd(hex, len);
    }
}

/** 当前分块尺寸 */
static uint8_t cur_chunk_size(void)
{
    return k_chunk_sizes[S.chunk_size_idx];
}

/** 本轮待取分块地址 */
static uint16_t cur_chunk_addr(void)
{
    return (uint16_t)(BYD_REG_BASE + S.round_off);
}

/** 本轮待取分块长度 */
static uint8_t cur_chunk_len(void)
{
    uint16_t remain = (uint16_t)(S.round_len - S.round_off);
    uint8_t sz = cur_chunk_size();
    return (remain < sz) ? (uint8_t)remain : sz;
}

/* ------------------------------------------------------------------ */
/* 寄存器解析（映射以 byd.joytech.fun 实测代码为准）                    */
/* ------------------------------------------------------------------ */

static void parse_registers(const uint8_t *buf, size_t len, byd_bms_data_t *d)
{
    bool full = (len >= BYD_REG_BUF_LEN);

    if (full) {
        memset(d, 0, sizeof(*d));   /* 全量轮从零重建 */
    }
    /* 快轮询(len=60)不 memset: 电芯/探针/均衡沿用上次全量轮的结果 */
    d->tick_ms = now_ms();

    /* 原始状态字节 0..15: 控制/保护/故障/告警/状态区 */
    memcpy(d->flags, buf, 16);
    d->mos_on = 0;
    if (buf[12] & 0x01) {
        d->mos_on |= 0x01;          /* 放电 MOS 开 */
    }
    if (buf[12] & 0x02) {
        d->mos_on |= 0x02;          /* 充电 MOS 开 */
    }
    d->timestamp = le32(buf + 16);

    d->voltage_mv      = le16(buf + 20);
    d->avg_current_ca  = le16s(buf + 24);
    d->current_ca      = le16s(buf + 26);
    d->temp_cell_x10   = le16s(buf + 28);
    d->temp_env_x10    = le16s(buf + 30);
    d->temp_mos_x10    = le16s(buf + 32);

    d->soc_x10    = le16(buf + 48);
    d->soh_x10    = le16(buf + 50);
    d->cap_remain_e3 = le32(buf + 52);
    d->cap_full_e3   = le32(buf + 56);
    if (len >= 62) {
        d->cycles = le16(buf + 60);
    }

    /* SoC 为 0 时用容量比兜底（对齐 Web 端） */
    if (d->soc_x10 == 0 && d->cap_full_e3 > 0) {
        d->soc_x10 = (uint16_t)((d->cap_remain_e3 * 1000) / d->cap_full_e3);
        if (d->soc_x10 > 1000) {
            d->soc_x10 = 1000;
        }
    }

    /* 充放电状态: 平均电流 ±0.05A 死区（对齐 Web 端）; 每轮重算 */
    d->charge_state = 0;
    if (d->avg_current_ca > CURRENT_DEADBAND_CA) {
        d->charge_state = 1;        /* 充电 */
    } else if (d->avg_current_ca < -CURRENT_DEADBAND_CA) {
        d->charge_state = 2;        /* 放电 */
    }

    if (full) {
        d->balance_mask = le32(buf + 64);

        /* 电芯串数: off 63 单字节, 截断保护 */
        int count = buf[63];
        if (count > BYD_CELL_MAX) {
            count = BYD_CELL_MAX;
        }
        d->cell_count = 0;
        for (int i = 0; i < count; i++) {
            uint16_t v = le16(buf + 68 + 2 * i);
            if (v < CELL_MV_MIN || v > CELL_MV_MAX) {
                break;              /* 越界值截断, 防脏数据撑爆 UI */
            }
            d->cell_mv[i] = v;
            d->cell_count++;
        }
    }

    /* 压差: 优先用 BMS 自算值（off 40, mV）, 为 0 时用电芯 max-min
       （快轮询没有新电芯数据, 沿用上次全量轮的 cell_mv 做兜底） */
    d->delta_mv = le16(buf + 40);
    if (d->delta_mv == 0 && d->cell_count >= 2) {
        uint16_t vmax = d->cell_mv[0], vmin = d->cell_mv[0];
        for (int i = 1; i < d->cell_count; i++) {
            if (d->cell_mv[i] > vmax) vmax = d->cell_mv[i];
            if (d->cell_mv[i] < vmin) vmin = d->cell_mv[i];
        }
        d->delta_mv = (uint16_t)(vmax - vmin);
    }

    if (full) {
        /* 温度探针 116/118/120/122: 过滤离谱值, 第 3/4 路为 0 视作未接（对齐 Web 端） */
        d->probe_count = 0;
        for (int i = 0; i < 4; i++) {
            int off = 116 + 2 * i;
            int16_t v = le16s(buf + off);
            if (v / 10 <= -PROBE_ABS_MAX || v / 10 >= PROBE_ABS_MAX) {
                continue;
            }
            if (i >= 2 && v == 0) {
                continue;
            }
            d->probe_x10[d->probe_count++] = v;
        }
    }

    /* 全部温度取 min/max（电芯/环境/MOS + 探针, 对齐 Web 端） */
    {
        int16_t temps[3 + 4];
        int n = 0;
        temps[n++] = d->temp_mos_x10;
        temps[n++] = d->temp_env_x10;
        temps[n++] = d->temp_cell_x10;
        for (int i = 0; i < d->probe_count; i++) {
            temps[n++] = d->probe_x10[i];
        }
        if (n > 0) {
            int16_t tmin = temps[0], tmax = temps[0];
            for (int i = 1; i < n; i++) {
                if (temps[i] < tmin) tmin = temps[i];
                if (temps[i] > tmax) tmax = temps[i];
            }
            d->temp_min_x10 = tmin;
            d->temp_max_x10 = tmax;
        }
    }

    /* 功率 = V × I（带符号）: A = ca/100, V = mv/1000 → W = ca*mv/100000 */
    d->power_w = (int32_t)(((int64_t)d->current_ca * (int64_t)d->voltage_mv) / 100000);
}

/* ------------------------------------------------------------------ */
/* 帧重组与分发                                                        */
/* ------------------------------------------------------------------ */

/** 丢弃缓冲头部直到下一个可能的 "F403" 同步点 */
static void resync_line(void)
{
    for (int i = 1; i + 3 < S.line_len; i++) {
        if (toupper((unsigned char)S.line[i]) == 'F' &&
            toupper((unsigned char)S.line[i + 1]) == '4' &&
            toupper((unsigned char)S.line[i + 2]) == '0' &&
            toupper((unsigned char)S.line[i + 3]) == '3') {
            memmove(S.line, S.line + i, (size_t)(S.line_len - i));
            S.line_len -= i;
            return;
        }
    }
    S.line_len = 0;
}

/**
 * 尝试解析一条完整响应帧。
 * 响应格式: "F403" + len(2hex) + payload(len*2hex) + CRC(4hex), 总长 10+len*2。
 * len 取自响应自身, 路由时与挂起请求的长度比对（响应不带 addr 回显）。
 * 返回 true 表示消费掉一帧（缓冲已前移）。
 */
static bool try_parse_frame(void)
{
    if (S.line_len < 12) {          /* 最短: 10 + 2（len=1） */
        return false;
    }
    if (!hex_eq4(S.line, "F403")) {
        resync_line();
        return false;
    }

    /* 响应自带长度字节 */
    int lhi = hex_val(S.line[4]), llo = hex_val(S.line[5]);
    if (lhi < 0 || llo < 0) {
        resync_line();
        return false;
    }
    uint8_t rlen = (uint8_t)((lhi << 4) | llo);
    if (rlen < 1 || rlen > 60) {
        resync_line();              /* 非法长度: 垃圾数据 */
        return false;
    }
    int expect = 10 + rlen * 2;
    if (S.line_len < expect) {
        return false;               /* 帧未收齐, 继续等 notify */
    }

    /* 路由: 用户原始读优先, 其次轮询分块; 长度对不上视作迟到/垃圾帧 */
    bool is_raw = false;
    if (S.raw_pend && S.raw_sent && S.raw_len == rlen) {
        is_raw = true;
    } else if (!(S.round_active && S.st == POLL_WAIT &&
                 cur_chunk_len() == rlen)) {
        resync_line();
        return false;
    }

    /* hex → 二进制: 头 3 字节(F4 03 len) + payload（CRC 不搬进 body） */
    uint8_t body[3 + 60];
    int nbytes = (expect - 4) / 2;  /* 去掉 CRC 的 4 个字符 / 2 = 3 + rlen */
    for (int i = 0; i < nbytes; i++) {
        int hi = hex_val(S.line[2 * i]);
        int lo = hex_val(S.line[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            resync_line();
            return false;
        }
        body[i] = (uint8_t)((hi << 4) | lo);
    }
    /* CRC 校验: 覆盖 body 全部字节(F4 03 len + payload),
       校验值在帧末 4 个字符(= 2*nbytes 起), 小端序（低字节在前） */
    int coff = 2 * nbytes;
    int c0 = hex_val(S.line[coff]);
    int c1 = hex_val(S.line[coff + 1]);
    int c2 = hex_val(S.line[coff + 2]);
    int c3 = hex_val(S.line[coff + 3]);
    if (c0 < 0 || c1 < 0 || c2 < 0 || c3 < 0) {
        resync_line();
        return false;
    }
    uint16_t crc_calc = byd_modbus_crc16(body, (size_t)nbytes);
    uint16_t crc_recv = (uint16_t)(((c0 << 4) | c1) | (((c2 << 4) | c3) << 8));
    if (crc_calc != crc_recv) {
        ESP_LOGW(TAG, "CRC 校验失败 len=%u calc=%04X recv=%04X",
                 (unsigned)rlen, (unsigned)crc_calc, (unsigned)crc_recv);
        resync_line();
        return false;
    }

    /* 消费掉本帧 */
    int rest = S.line_len - expect;
    if (rest > 0) {
        memmove(S.line, S.line + expect, (size_t)rest);
    }
    S.line_len = (rest > 0) ? rest : 0;

    if (is_raw) {
        S.raw_pend = false;
        S.raw_sent = false;
        ESP_LOGI(TAG, "原始读响应 len=%u", (unsigned)rlen);
        /* 锁内只暂存结果, 回调由 byd_bms_on_notify 在锁外投递 */
        S.raw_evt = true;
        S.raw_evt_ok = true;
        S.raw_evt_addr = S.raw_addr;
        S.raw_evt_len = rlen;
        memcpy(S.raw_evt_buf, body + 3, rlen);
        return true;
    }

    /* 轮询分块: 写入 regbuf 并推进 */
    memcpy(S.regbuf + S.round_off, body + 3, rlen);
    S.round_off = (uint16_t)(S.round_off + rlen);
    S.st = POLL_IDLE;
    ESP_LOGD(TAG, "分块 ok len=%u off->%u", (unsigned)rlen,
             (unsigned)S.round_off);
    return true;
}

void byd_bms_on_notify(const uint8_t *data, size_t len)
{
    bool deliver_raw = false;
    bool raw_ok = false;
    uint16_t raw_addr = 0;
    uint8_t raw_len = 0;
    uint8_t raw_buf[60];

    if (!data || len == 0) {
        return;
    }
    if (!S.lock || xSemaphoreTake(S.lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    for (size_t i = 0; i < len; i++) {
        char c = (char)data[i];
        /* 只收 hex 字符, 其它（如回显垃圾）直接丢 */
        if (hex_val(c) < 0) {
            S.line_len = 0;
            continue;
        }
        if (S.line_len < LINE_BUF_LEN - 1) {
            S.line[S.line_len++] = c;
        } else {
            S.line_len = 0;         /* 溢出保护 */
            ESP_LOGW(TAG, "帧缓冲溢出, 重置");
        }
    }
    /* 循环消费: 一包 notify 里可能有多帧 */
    while (try_parse_frame()) {
    }
    /* 原始读结果搬出锁外再投递, 避免回调里再入 byd_bms_* 死锁 */
    if (S.raw_evt) {
        deliver_raw = true;
        raw_ok = S.raw_evt_ok;
        raw_addr = S.raw_evt_addr;
        raw_len = S.raw_evt_len;
        memcpy(raw_buf, S.raw_evt_buf, raw_len);
        S.raw_evt = false;
    }
    xSemaphoreGive(S.lock);

    if (deliver_raw && S.cb.on_raw) {
        S.cb.on_raw(raw_addr, raw_ok ? raw_buf : NULL, raw_ok ? raw_len : 0);
    }
}

/* ------------------------------------------------------------------ */
/* 轮询调度                                                            */
/* ------------------------------------------------------------------ */

static bool send_chunk(void)
{
    char frame[24];
    int n = build_read_frame(cur_chunk_addr(), cur_chunk_len(),
                             frame, sizeof(frame));
    if (n <= 0) {
        return false;
    }
    send_cmd(frame, (size_t)n);
    S.st = POLL_WAIT;
    S.retried = false;
    S.sent_at = now_ms();
    return true;
}

static void abort_round(void)
{
    S.round_active = false;
    S.st = POLL_IDLE;
    S.consec_fails++;
    if (S.consec_fails >= DEGRADE_AFTER_FAILS &&
        S.chunk_size_idx + 1 < CHUNK_SIZE_COUNT) {
        S.chunk_size_idx++;
        S.consec_fails = 0;
        ESP_LOGW(TAG, "连续失败, 分块降级到 %uB", (unsigned)cur_chunk_size());
    }
    S.next_round_at = now_ms() + S.interval_ms;
    ESP_LOGW(TAG, "本轮读取作废, %ums 后重试", (unsigned)S.interval_ms);
}

void byd_bms_tick(uint32_t now)
{
    if (!S.lock) {
        return;
    }
    bool snapshot_ready = false;
    byd_bms_data_t snap_out;

    if (xSemaphoreTake(S.lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }

    /* 1) 用户原始读请求优先 */
    if (S.raw_pend) {
        if (!S.raw_sent) {
            char frame[24];
            int n = build_read_frame(S.raw_addr, S.raw_len, frame, sizeof(frame));
            if (n > 0) {
                send_cmd(frame, (size_t)n);
                S.raw_sent = true;
                S.raw_retried = false;
                S.raw_sent_at = now;
            }
        } else if ((uint32_t)(now - S.raw_sent_at) >= RAW_TIMEOUT_MS) {
            if (!S.raw_retried) {
                char frame[24];
                int n = build_read_frame(S.raw_addr, S.raw_len, frame, sizeof(frame));
                if (n > 0) {
                    send_cmd(frame, (size_t)n);
                    S.raw_retried = true;
                    S.raw_sent_at = now;
                    ESP_LOGW(TAG, "原始读超时, 重试 addr=0x%04X", (unsigned)S.raw_addr);
                }
            } else {
                uint16_t addr = S.raw_addr;
                S.raw_pend = false;
                S.raw_sent = false;
                ESP_LOGW(TAG, "原始读两次超时 addr=0x%04X", (unsigned)addr);
                if (S.cb.on_raw) {
                    S.cb.on_raw(addr, NULL, 0);     /* NULL payload = 超时 */
                }
            }
        }
        /* 原始读占用链路期间不发起轮询分块, 避免响应混流 */
        xSemaphoreGive(S.lock);
        return;
    }

    /* 2) 轮询分块调度 */
    if (!S.round_active) {
        if ((int32_t)(now - S.next_round_at) >= 0) {
            S.round_active = true;
            S.round_off = 0;
            S.st = POLL_IDLE;
            S.round_start_ms = now;
            /* 慢轮询穿插: 每 FULL_ROUND_EVERY 轮做一次 124B 全量,
               其余轮只读前 60B(电压/电流/温度/压差/SoC/容量) */
            if ((uint8_t)(S.fast_rounds + 1) >= FULL_ROUND_EVERY) {
                S.round_len = BYD_REG_BUF_LEN;
                S.fast_rounds = 0;
            } else {
                S.round_len = FAST_ROUND_LEN;
                S.fast_rounds++;
            }
            send_chunk();
        }
    } else {
        /* 快轮超时按间隔自适应: interval+200ms(下限 400) —— 间隔拉长到 400ms 时
           仍留 200ms 余量给 BMS 响应, 避免"比间隔还短"导致每轮都判超时 */
        uint32_t timeout = CHUNK_TIMEOUT_MS;
        if (S.round_len <= FAST_ROUND_LEN) {
            timeout = S.interval_ms + 200;
            if (timeout < FAST_CHUNK_TIMEOUT_MS) {
                timeout = FAST_CHUNK_TIMEOUT_MS;
            }
            if (timeout > CHUNK_TIMEOUT_MS) {
                timeout = CHUNK_TIMEOUT_MS;
            }
        }

        if (S.st == POLL_WAIT && (uint32_t)(now - S.sent_at) >= timeout) {
            /* 全量轮失败重试一次(要补齐电芯); 快轮失败直接作废,
               否则一次丢包会连拖两轮 */
            if (S.round_len > FAST_ROUND_LEN && !S.retried) {
                ESP_LOGW(TAG, "分块 off=%u 超时, 重试", (unsigned)S.round_off);
                send_chunk();
                S.retried = true;
            } else {
                abort_round();
            }
        } else if (S.st == POLL_IDLE) {
            if (S.round_off >= S.round_len) {
                /* 本轮收齐: 先结束本轮, 再校验总压合理性出快照 */
                S.round_active = false;
                /* 以本轮起始时刻对齐, 让 5Hz 是等周期(轮询耗时不吃掉间隔) */
                uint32_t next = S.round_start_ms + S.interval_ms;
                S.next_round_at = ((int32_t)(next - now) > 0) ? next : now;
                uint16_t mv = le16(S.regbuf + 20);
                if (mv >= PACK_MV_MIN && mv <= PACK_MV_MAX) {
                    parse_registers(S.regbuf, S.round_len, &S.snap);
                    S.snap_valid = true;
                    snap_out = S.snap;
                    snapshot_ready = true;
                    S.consec_fails = 0;
                } else {
                    ESP_LOGW(TAG, "总压越界 %umV, 丢弃本轮", (unsigned)mv);
                    S.consec_fails++;
                }
            } else {
                send_chunk();
            }
        }
    }

    xSemaphoreGive(S.lock);

    if (snapshot_ready && S.cb.on_snapshot) {
        S.cb.on_snapshot(&snap_out);        /* 锁外回调 */
    }
}

/* ------------------------------------------------------------------ */
/* 对外 API                                                            */
/* ------------------------------------------------------------------ */

void byd_bms_init(const byd_bms_cb_t *cb)
{
    memset(&S, 0, sizeof(S));
    if (cb) {
        S.cb = *cb;
    }
    S.interval_ms = POLL_INTERVAL_DEFAULT;
    S.round_len = BYD_REG_BUF_LEN;
    S.fast_rounds = FULL_ROUND_EVERY - 1;   /* 首轮走全量, 连上就能看到电芯 */
    S.lock = xSemaphoreCreateMutex();
}

void byd_bms_reset(void)
{
    if (!S.lock || xSemaphoreTake(S.lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    bool raw_timeout = S.raw_pend;
    uint16_t raw_addr = S.raw_addr;
    S.line_len = 0;
    S.st = POLL_IDLE;
    S.round_active = false;
    S.round_off = 0;
    S.round_len = BYD_REG_BUF_LEN;   /* 重连后先走一轮全量, 补齐电芯 */
    S.fast_rounds = FULL_ROUND_EVERY - 1;
    S.next_round_at = now_ms() + 1000;
    S.raw_pend = false;
    S.raw_sent = false;
    xSemaphoreGive(S.lock);

    if (raw_timeout && S.cb.on_raw) {
        S.cb.on_raw(raw_addr, NULL, 0);     /* 断链视作超时 */
    }
}

void byd_bms_set_interval(uint32_t ms)
{
    if (ms < POLL_INTERVAL_MIN) {
        ms = POLL_INTERVAL_MIN;
    }
    if (ms > POLL_INTERVAL_MAX) {
        ms = POLL_INTERVAL_MAX;
    }
    if (S.lock && xSemaphoreTake(S.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        S.interval_ms = ms;
        xSemaphoreGive(S.lock);
    }
}

uint32_t byd_bms_interval(void)
{
    return S.interval_ms ? S.interval_ms : POLL_INTERVAL_DEFAULT;
}

bool byd_bms_snapshot(byd_bms_data_t *out)
{
    if (!out || !S.lock || xSemaphoreTake(S.lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return false;
    }
    bool ok = S.snap_valid;
    if (ok) {
        *out = S.snap;
    }
    xSemaphoreGive(S.lock);
    return ok;
}

bool byd_bms_request(uint16_t addr, uint8_t len)
{
    if (len < 1 || len > 60) {
        return false;
    }
    if (!S.lock || xSemaphoreTake(S.lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return false;
    }
    bool ok = !S.raw_pend;
    if (ok) {
        S.raw_pend = true;
        S.raw_sent = false;
        S.raw_retried = false;
        S.raw_addr = addr;
        S.raw_len = len;
    }
    xSemaphoreGive(S.lock);
    return ok;
}

bool byd_bms_request_busy(void)
{
    return S.raw_pend;
}

bool byd_bms_parse_adv(const uint8_t *mfr, size_t len, byd_adv_snap_t *out)
{
    if (!mfr || !out || len < 6) {
        return false;
    }
    /* 尾部 4 字节固定为 LE16 电压(mV) + LE16 电量(×0.1%), 从尾部定位,
       不受序列号长度/内容影响（旧的"从头找非打印字节"在电压低字节
       恰好落在 0x20~0x7E 时会错位） */
    uint16_t mv  = le16(mfr + len - 4);
    uint16_t soc = le16(mfr + len - 2);
    if (mv < PACK_MV_MIN || soc > 1000) {
        return false;
    }

    /* 序列号: 中间段的可打印 ASCII。NimBLE 的 mfg_data 头部含 2 字节
       Company ID（通常不可打印）; 但直接传裸序列号时不能吃掉前 2 字符,
       所以从 0 / 2 两个起点各取一次可打印串, 用更长的那个 */
    size_t sn_off = 0, sn_len = 0;
    for (size_t base = 0; base <= ADV_COMPANY_ID_LEN && base < len - 4;
         base += ADV_COMPANY_ID_LEN) {
        size_t i = base;
        while (i < len - 4 && mfr[i] >= 0x20 && mfr[i] <= 0x7E) {
            i++;
        }
        if (i - base > sn_len) {
            sn_len = i - base;
            sn_off = base;
        }
    }
    if (sn_len < 2) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    if (sn_len > sizeof(out->sn) - 1) {
        sn_len = sizeof(out->sn) - 1;
    }
    memcpy(out->sn, mfr + sn_off, sn_len);
    out->voltage_mv = mv;
    out->soc_x10 = soc;
    out->valid = true;
    return true;
}

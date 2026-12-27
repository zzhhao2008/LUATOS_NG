/*
@module  nbdash
@summary 九号(Ninebot)车机蓝牙配对与车辆信息读取
@version 1.0
@date    2026.12.09
@tag LUAT_USE_NBDASH
@usage
-- 本库封装 ESP32-NBDASH 的 Ninebot BLE 协议(0x5B/0x5C/0x5D 握手 + 加密寄存器读取)
-- 通过 BLE 连接九号车机的 NUS 服务, 完成配对并周期性读取车速/电量/电压等遥测数据
-- 依赖 sys_pub 事件框架(可选), 建议使用 nbdash.on(event, func) 注册回调
-- 注意: 本库自建 NimBLE 主机, 与 nimble 库不能同时使用

-- 首次配对(自动发现车机):
nbdash.start()                          -- 自动扫描"像 Ninebot"的设备
nbdash.on("found", function(name)
    log.info("nbdash", "发现车机", name)
    -- 把广播名存起来, 它是密钥派生材料, 必须与配对时一致
end)
nbdash.on("connected", function(mtu)
    log.info("nbdash", "已连接 MTU", mtu)
    nbdash.pair()                       -- 发起配对, 之后按车上的 P 键
end)
nbdash.on("pair_done", function(key)
    -- key 为 32 字节新密钥, 与广播名一起用 fskv 持久化
    fskv.set("nb_name", nbdash.target())
    fskv.set("nb_key", key)
end)

-- 日常使用(已配对):
nbdash.cred(fskv.get("nb_name"), fskv.get("nb_key"))  -- 设置凭证
nbdash.start(fskv.get("nb_name"))                     -- 定点连接
nbdash.on("ready", function()
    log.info("nbdash", "认证通过, 可以读车了")
end)
sys.taskInit(function()
    while 1 do
        local info = nbdash.info()
        if info then
            log.info("nbdash", json.encode(info))
        end
        sys.wait(500)
    end
end)
*/

#include "luat_base.h"
#include "luat_msgbus.h"
#include "luat_mem.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include <string.h>
#include <stdio.h>

#include "nb_ble.h"
#include "nb_session.h"
#include "nb_telemetry.h"
#include "nb_config.h"
#ifdef LUAT_USE_WLAN
#include "luat_wlan.h"
#endif

#define LUAT_LOG_TAG "nbdash"
#include "luat_log.h"

/* ---------------- 事件定义 ---------------- */

typedef enum {
    EV_FOUND = 0,
    EV_CONNECTED,
    EV_DISCONNECTED,
    EV_STATE,
    EV_READY,
    EV_FAIL,
    EV_PAIR_READY,
    EV_PAIR_DONE,
    EV_PAIR_FAIL,
    EV_READ,
    EV_READ_TIMEOUT,
    EV_SCAN,
    EV_SCAN_DONE,
    EV_COUNT,
} nb_ev_t;

static const char *const k_ev_names[EV_COUNT] = {
    "found", "connected", "disconnected", "state", "ready", "fail",
    "pair_ready", "pair_done", "pair_fail", "read", "read_timeout",
    "scan", "scan_done",
};

static const char *const k_pub_names[EV_COUNT] = {
    "NBDASH_FOUND", "NBDASH_CONNECTED", "NBDASH_DISCONNECTED", "NBDASH_STATE",
    "NBDASH_READY", "NBDASH_FAIL", "NBDASH_PAIR_READY", "NBDASH_PAIR_DONE",
    "NBDASH_PAIR_FAIL", "NBDASH_READ", "NBDASH_READ_TIMEOUT",
    "NBDASH_SCAN", "NBDASH_SCAN_DONE",
};

/* 扫描结果事件载荷 */
typedef struct {
    uint8_t mac[6];
    int16_t rssi;
    char    name[33];
} scan_result_t;

/* 轮询分层（按仪表实际需求裁剪, 避免无数据字段拖慢车速）:
   最快    : 车速、功率（间隔 0, 受全局 poll_ms 节拍门控, 默认 200ms）
   1Hz     : 电压、档位
   10s     : 电量、剩余续航、单次旅程时间、单次距离、锁车状态
   不轮询  : 极速、均速、胎压胎温、主电源(VCU)、氮气（需要时用 raw_read 读）
   失败冷却中的字段自动跳过, 不支持的寄存器不会再反复白占 450ms 超时。 */
typedef struct {
    nb_field_t f;
    uint32_t   interval_ms;
} nb_poll_spec_t;

/* 高频组: 两者交替读, 组内间隔 0（实际节拍由全局 poll_ms 门控, 随其自动降频） */
static const nb_field_t k_hf_plan[] = { NB_F_SPEED, NB_F_POWER };
#define NB_HF_COUNT (sizeof(k_hf_plan) / sizeof(k_hf_plan[0]))

/* 中/低频组: 按 interval 降序排列, 到期优先（大间隔在前, 避免被 1Hz 挤掉） */
static const nb_poll_spec_t k_slow_plan[] = {
    { NB_F_BATTERY,      10000 },
    { NB_F_RANGE_REMAIN, 10000 },
    { NB_F_TRIP_TIME,    10000 },
    { NB_F_TRIP_DIST,    10000 },
    { NB_F_DIS_STATUS,   10000 },
    { NB_F_RANGE_EST,    30000 },   /* 仅当 0x25 无数据时的兜底预估 */
    { NB_F_VOLTAGE,       1000 },
    { NB_F_GEAR,          1000 },
};
#define NB_SLOW_COUNT (sizeof(k_slow_plan) / sizeof(k_slow_plan[0]))

/* 电压备用探测候选（对齐原版 nb_poller: 0x33 无数据时逐个试探） */
static const nb_reg_t k_volt_cand[] = {
    { 0x01, 0x33, 2 },
    { 0x07, 0x1A, 2 },
    { 0x06, 0x1A, 2 },
    { 0x05, 0x1A, 2 },
    { 0x01, 0xB1, 2 },
};
#define NB_VOLT_CAND_COUNT (sizeof(k_volt_cand) / sizeof(k_volt_cand[0]))

/* ---------------- 全局状态 ---------------- */

static struct {
    bool     ble_inited;         /* NimBLE 已初始化 */
    bool     started;            /* 用户已调用 start/connect, worker 负责自动重连 */
    bool     scanning;           /* 仅扫描模式进行中（不连接） */
    bool     pairing;            /* 配对流程进行中（防止 pair() 重入导致断链循环） */

    /* 仅扫描延迟启动（协议栈异步 sync 未完成 / 旧链路尚未释放时自动重试） */
    bool     scan_pend;
    uint32_t scan_at;
    uint32_t scan_timeout;

    /* 配对期间受控恢复（对齐原版 App: 仅早期阶段允许 ≤2 次重连） */
    bool     pair_reconn;        /* 待执行一次配对重连 */
    uint32_t pair_reconn_at;     /* 重连时刻 */
    int      pair_recov;         /* 已用恢复次数 */
    bool     pair_int_disc;      /* pair() 主动断链, 不消耗恢复次数 */

    /* 连续会话失败计数（熔断: 达到阈值停止自动重连） */
    int      fail_streak;

    /* 原始寄存器读请求（nbdash.raw_read） */
    bool     user_pend;
    uint8_t  user_board;
    uint8_t  user_reg;

    /* 轮询调度状态（分层：车速/功率交替 + 每 3 次插 1 次低频） */
    uint32_t poll_ms;            /* 运行期轮询间隔(0 = 用 CONFIG_NB_POLL_INTERVAL_MS) */
    uint8_t  hf_step;
    uint8_t  polls_since_low;
    uint32_t last_poll_ms;
    uint32_t last_start_ms;
    bool     last_start_scan;    /* 上次重连发起的是扫描(限时), 退避从扫描结束后算 */
    uint32_t reconn_ms;          /* 自动重连退避间隔, 连接成功后归零 */

    /* 字段读取失败冷却（避免不支持的寄存器每轮白占 450ms 超时） */
    uint32_t cool_until[NB_F_COUNT];
    uint32_t last_read_ms[NB_F_COUNT];   /* 各字段上次发起读取的时刻（分层调度用） */
    uint8_t  fail_count[NB_F_COUNT];

    /* 电压寄存器候选探测 */
    uint8_t  volt_cand;
    bool     volt_locked;

    /* 遥测快照 */
    nb_telemetry_t tele;
    SemaphoreHandle_t lock;
} G;

/* 回调注册表存放在 lua registry 中, 以本地址为 key */
static int reg_key;

/* ---------------- 时钟 ---------------- */

static uint32_t nb_now_ms(void)
{
    return (uint32_t)(((uint64_t)xTaskGetTickCount()) * portTICK_PERIOD_MS);
}

/* ---------------- 事件派发 ---------------- */

/* msgbus handler 前置声明（实现在 Lua 任务上下文一节） */
static int nbdash_ev_handler(lua_State *L, void *ptr);

/* 把一个事件投递到 msgbus; data/len 为可选附带数据(拷贝, 由 handler 释放)
   约定: 事件参数放在 msg.arg2（handler 读取 arg2）, a2 为保留位 */
static void push_ev(nb_ev_t ev, int a1, int a2, const void *data, size_t len)
{
    rtos_msg_t msg = {0};
    (void)a2;
    msg.arg1 = (int)ev;
    msg.arg2 = a1;
    if (data && len) {
        void *p = luat_heap_malloc(len);
        if (!p) {
            LLOGW("事件缓冲分配失败, 丢弃 %s", k_ev_names[ev]);
            return;
        }
        memcpy(p, data, len);
        msg.ptr = p;
    }
    msg.handler = nbdash_ev_handler;
    luat_msgbus_put(&msg, 0);
}

/* ---------------- BLE 回调（NimBLE host 任务上下文） ---------------- */

static void ble_on_found(const char *name, int rssi, const uint8_t *mac)
{
    /* 自动发现连接模式下: 广播名是 KDF 材料, 自动填入凭证 */
    if (!G.scanning) {
        nb_credentials_t cred = *nb_session_credentials();
        if (cred.ble_name[0] == '\0' && name[0] != '\0') {
            strncpy(cred.ble_name, name, sizeof(cred.ble_name) - 1);
            nb_session_set_credentials(&cred);
        }
        push_ev(EV_FOUND, 0, 0, name, strlen(name) + 1);
        return;
    }
    /* 仅扫描模式: 上报 name/rssi/mac */
    scan_result_t r;
    memset(&r, 0, sizeof(r));
    r.rssi = (int16_t)rssi;
    if (mac) {
        memcpy(r.mac, mac, 6);
    }
    strncpy(r.name, name, sizeof(r.name) - 1);
    push_ev(EV_SCAN, 0, 0, &r, sizeof(r));
}

static void ble_on_scan_done(void)
{
    G.scanning = false;
    push_ev(EV_SCAN_DONE, 0, 0, NULL, 0);
}

static void ble_on_connected(uint16_t mtu)
{
    const nb_credentials_t *c = nb_session_credentials();
    uint8_t h[20] = {0};

    G.reconn_ms = 0;            /* 连接成功, 重连退避归零 */
    G.last_start_scan = false;
    /* 关键诊断: 每次建链时打印实际使用的凭证, 便于对比"配对时"与"重启后"是否一致 */
    nb_sha1(c->key, c->key_len, h);
    LLOGI("链路就绪 MTU=%u cred name='%s' key_len=%u keyhash=%02X%02X sn_len=%u",
          (unsigned)mtu, c->ble_name, (unsigned)c->key_len, h[0], h[1],
          (unsigned)c->sn_len);
    nb_session_on_connected(nb_now_ms());
    push_ev(EV_CONNECTED, (int)mtu, 0, NULL, 0);
}

static void ble_on_disconnected(int reason)
{
    /* 对齐原版 App 的配对断链策略:
       - pair() 主动断链 → 1.5s 后定点重连（不消耗恢复次数）
       - 早期阶段(0x5B/等待车机就绪)意外断链 → ≤2 次受控重连
       - 等待P键/验证阶段断链 → 立即配对失败（车辆此时应保持连接） */
    nb_sess_state_t st = nb_session_state();
    nb_session_on_disconnected();

    /* 掉线后快照立即失效: 否则 info() 会一直返回掉线前的旧值, UI 冻结 */
    if (G.lock && xSemaphoreTake(G.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        nb_telemetry_reset(&G.tele);
        xSemaphoreGive(G.lock);
    }
    memset(G.cool_until, 0, sizeof(G.cool_until));
    memset(G.fail_count, 0, sizeof(G.fail_count));
    memset(G.last_read_ms, 0, sizeof(G.last_read_ms));
    G.polls_since_low = 0;

    push_ev(EV_DISCONNECTED, reason, 0, NULL, 0);

    if (G.pairing) {
        uint32_t now = nb_now_ms();
        if (G.pair_int_disc) {
            G.pair_int_disc = false;
            G.pair_reconn = true;
            G.pair_reconn_at = now + 1500;
        } else if (st == NB_SESS_PRECOMM || st == NB_SESS_PAIR_WAIT_READY) {
            if (G.pair_recov < 2) {
                G.pair_recov++;
                G.pair_reconn = true;
                G.pair_reconn_at = now + 1500;
                LLOGW("配对早期断链, 1.5s 后定点重连 (恢复 %d/2)", G.pair_recov);
            } else {
                G.pairing = false;
                push_ev(EV_PAIR_FAIL, 0, 0,
                        "链路反复断开，配对中止", strlen("链路反复断开，配对中止") + 1);
            }
        } else {
            G.pairing = false;
            push_ev(EV_PAIR_FAIL, 0, 0,
                    "等待按P键期间链路断开", strlen("等待按P键期间链路断开") + 1);
        }
    }
}

static void ble_on_data(const uint8_t *data, size_t len)
{
    nb_session_on_data(data, len);
}

/* ---------------- 会话回调 ---------------- */

static int sess_write(const uint8_t *data, size_t len)
{
    return nb_ble_write(data, len);
}

static void sess_on_state(nb_sess_state_t st, const char *msg)
{
    push_ev(EV_STATE, (int)st, 0, msg, strlen(msg) + 1);
}

static void sess_on_fail(const char *reason)
{
    bool was_pairing = G.pairing;

    /* 连续失败熔断: 达到阈值后停止自动重连, 交还控制权给 Lua */
    G.fail_streak++;
    if (G.fail_streak >= 5) {
        G.fail_streak = 0;
        G.started = false;
        LLOGE("连续会话失败, 已停止自动重连; 排查后重新调用 nbdash.connect()");
    }

    if (was_pairing) {
        /* 配对期间握手失败: 终止配对流程, 避免"链路活着但会话已死"的僵持 */
        G.pairing = false;
        G.pair_reconn = false;
        G.pair_int_disc = false;
    }

    /* 关键: 会话失败后链路已不可用, 必须主动断链让 worker 重新握手。
       原版 App 在 0x5B 被拒 / 0x5D 不匹配时同样 disconnect;
       否则 worker 只依据 nb_ble_connected() 判断, 链路还挂着就永不重连。 */
    if (G.ble_inited && nb_ble_connected()) {
        nb_ble_stop();
    }

    if (was_pairing) {
        push_ev(EV_PAIR_FAIL, 0, 0, reason, strlen(reason) + 1);
    } else {
        push_ev(EV_FAIL, 0, 0, reason, strlen(reason) + 1);
    }
}

static void sess_on_ready(void)
{
    G.fail_streak = 0;
    push_ev(EV_READY, 0, 0, NULL, 0);
}

/* ---------------- 字段映射与失败冷却 ---------------- */

/** 寄存器 → 字段（含电压备用候选，对齐原版 nb_app.c 的 field_from_reg） */
static nb_field_t field_from_reg(uint8_t board, uint8_t reg)
{
    for (int i = 0; i < NB_F_COUNT; i++) {
        const nb_reg_t *r = nb_field_reg((nb_field_t)i);
        if (r && r->board == board && r->reg == reg) {
            return (nb_field_t)i;
        }
    }
    if (reg == 0x1A && (board == 0x05 || board == 0x06 || board == 0x07)) {
        return NB_F_VOLTAGE;
    }
    if (reg == 0xB1 && board == 0x01) {
        return NB_F_VOLTAGE;
    }
    return NB_F_COUNT;
}

/** 记录一次字段读取结果: 成功清零冷却; 失败按 15s→30s→…→300s 退避 */
static void note_field_result(nb_field_t f, bool ok)
{
    if ((int)f < 0 || f >= NB_F_COUNT) {
        return;
    }
    if (ok) {
        G.fail_count[f] = 0;
        G.cool_until[f] = 0;
        if (f == NB_F_VOLTAGE && !G.volt_locked) {
            const nb_reg_t *v = &k_volt_cand[G.volt_cand % NB_VOLT_CAND_COUNT];
            G.volt_locked = true;
            LLOGI("电压寄存器已锁定: 0x%02X:0x%02X", v->board, v->reg);
        }
        return;
    }

    /* 电压未锁定时直接切下一个候选, 不进入冷却（对齐原版策略） */
    if (f == NB_F_VOLTAGE && !G.volt_locked) {
        G.volt_cand = (uint8_t)((G.volt_cand + 1) % NB_VOLT_CAND_COUNT);
        G.last_read_ms[f] = 0;   /* 立即尝试下一个候选, 不等 1Hz 周期 */
        LLOGW("电压候选无有效回包, 切换到候选 %u", (unsigned)G.volt_cand);
        return;
    }

    if (G.fail_count[f] < 0xFF) {
        G.fail_count[f]++;
    }
    uint32_t cd = 15000;
    for (uint8_t i = 1; i < G.fail_count[f] && cd < 300000; i++) {
        cd *= 2;
    }
    if (cd > 300000) {
        cd = 300000;
    }
    G.cool_until[f] = nb_now_ms() + cd;
    LLOGW("字段 %s 读取失败(第 %u 次), 冷却 %u ms",
          nb_field_name(f), (unsigned)G.fail_count[f], (unsigned)cd);
}

static void sess_on_read(uint8_t board, uint8_t reg,
                         const uint8_t *payload, uint8_t len)
{
    /* 写入遥测快照（仅匹配已知字段/电压候选） */
    nb_field_t f = field_from_reg(board, reg);
    if ((int)f < NB_F_COUNT) {
        bool applied = false;
        bool ok = false;
        if (xSemaphoreTake(G.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
            applied = true;
            ok = nb_telemetry_apply(&G.tele, f, payload, len, nb_now_ms());
            xSemaphoreGive(G.lock);
        }
        /* 只有真正解码过才更新冷却; 偶发拿不到锁不应把字段判成失效 */
        if (applied) {
            note_field_result(f, ok);
        }
    }
    /* 用户原始读请求的回包 */
    if (G.user_pend && G.user_board == board && G.user_reg == reg) {
        G.user_pend = false;
        uint8_t buf[1 + 1 + NB_MAX_PAYLOAD];
        buf[0] = board;
        buf[1] = reg;
        if (len > NB_MAX_PAYLOAD) {
            len = NB_MAX_PAYLOAD;
        }
        memcpy(buf + 2, payload, len);
        push_ev(EV_READ, len, 0, buf, (size_t)len + 2);
    }
}

static void sess_on_read_timeout(uint8_t board, uint8_t reg)
{
    nb_field_t f = field_from_reg(board, reg);
    if ((int)f < NB_F_COUNT) {
        note_field_result(f, false);
    }
    if (G.user_pend && G.user_board == board && G.user_reg == reg) {
        G.user_pend = false;
        push_ev(EV_READ_TIMEOUT, (board << 8) | reg, 0, NULL, 0);
    }
}

static void sess_on_pair_ready(void)
{
    push_ev(EV_PAIR_READY, 0, 0, NULL, 0);
}

static void sess_on_pair_done(const uint8_t key[32])
{
    /* 配对成功: 新密钥存入本地凭证, 由 Lua 层负责持久化 */
    G.pairing = false;
    G.fail_streak = 0;
    nb_credentials_t cred = *nb_session_credentials();
    memcpy(cred.key, key, 32);
    cred.key_len = 32;
    nb_session_set_credentials(&cred);
    push_ev(EV_PAIR_DONE, 0, 0, key, 32);

    /* 对齐原版 App: 配对成功后主动断链, 让车机结束配对会话并把新密钥落盘;
       1.5s 后由 worker 用新密钥重新走 0x5B/0x5D 认证。
       若直接停在配对会话上继续读, 车机侧密钥可能尚未持久化,
       下次开机 0x5D 会因 MAC 不匹配被车机静默丢弃(表现为"握手超时")。 */
    if (G.ble_inited && nb_ble_connected()) {
        G.reconn_ms = 1500;
        G.last_start_ms = nb_now_ms();
        nb_ble_stop();
    }
}

static void sess_on_pair_fail(const char *reason)
{
    G.pairing = false;
    G.pair_reconn = false;
    G.pair_int_disc = false;

    /* 配对失败但链路可能还活着（如等待 P 键超时）:
       主动断开让 worker 重新握手, 否则会话停在 IDLE 而链路挂着, 永不重连 */
    if (G.ble_inited && nb_ble_connected()) {
        nb_ble_stop();
    }
    push_ev(EV_PAIR_FAIL, 0, 0, reason, strlen(reason) + 1);
}

static const nb_session_io_t k_sess_io = {
    .write = sess_write,
    .now_ms = nb_now_ms,
    .on_state = sess_on_state,
    .on_fail = sess_on_fail,
    .on_ready = sess_on_ready,
    .on_read = sess_on_read,
    .on_read_timeout = sess_on_read_timeout,
    .on_pair_ready = sess_on_pair_ready,
    .on_pair_done = sess_on_pair_done,
    .on_pair_fail = sess_on_pair_fail,
};

static const nb_ble_cb_t k_ble_cb = {
    .on_found = ble_on_found,
    .on_scan_done = ble_on_scan_done,
    .on_connected = ble_on_connected,
    .on_disconnected = ble_on_disconnected,
    .on_data = ble_on_data,
};

/* ---------------- 轮询调度 ---------------- */

/** 字段到期: 未被冷却, 且距上次读取已超过分层间隔 */
static bool field_due(nb_field_t f, uint32_t interval_ms, uint32_t now)
{
    if ((int32_t)(now - G.cool_until[f]) < 0) {
        return false;   /* 失败冷却中 */
    }
    return (uint32_t)(now - G.last_read_ms[f]) >= interval_ms;
}

/**
 * 选择下一个要读的字段:
 *   1) 每 3 次高频插 1 次低频（低频到期才插, 不到期继续读高频）;
 *   2) 低频按 10s → 1Hz 顺序找到期字段;
 *   3) 否则车速/功率交替;
 *   4) 高频都在冷却时退而读任意到期低频。
 * 车速/功率只受车机 RTT 限制, 低频字段既不被饿死也不拖慢高频。
 */
static bool pick_poll_field(nb_field_t *out, uint32_t now)
{
    if (G.polls_since_low >= 3) {
        for (size_t i = 0; i < NB_SLOW_COUNT; i++) {
            if (field_due(k_slow_plan[i].f, k_slow_plan[i].interval_ms, now)) {
                G.polls_since_low = 0;
                *out = k_slow_plan[i].f;
                return true;
            }
        }
    }

    for (size_t i = 0; i < NB_HF_COUNT; i++) {
        nb_field_t f = k_hf_plan[G.hf_step];
        G.hf_step = (uint8_t)((G.hf_step + 1) % NB_HF_COUNT);
        if (field_due(f, 0, now)) {
            if (G.polls_since_low < 0xFF) {
                G.polls_since_low++;
            }
            *out = f;
            return true;
        }
    }

    for (size_t i = 0; i < NB_SLOW_COUNT; i++) {
        if (field_due(k_slow_plan[i].f, k_slow_plan[i].interval_ms, now)) {
            *out = k_slow_plan[i].f;
            return true;
        }
    }
    return false;
}

/* ---------------- worker 任务: 会话 tick + 字段轮询 + 自动重连 ---------------- */

/* 实际轮询间隔: 用户设定值; WiFi STA 正在扫描/连接/重连时主动放慢, 给共存让路 */
static uint32_t nbdash_poll_interval(void)
{
    uint32_t ms = G.poll_ms ? G.poll_ms : (uint32_t)CONFIG_NB_POLL_INTERVAL_MS;

#ifdef LUAT_USE_WLAN
    if (luat_wlan_sta_linking() && ms < CONFIG_NB_WIFI_BUSY_POLL_MS) {
        ms = CONFIG_NB_WIFI_BUSY_POLL_MS;
    }
#endif
    return ms;
}

static void nbdash_worker(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20));
        if (!G.ble_inited) {
            continue;
        }
        uint32_t now = nb_now_ms();

        /* 仅扫描延迟启动: 协议栈异步 sync 未完成 / 旧链路未释放时自动补启 */
        if (G.scan_pend && (int32_t)(now - G.scan_at) >= 0) {
            int rc = nb_ble_scan_start(G.scan_timeout);
            if (rc == 1 || rc == 2) {
                G.scan_pend = false;
                G.scanning = true;
                LLOGI("延后的仅扫描已启动");
            } else {
                G.scan_at = now + 500;
            }
        }

        if (!G.started) {
            continue;
        }

        if (!nb_ble_connected()) {
            if (G.pairing) {
                /* 配对期间: 禁用常规自动重连, 只执行受控恢复（定点原车） */
                if (G.pair_reconn && (int32_t)(now - G.pair_reconn_at) >= 0) {
                    /* 链路可能尚未完全释放（terminate 异步）, 失败则稍后再试。
                       配对重连需要持续扫描找到车机, 扫描不限时 */
                    nb_ble_set_scan_timeout(0);
                    if (nb_ble_start() == 1) {
                        G.pair_reconn = false;
                    } else {
                        G.pair_reconn_at = now + 500;
                    }
                }
            } else if (!G.scanning) {
                /* 常规自动重连（带退避避免扫描/连接死循环）;
                   上次是限时扫描时, 退避从扫描结束后起算（避免扫描一超时就无缝续扫） */
                uint32_t wait = G.reconn_ms +
                    (G.last_start_scan ? CONFIG_NB_RECON_SCAN_MS : 0);
                if ((uint32_t)(now - G.last_start_ms) >= wait) {
                    G.last_start_ms = now;
                    /* 单次扫描限时: 超时后停扫, 由下一轮退避重试,
                       避免车机不在范围内时 BLE 持续占空扫描拖垮 WiFi */
                    nb_ble_set_scan_timeout(CONFIG_NB_RECON_SCAN_MS);
                    nb_ble_start();
                    G.last_start_scan = nb_ble_is_scanning();
                    /* 退避: 2s → 3s → … → 12s 封顶; 连接成功后由 on_connected 归零 */
                    G.reconn_ms = (G.reconn_ms < 1000) ? 2000
                                : (G.reconn_ms < 11000) ? (G.reconn_ms + 1000)
                                : 12000;
                }
            }
            continue;
        }

        nb_session_tick(now);

        /* 遥测轮询: 就绪后按间隔读取一个字段（高频优先） */
        if (nb_session_state() == NB_SESS_READY && !nb_session_busy() &&
            (uint32_t)(now - G.last_poll_ms) >= nbdash_poll_interval()) {
            G.last_poll_ms = now;
            nb_field_t f;
            if (pick_poll_field(&f, now)) {
                const nb_reg_t *r = nb_field_reg(f);
                if (r) {
                    uint8_t b = r->board, rg = r->reg, ln = r->len;
                    if (f == NB_F_VOLTAGE && !G.volt_locked) {
                        const nb_reg_t *v = &k_volt_cand[G.volt_cand % NB_VOLT_CAND_COUNT];
                        b = v->board;
                        rg = v->reg;
                        ln = v->len;
                    }
                    if (nb_session_read(b, rg, ln, now) == 0) {
                        G.last_read_ms[f] = now;
                    }
                }
            }
        }
    }
}

/* ---------------- msgbus handler（Lua 任务上下文执行） ---------------- */

static int nbdash_ev_handler(lua_State *L, void *ptr)
{
    (void)ptr;
    rtos_msg_t *msg = (rtos_msg_t *)lua_topointer(L, -1);
    nb_ev_t ev = (nb_ev_t)msg->arg1;
    if (ev < 0 || ev >= EV_COUNT) {
        if (msg->ptr) {
            luat_heap_free(msg->ptr);
        }
        return 0;
    }

    /* 1) 调用 nbdash.on 注册的回调 */
    lua_pushlightuserdata(L, (void *)&reg_key);
    lua_gettable(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1)) {
        lua_pushinteger(L, (int)ev);
        lua_gettable(L, -2);
        if (lua_isfunction(L, -1)) {
            int nargs = 0;
            switch (ev) {
            case EV_FOUND:
                lua_pushstring(L, (const char *)msg->ptr);
                nargs = 1;
                break;
            case EV_CONNECTED:
            case EV_DISCONNECTED:
                lua_pushinteger(L, msg->arg2);
                nargs = 1;
                break;
            case EV_STATE:
                lua_pushinteger(L, msg->arg2);
                lua_pushstring(L, (const char *)msg->ptr);
                nargs = 2;
                break;
            case EV_READY:
            case EV_PAIR_READY:
                nargs = 0;
                break;
            case EV_FAIL:
            case EV_PAIR_FAIL:
                lua_pushstring(L, (const char *)msg->ptr);
                nargs = 1;
                break;
            case EV_PAIR_DONE:
                lua_pushlstring(L, (const char *)msg->ptr, 32);
                nargs = 1;
                break;
            case EV_READ: {
                const uint8_t *p = (const uint8_t *)msg->ptr;
                lua_pushinteger(L, p[0]);           /* board */
                lua_pushinteger(L, p[1]);           /* reg */
                lua_pushlstring(L, (const char *)p + 2, (size_t)msg->arg2);
                nargs = 3;
                break;
            }
            case EV_READ_TIMEOUT:
                lua_pushinteger(L, msg->arg2 >> 8); /* board */
                lua_pushinteger(L, msg->arg2 & 0xFF); /* reg */
                nargs = 2;
                break;
            case EV_SCAN: {
                const scan_result_t *r = (const scan_result_t *)msg->ptr;
                lua_pushstring(L, r->name);
                lua_pushinteger(L, r->rssi);
                lua_pushlstring(L, (const char *)r->mac, 6);
                nargs = 3;
                break;
            }
            case EV_SCAN_DONE:
                nargs = 0;
                break;
            default:
                break;
            }
            lua_call(L, nargs, 0);
        } else {
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1); /* 回调表 */

    /* 2) 若存在 sys_pub, 同步广播事件（兼容 sys 框架） */
    lua_getglobal(L, "sys_pub");
    if (lua_isfunction(L, -1)) {
        int nargs = 1;
        lua_pushstring(L, k_pub_names[ev]);
        switch (ev) {
        case EV_FOUND:
            lua_pushstring(L, (const char *)msg->ptr);
            nargs = 2;
            break;
        case EV_CONNECTED:
        case EV_DISCONNECTED:
            lua_pushinteger(L, msg->arg2);
            nargs = 2;
            break;
        case EV_STATE:
            lua_pushinteger(L, msg->arg2);
            lua_pushstring(L, (const char *)msg->ptr);
            nargs = 3;
            break;
        case EV_FAIL:
        case EV_PAIR_FAIL:
            lua_pushstring(L, (const char *)msg->ptr);
            nargs = 2;
            break;
        case EV_PAIR_DONE:
            lua_pushlstring(L, (const char *)msg->ptr, 32);
            nargs = 2;
            break;
        case EV_READ: {
            const uint8_t *p = (const uint8_t *)msg->ptr;
            lua_pushinteger(L, p[0]);
            lua_pushinteger(L, p[1]);
            lua_pushlstring(L, (const char *)p + 2, (size_t)msg->arg2);
            nargs = 4;
            break;
        }
        case EV_READ_TIMEOUT:
            lua_pushinteger(L, msg->arg2 >> 8);
            lua_pushinteger(L, msg->arg2 & 0xFF);
            nargs = 3;
            break;
        case EV_SCAN: {
            const scan_result_t *r = (const scan_result_t *)msg->ptr;
            lua_pushstring(L, r->name);
            lua_pushinteger(L, r->rssi);
            lua_pushlstring(L, (const char *)r->mac, 6);
            nargs = 4;
            break;
        }
        case EV_SCAN_DONE:
            nargs = 1;
            break;
        default:
            break;
        }
        lua_call(L, nargs, 0);
    } else {
        lua_pop(L, 1);
    }

    if (msg->ptr) {
        luat_heap_free(msg->ptr);
    }
    return 0;
}

/* ---------------- Lua API ---------------- */

/**
 * 定点连接时同步凭证广播名。
 * 广播名是 0x5B 的 KDF 材料: 旧实现只设置 BLE 目标(ble target),
 * 首次配对(本地无凭证)时 cred.ble_name 为空 → 链路建立后立即
 * "缺少广播名，无法派生密钥", pair() 也会直接返回 false。
 */
static void sync_cred_name(const char *name)
{
    nb_credentials_t cred;

    if (!name || name[0] == '\0') {
        return;
    }
    cred = *nb_session_credentials();
    if (strncmp(cred.ble_name, name, sizeof(cred.ble_name)) == 0) {
        return;     /* 名字一致: 保留已有 key/sn */
    }
    memset(cred.ble_name, 0, sizeof(cred.ble_name));
    strncpy(cred.ble_name, name, sizeof(cred.ble_name) - 1);
    nb_session_set_credentials(&cred);
    LLOGI("凭证广播名已同步为 '%s'", cred.ble_name);

    /* 换车: 旧车的遥测快照与电压候选不再有意义 */
    G.volt_cand = 0;
    G.volt_locked = false;
    memset(G.cool_until, 0, sizeof(G.cool_until));
    memset(G.fail_count, 0, sizeof(G.fail_count));
    if (G.lock && xSemaphoreTake(G.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        nb_telemetry_reset(&G.tele);
        xSemaphoreGive(G.lock);
    }
}

static int nbdash_ensure_init(lua_State *L)
{
    (void)L;
    if (G.ble_inited) {
        /* 已初始化过: 确保回调仍归我们所有（可能被 bydble 等库接管过） */
        if (!nb_ble_attach("nbdash", &k_ble_cb)) {
            LLOGW("BLE 传输层被其它协议库占用, 请先调用对方的 stop()");
            return -2;
        }
        return 0;
    }
    /* 先抢所有权再建资源: attach 失败时不泄漏锁/会话状态 */
    if (!nb_ble_attach("nbdash", &k_ble_cb)) {
        LLOGW("BLE 传输层被其它协议库占用, 请先调用对方的 stop()");
        return -2;
    }
    nb_session_init(NULL, &k_sess_io);
    G.lock = xSemaphoreCreateMutex();
    if (xTaskCreate(nbdash_worker, "nbdash", 4096, NULL, 3, NULL) != pdPASS) {
        LLOGE("worker 任务创建失败");
        return -1;
    }
    G.ble_inited = true;
    LLOGI("nbdash 初始化完成");
    return 0;
}

/*
启动扫描/连接（兼容入口, 推荐 scan + connect 组合）
@api nbdash.start(name, mac)
@string 目标广播名, 可选; 传 nil 则自动发现"像 Ninebot"的设备并直接连接
@string 车机 MAC 地址(6字节), 可选; 需与广播名一起提供才支持免扫描直连
@return boolean 是否已受理(true 即由 worker 接管重试)
@return integer 启动码: 1 已启动, 0 已在扫描/连接中, -1 协议栈未就绪(worker 自动重试)
@usage
nbdash.start()                          -- 自动发现并连接(旧流程)
nbdash.start("N2GZ1234ABCD5678", mac)   -- 定点连接
*/
static int l_nbdash_start(lua_State *L)
{
    const char *name = NULL;
    const uint8_t *mac = NULL;
    bool have_mac = false;
    size_t mlen = 0;
    int rc;

    if (nbdash_ensure_init(L) != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }

    if (lua_isstring(L, 1)) {
        name = lua_tostring(L, 1);
    }
    if (lua_isstring(L, 2)) {
        mac = (const uint8_t *)lua_tolstring(L, 2, &mlen);
        have_mac = (mlen == 6 && name != NULL && name[0] != '\0');
        if (mlen != 6) {
            LLOGW("MAC 必须是 6 字节, 忽略");
            have_mac = false;
        }
    }

    G.scanning = false;
    G.scan_pend = false;
    G.user_pend = false;
    sync_cred_name(name);
    nb_ble_set_target(name, mac, have_mac);
    G.started = true;
    G.fail_streak = 0;      /* 重新启动时复位熔断计数 */
    G.reconn_ms = 0;
    G.last_start_ms = nb_now_ms();
    nb_ble_set_scan_timeout(CONFIG_NB_RECON_SCAN_MS);
    rc = nb_ble_start();
    G.last_start_scan = nb_ble_is_scanning();
    /* -1 仅表示协议栈尚未 sync 完成, worker 会自动重试 → 视为已受理 */
    lua_pushboolean(L, 1);
    lua_pushinteger(L, rc);
    return 2;
}

/*
仅扫描: 发现候选车机后经 scan 事件上报(名字/RSSI/MAC), 不自动连接
@api nbdash.scan(timeout)
@int 扫描时长 ms, 默认 10000; 0 表示一直扫描到 nbdash.stop_scan()
@return boolean 是否已受理(协议栈未就绪/链路未释放时由 worker 自动补启)
@return integer 启动码: 1 已启动或已受理, 0 已在扫描中
@usage
nbdash.scan(10000)
nbdash.on("scan", function(name, rssi, mac) ... end)
nbdash.on("scan_done", function() ... end)
*/
static int l_nbdash_scan(lua_State *L)
{
    if (nbdash_ensure_init(L) != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }
    int timeout = luaL_optinteger(L, 1, 10000);
    if (timeout < 0) {
        timeout = 0;
    }
    /* 扫描期间停掉常规连接逻辑 */
    G.started = false;
    G.pairing = false;
    G.pair_reconn = false;
    G.pair_int_disc = false;

    /* 扫描与连接互斥: 停止任何连接/连接流程扫描, 释放控制器
       （terminate 是异步的; 若仍失败, worker 会按 scan_pend 自动重试） */
    if (G.ble_inited) {
        nb_ble_stop();
    }

    G.scan_pend = false;
    int rc = nb_ble_scan_start((uint32_t)timeout);
    if (rc == 1 || rc == 2) {
        G.scanning = true;
        lua_pushboolean(L, 1);
        lua_pushinteger(L, (rc == 1) ? 1 : 0);
        return 2;
    }

    /* 协议栈尚未 sync 完成 / 旧链路尚未释放 → 挂起, 由 worker 自动补启。
       首次开机时 NimBLE sync 是异步的, 直接报错会让用户以为扫描不可用。 */
    G.scanning = true;
    G.scan_pend = true;
    G.scan_at = nb_now_ms() + 300;
    G.scan_timeout = (uint32_t)timeout;
    LLOGI("扫描延后启动(rc=%d), worker 将自动重试", rc);
    lua_pushboolean(L, 1);
    lua_pushinteger(L, 1);
    return 2;
}

/*
停止仅扫描(不触发 scan_done 事件)
@api nbdash.stop_scan()
@return nil 无返回值
*/
static int l_nbdash_stop_scan(lua_State *L)
{
    (void)L;
    G.scanning = false;
    G.scan_pend = false;
    if (G.ble_inited) {
        nb_ble_scan_stop();
    }
    return 0;
}

/*
连接到选定的车机（扫描列表选中后调用）
@api nbdash.connect(name, mac)
@string 车机广播名, 必填（扫描结果中的名字, 同时是配对密钥派生材料）
@string 车机 MAC 地址(6字节), 可选; 提供后优先免扫描直连
@return boolean 是否已受理(true 即由 worker 接管重试)
@return integer 启动码, 同 nbdash.start
@usage
nbdash.connect(name, mac)
*/
static int l_nbdash_connect(lua_State *L)
{
    size_t nlen = 0, mlen = 0;
    int rc;

    if (nbdash_ensure_init(L) != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }
    const char *name = luaL_checklstring(L, 1, &nlen);
    const uint8_t *mac = NULL;
    bool have_mac = false;
    if (lua_isstring(L, 2)) {
        mac = (const uint8_t *)lua_tolstring(L, 2, &mlen);
        have_mac = (mlen == 6);
        if (!have_mac) {
            LLOGW("MAC 必须是 6 字节, 忽略");
        }
    }
    if (nlen == 0 || nlen >= 33) {
        LLOGW("广播名长度非法");
        lua_pushboolean(L, 0);
        return 1;
    }

    /* 停止扫描, 固定目标（只连选中的车, 不再匹配其它设备） */
    G.scanning = false;
    G.scan_pend = false;
    G.user_pend = false;
    if (G.ble_inited) {
        nb_ble_scan_stop();
    }
    sync_cred_name(name);       /* 首次配对的关键: 同步 0x5B 的 KDF 材料 */
    nb_ble_set_target(name, mac, have_mac);
    G.started = true;
    G.fail_streak = 0;
    G.reconn_ms = 0;
    G.last_start_ms = nb_now_ms();
    nb_ble_set_scan_timeout(CONFIG_NB_RECON_SCAN_MS);
    rc = nb_ble_start();
    G.last_start_scan = nb_ble_is_scanning();
    /* -1 仅表示协议栈尚未 sync 完成, worker 会自动重试 → 视为已受理 */
    lua_pushboolean(L, 1);
    lua_pushinteger(L, rc);
    return 2;
}

/*
断开并停止连接
@api nbdash.stop()
@return nil 无返回值
*/
static int l_nbdash_stop(lua_State *L)
{
    (void)L;
    G.started = false;
    G.scanning = false;
    G.scan_pend = false;
    G.pairing = false;
    G.pair_reconn = false;
    G.pair_int_disc = false;
    G.user_pend = false;
    G.fail_streak = 0;
    G.reconn_ms = 0;
    if (G.ble_inited) {
        nb_ble_stop();
        nb_ble_detach("nbdash");   /* 释放 BLE 传输层, 允许 bydble 等库接管 */
    }
    return 0;
}

/*
是否已连接车机(链路就绪)
@api nbdash.connected()
@return boolean 已连接返回 true
*/
static int l_nbdash_connected(lua_State *L)
{
    lua_pushboolean(L, (G.ble_inited && nb_ble_connected()) ? 1 : 0);
    return 1;
}

/*
当前会话状态
@api nbdash.state()
@return integer 状态码, 见 nbdash.STATE_* 常量
*/
static int l_nbdash_state(lua_State *L)
{
    lua_pushinteger(L, (int)nb_session_state());
    return 1;
}

/*
当前协商 MTU
@api nbdash.mtu()
@return integer MTU 值, 未连接时为 23
*/
static int l_nbdash_mtu(lua_State *L)
{
    lua_pushinteger(L, (int)(G.ble_inited ? nb_ble_mtu() : 23));
    return 1;
}

/*
设置/获取轮询间隔
@api nbdash.interval(ms)
@int 轮询间隔 ms, 可选; 下限 20, 上限 60000
     默认 200(5Hz, 车速/功率显示足够); 越小蓝牙越忙, WiFi 共存场景建议 >=200
     当 WiFi 正在扫描/连接/重连时会自动放慢到至少 CONFIG_NB_WIFI_BUSY_POLL_MS(600ms)
@return integer 当前设定的轮询间隔 ms
@usage
nbdash.interval(200)   -- 5Hz
local ms = nbdash.interval()
*/
static int l_nbdash_interval(lua_State *L)
{
    if (lua_isnumber(L, 1)) {
        int ms = luaL_checkinteger(L, 1);
        if (ms < 20) {
            ms = 20;
        }
        if (ms > 60000) {
            ms = 60000;
        }
        G.poll_ms = (uint32_t)ms;
    }
    lua_pushinteger(L, (int)(G.poll_ms ? G.poll_ms : CONFIG_NB_POLL_INTERVAL_MS));
    return 1;
}

/*
对端(车机)BLE MAC 地址
@api nbdash.peer()
@return string 6字节MAC, 未曾连接过返回 nil
*/
static int l_nbdash_peer(lua_State *L)
{
    uint8_t mac[6];
    if (G.ble_inited && nb_ble_peer_addr(mac)) {
        lua_pushlstring(L, (const char *)mac, 6);
        return 1;
    }
    return 0;
}

/*
当前目标广播名
@api nbdash.target()
@return string 广播名, 自动发现模式下为发现到的名字
*/
static int l_nbdash_target(lua_State *L)
{
    if (G.ble_inited) {
        const char *name = nb_ble_target_name();
        if (name && name[0] != '\0') {
            lua_pushstring(L, name);
            return 1;
        }
    }
    return 0;
}

/*
设置/获取车机凭证
@api nbdash.cred(name, key, sn)
@string 配对时的广播名, 密钥派生材料, 不可与配对时不一致
@string 32字节密钥(配对成功时 pair_done 事件返回), 可选
@string 车辆 SN 原始字节, 可选; 认证时若车机未下发会用到
@return table 当前凭证 {name=, key=, sn=}, key/sn 为原始字节串
@usage
nbdash.cred("N2GZ1234ABCD5678", fskv.get("nb_key"))
local c = nbdash.cred()
*/
static int l_nbdash_cred(lua_State *L)
{
    nb_credentials_t cred = *nb_session_credentials();

    if (lua_isstring(L, 1)) {
        size_t len = 0;
        const char *name = lua_tolstring(L, 1, &len);
        memset(cred.ble_name, 0, sizeof(cred.ble_name));
        if (len >= sizeof(cred.ble_name)) {
            len = sizeof(cred.ble_name) - 1;
        }
        memcpy(cred.ble_name, name, len);
    }
    if (lua_isstring(L, 2)) {
        size_t len = 0;
        const char *key = lua_tolstring(L, 2, &len);
        if (len > 32) {
            len = 32;
        }
        memcpy(cred.key, key, len);
        cred.key_len = (uint8_t)len;
    }
    if (lua_isstring(L, 3)) {
        size_t len = 0;
        const char *sn = lua_tolstring(L, 3, &len);
        if (len > sizeof(cred.sn)) {
            len = sizeof(cred.sn);
        }
        memcpy(cred.sn, sn, len);
        cred.sn_len = (uint8_t)len;
    }
    nb_session_set_credentials(&cred);

    /* 返回当前凭证 */
    cred = *nb_session_credentials();
    lua_newtable(L);
    lua_pushstring(L, cred.ble_name);
    lua_setfield(L, -2, "name");
    if (cred.key_len > 0) {
        lua_pushlstring(L, (const char *)cred.key, cred.key_len);
        lua_setfield(L, -2, "key");
    }
    if (cred.sn_len > 0) {
        lua_pushlstring(L, (const char *)cred.sn, cred.sn_len);
        lua_setfield(L, -2, "sn");
    }
    return 1;
}

/*
发起配对（需已连接）
@api nbdash.pair()
@return boolean 是否成功进入配对流程
@usage
-- 配对会断开重连并重发握手; 之后按车上的 P 键
-- 成功后 pair_done 事件返回 32 字节新密钥
-- 注意: 配对进行中重复调用是空操作, 且 connected 事件每次重连都会触发,
--       请勿在 on("connected") 中无条件调用本函数造成断链循环
nbdash.pair()
*/
static int l_nbdash_pair(lua_State *L)
{
    if (!G.ble_inited || !nb_ble_connected()) {
        LLOGW("配对前需先连接车机");
        lua_pushboolean(L, 0);
        return 1;
    }
    if (G.pairing) {
        LLOGW("配对已在进行中, 忽略重复调用");
        lua_pushboolean(L, 0);
        return 1;
    }
    nb_credentials_t cred = *nb_session_credentials();
    if (cred.ble_name[0] == '\0') {
        LLOGW("缺少广播名(KDF材料), 先调用 nbdash.cred() 或使用自动发现");
        lua_pushboolean(L, 0);
        return 1;
    }
    G.pairing = true;
    G.pair_recov = 0;           /* 重置配对恢复计数 */
    G.pair_reconn = false;
    G.pair_int_disc = true;     /* 主动断链不消耗恢复次数 */
    nb_session_begin_pairing(nb_now_ms());
    /* 断链触发重新握手, worker 会在 1.5s 后定点重连（原车目标已固定） */
    nb_ble_stop();
    lua_pushboolean(L, 1);
    return 1;
}

/*
中止配对
@api nbdash.pair_abort()
@return nil 无返回值
*/
static int l_nbdash_pair_abort(lua_State *L)
{
    (void)L;
    bool was_pairing = G.pairing;

    G.pairing = false;
    G.pair_reconn = false;
    G.pair_int_disc = false;
    nb_session_abort_pairing();

    /* 中止后会话已不在 READY（仍连着但空闲）, 断开让 worker 重新握手;
       若本来就已 READY 则保持链路不影响读数 */
    if (was_pairing && G.ble_inited && nb_ble_connected() &&
        nb_session_state() != NB_SESS_READY) {
        nb_ble_stop();
    }
    return 0;
}

/*
发起一次原始寄存器读取（异步, 结果经 read/read_timeout 事件返回）
@api nbdash.raw_read(board, reg, len)
@int 目标板地址, 见 nbdash.BOARD_* 常量
@int 寄存器地址
@int 期望读取的字节数
@return boolean 是否成功发出
@usage
nbdash.raw_read(nbdash.BOARD_DIS, 0x26, 2)  -- 读车速原始寄存器
*/
static int l_nbdash_raw_read(lua_State *L)
{
    int board = luaL_checkinteger(L, 1);
    int reg = luaL_checkinteger(L, 2);
    int len = luaL_optinteger(L, 3, 2);
    if (!G.ble_inited || nb_session_state() != NB_SESS_READY) {
        lua_pushboolean(L, 0);
        return 1;
    }
    if (G.user_pend) {
        lua_pushboolean(L, 0);
        return 1;
    }
    int rc = nb_session_read((uint8_t)board, (uint8_t)reg,
                             (uint8_t)len, nb_now_ms());
    if (rc == 0) {
        G.user_pend = true;
        G.user_board = (uint8_t)board;
        G.user_reg = (uint8_t)reg;
        lua_pushboolean(L, 1);
    } else {
        lua_pushboolean(L, 0);
    }
    return 1;
}

/* 快照读取辅助 */
static int push_field_value(lua_State *L, nb_field_t f)
{
    nb_telemetry_t t;
    if (xSemaphoreTake(G.lock, pdMS_TO_TICKS(20)) != pdTRUE) {
        return 0;
    }
    t = G.tele;
    xSemaphoreGive(G.lock);

    if (!t.valid[f]) {
        return 0;
    }
    switch (f) {
    case NB_F_SPEED:        lua_pushnumber(L, t.speed_kmh); break;
    case NB_F_POWER:        lua_pushnumber(L, t.power_w); break;
    case NB_F_BATTERY:      lua_pushinteger(L, t.battery_pct); break;
    case NB_F_VOLTAGE:      lua_pushnumber(L, t.voltage_v); break;
    case NB_F_DIS_STATUS:   lua_pushboolean(L, t.locked ? 1 : 0); break;
    case NB_F_MAIN_POWER:   lua_pushboolean(L, t.powered_on ? 1 : 0); break;
    case NB_F_RANGE_REMAIN:
    case NB_F_RANGE_EST:    lua_pushnumber(L, t.range_km); break;
    case NB_F_TRIP_DIST:    lua_pushnumber(L, t.trip_km); break;
    case NB_F_TRIP_TIME:    lua_pushinteger(L, t.trip_sec); break;
    case NB_F_GEAR:         lua_pushinteger(L, t.gear); break;
    case NB_F_TIRE: {
        lua_newtable(L);
        lua_pushnumber(L, t.tp_front_bar);  lua_setfield(L, -2, "tp_front");
        lua_pushnumber(L, t.tp_rear_bar);   lua_setfield(L, -2, "tp_rear");
        lua_pushnumber(L, t.tt_front_c);    lua_setfield(L, -2, "tt_front");
        lua_pushnumber(L, t.tt_rear_c);     lua_setfield(L, -2, "tt_rear");
        break;
    }
    default:
        return 0;
    }
    return 1;
}

/*
读取单个遥测字段
@api nbdash.get(field)
@int 字段编号, 见 nbdash.FIELD_* 常量
@return any 该字段的当前值, 无有效数据时返回 nil
@usage
local speed = nbdash.get(nbdash.FIELD_SPEED)
local tire = nbdash.get(nbdash.FIELD_TIRE)  -- {tp_front=, tp_rear=, tt_front=, tt_rear=}
*/
static int l_nbdash_get(lua_State *L)
{
    int f = luaL_checkinteger(L, 1);
    if (!G.ble_inited || f < 0 || f >= NB_F_COUNT) {
        return 0;
    }
    return push_field_value(L, (nb_field_t)f);
}

/*
读取全部遥测数据快照
@api nbdash.info()
@return table 车辆信息, 只包含已收到过的字段; 各键含义见示例
@usage
local info = nbdash.info()
-- info.speed      车速 km/h
-- info.power      功率 W (负数=动能回收)
-- info.battery    电量 %
-- info.voltage    电压 V
-- info.locked     是否锁车
-- info.powered_on 主电源状态
-- info.range      剩余续航 km
-- info.trip       单次里程 km
-- info.trip_time  运行时长 秒
-- info.gear       档位
-- info.tp_front / info.tp_rear   前后胎压 bar
-- info.tt_front / info.tt_rear   前后胎温 ℃
*/
static int l_nbdash_info(lua_State *L)
{
    nb_telemetry_t t;
    if (!G.ble_inited) {
        return 0;
    }
    if (xSemaphoreTake(G.lock, pdMS_TO_TICKS(20)) != pdTRUE) {
        return 0;
    }
    t = G.tele;
    xSemaphoreGive(G.lock);

    lua_newtable(L);
    if (t.valid[NB_F_SPEED]) {
        lua_pushnumber(L, t.speed_kmh);      lua_setfield(L, -2, "speed");
    }
    if (t.valid[NB_F_POWER]) {
        lua_pushnumber(L, t.power_w);        lua_setfield(L, -2, "power");
    }
    if (t.valid[NB_F_BATTERY]) {
        lua_pushinteger(L, t.battery_pct);   lua_setfield(L, -2, "battery");
    }
    if (t.valid[NB_F_VOLTAGE]) {
        lua_pushnumber(L, t.voltage_v);      lua_setfield(L, -2, "voltage");
    }
    if (t.valid[NB_F_DIS_STATUS]) {
        lua_pushboolean(L, t.locked ? 1 : 0); lua_setfield(L, -2, "locked");
    }
    if (t.valid[NB_F_MAIN_POWER]) {
        lua_pushboolean(L, t.powered_on ? 1 : 0); lua_setfield(L, -2, "powered_on");
    }
    if (t.valid[NB_F_RANGE_REMAIN] || t.valid[NB_F_RANGE_EST]) {
        lua_pushnumber(L, t.range_km);       lua_setfield(L, -2, "range");
    }
    if (t.valid[NB_F_TRIP_DIST]) {
        lua_pushnumber(L, t.trip_km);        lua_setfield(L, -2, "trip");
    }
    if (t.valid[NB_F_TRIP_TIME]) {
        lua_pushinteger(L, t.trip_sec);      lua_setfield(L, -2, "trip_time");
    }
    if (t.valid[NB_F_GEAR]) {
        lua_pushinteger(L, t.gear);          lua_setfield(L, -2, "gear");
    }
    if (t.valid[NB_F_TIRE]) {
        lua_pushnumber(L, t.tp_front_bar);   lua_setfield(L, -2, "tp_front");
        lua_pushnumber(L, t.tp_rear_bar);    lua_setfield(L, -2, "tp_rear");
        lua_pushnumber(L, t.tt_front_c);     lua_setfield(L, -2, "tt_front");
        lua_pushnumber(L, t.tt_rear_c);      lua_setfield(L, -2, "tt_rear");
    }
    return 1;
}

/*
注册事件回调
@api nbdash.on(event, func)
@string 事件名: found / connected / disconnected / state / ready / fail /
             pair_ready / pair_done / pair_fail / read / read_timeout
@function 回调函数
@return nil 无返回值
@usage
nbdash.on("ready", function() ... end)
-- 各事件参数:
-- found(name) connected(mtu) disconnected(reason)
-- state(state_int, msg) ready() fail(reason)
-- pair_ready() pair_done(key_32B) pair_fail(reason)
-- read(board, reg, payload) read_timeout(board, reg)
*/
static int l_nbdash_on(lua_State *L)
{
    const char *ev = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);

    int idx = -1;
    for (int i = 0; i < EV_COUNT; i++) {
        if (!strcmp(ev, k_ev_names[i])) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        luaL_error(L, "未知事件: %s", ev);
        return 0;
    }

    lua_pushlightuserdata(L, (void *)&reg_key);
    lua_gettable(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushlightuserdata(L, (void *)&reg_key);
        lua_pushvalue(L, -2);
        lua_settable(L, LUA_REGISTRYINDEX);
    }
    /* 栈顶为回调表 */
    lua_pushinteger(L, idx);
    lua_pushvalue(L, 2);
    lua_settable(L, -3);
    lua_pop(L, 1);
    return 0;
}

/* ---------------- 模块注册 ---------------- */

#include "rotable2.h"

static const rotable_Reg_t reg_nbdash[] =
{
    { "start",       ROREG_FUNC(l_nbdash_start)},
    { "scan",        ROREG_FUNC(l_nbdash_scan)},
    { "stop_scan",   ROREG_FUNC(l_nbdash_stop_scan)},
    { "connect",     ROREG_FUNC(l_nbdash_connect)},
    { "stop",        ROREG_FUNC(l_nbdash_stop)},
    { "connected",   ROREG_FUNC(l_nbdash_connected)},
    { "interval",    ROREG_FUNC(l_nbdash_interval)},
    { "state",       ROREG_FUNC(l_nbdash_state)},
    { "mtu",         ROREG_FUNC(l_nbdash_mtu)},
    { "peer",        ROREG_FUNC(l_nbdash_peer)},
    { "target",      ROREG_FUNC(l_nbdash_target)},
    { "cred",        ROREG_FUNC(l_nbdash_cred)},
    { "pair",        ROREG_FUNC(l_nbdash_pair)},
    { "pair_abort",  ROREG_FUNC(l_nbdash_pair_abort)},
    { "raw_read",    ROREG_FUNC(l_nbdash_raw_read)},
    { "get",         ROREG_FUNC(l_nbdash_get)},
    { "info",        ROREG_FUNC(l_nbdash_info)},
    { "on",          ROREG_FUNC(l_nbdash_on)},

    // 会话状态常量
    //@const STATE_IDLE number 会话空闲
    { "STATE_IDLE",            ROREG_INT(NB_SESS_IDLE)},
    //@const STATE_PRECOMM number 已发送0x5B预通信,等待响应
    { "STATE_PRECOMM",         ROREG_INT(NB_SESS_PRECOMM)},
    //@const STATE_AUTH number 已发送0x5D,等待认证结果
    { "STATE_AUTH",            ROREG_INT(NB_SESS_AUTH)},
    //@const STATE_READY number 认证通过,可以读取寄存器
    { "STATE_READY",           ROREG_INT(NB_SESS_READY)},
    //@const STATE_PAIR_WAIT_READY number 配对中,等待车机就绪
    { "STATE_PAIR_WAIT_READY", ROREG_INT(NB_SESS_PAIR_WAIT_READY)},
    //@const STATE_PAIR_WAIT_KEY number 配对中,等待按下P键
    { "STATE_PAIR_WAIT_KEY",   ROREG_INT(NB_SESS_PAIR_WAIT_KEY)},
    //@const STATE_PAIR_VERIFY number 配对中,验证新密钥
    { "STATE_PAIR_VERIFY",     ROREG_INT(NB_SESS_PAIR_VERIFY)},

    // 遥测字段常量
    //@const FIELD_SPEED number 车速 km/h
    { "FIELD_SPEED",        ROREG_INT(NB_F_SPEED)},
    //@const FIELD_POWER number 功率 W, 负数为动能回收
    { "FIELD_POWER",        ROREG_INT(NB_F_POWER)},
    //@const FIELD_BATTERY number 电量 %
    { "FIELD_BATTERY",      ROREG_INT(NB_F_BATTERY)},
    //@const FIELD_VOLTAGE number 电压 V
    { "FIELD_VOLTAGE",      ROREG_INT(NB_F_VOLTAGE)},
    //@const FIELD_DIS_STATUS number 仪表状态(锁车)
    { "FIELD_DIS_STATUS",   ROREG_INT(NB_F_DIS_STATUS)},
    //@const FIELD_MAIN_POWER number VCU主电源
    { "FIELD_MAIN_POWER",   ROREG_INT(NB_F_MAIN_POWER)},
    //@const FIELD_RANGE_REMAIN number 剩余续航 km
    { "FIELD_RANGE_REMAIN", ROREG_INT(NB_F_RANGE_REMAIN)},
    //@const FIELD_RANGE_EST number 预估续航 km
    { "FIELD_RANGE_EST",    ROREG_INT(NB_F_RANGE_EST)},
    //@const FIELD_TRIP_DIST number 单次里程 km
    { "FIELD_TRIP_DIST",    ROREG_INT(NB_F_TRIP_DIST)},
    //@const FIELD_TRIP_TIME number 运行时长 s
    { "FIELD_TRIP_TIME",    ROREG_INT(NB_F_TRIP_TIME)},
    //@const FIELD_TIRE number 胎压胎温
    { "FIELD_TIRE",         ROREG_INT(NB_F_TIRE)},
    //@const FIELD_TRIP_MAX number 本次极速
    { "FIELD_TRIP_MAX",     ROREG_INT(NB_F_TRIP_MAX)},
    //@const FIELD_TRIP_AVG number 本次均速
    { "FIELD_TRIP_AVG",     ROREG_INT(NB_F_TRIP_AVG)},
    //@const FIELD_GEAR number 档位
    { "FIELD_GEAR",         ROREG_INT(NB_F_GEAR)},
    //@const FIELD_NOS number 氮气
    { "FIELD_NOS",          ROREG_INT(NB_F_NOS)},

    // 车辆板地址
    //@const BOARD_DIS number 仪表板地址 0x01
    { "BOARD_DIS", ROREG_INT(0x01)},
    //@const BOARD_BLE number BLE板地址 0x04
    { "BOARD_BLE", ROREG_INT(0x04)},
    //@const BOARD_VCU number VCU板地址 0x09
    { "BOARD_VCU", ROREG_INT(0x09)},

    { NULL, ROREG_INT(0)}
};

LUAMOD_API int luaopen_nbdash(lua_State *L)
{
    rotable2_newlib(L, reg_nbdash);
    return 1;
}

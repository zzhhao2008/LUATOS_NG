/*
@module  bydble
@summary 比亚迪骑行堡垒电池蓝牙读取(BMS 电量/电压/温度/电芯压差)
@version 1.0
@date    2026.12.13
@tag LUAT_USE_BYDBLE
@usage
-- 本库通过 BLE 连接比亚迪骑行堡垒电池(广播名 "FD" 开头, 如 FDA90705)的
-- NUS 服务, 用 ASCII hex Modbus 帧轮询 124 字节寄存器区, 解析
-- 电压/电量/温度/电芯电压等实时数据。协议逆向自微信小程序"亚迪智电"。
-- 注意: 与 nbdash 库共用同一条 BLE 传输层, 二者互斥, 用前先 stop 对方。

-- 方式一: 自动发现(连接广播名 FD 开头的第一台电池)
bydble.start()
bydble.on("connected", function(mtu)
    log.info("bydble", "已连接 MTU", mtu)
end)
bydble.on("data", function()
    log.info("bydble", json.encode(bydble.info()))
end)

-- 方式二: 先扫描再定点连接
bydble.scan(10000)
bydble.on("scan", function(name, rssi, mac)
    log.info("bydble", name, rssi, (mac:toHex()))
end)
bydble.on("scan_done", function()
    bydble.connect("FDA90705", mac)   -- mac 为 scan 事件返回的 6 字节
end)

sys.taskInit(function()
    while 1 do
        local info = bydble.info()
        if info and info.voltage then
            log.info("bydble", string.format(
                "电压%.2fV 电量%.1f%% 压差%dmV %d串 温度%.1f~%.1f℃",
                info.voltage, info.soc, info.delta, info.cell_count,
                info.temp_min, info.temp_max))
        end
        sys.wait(2000)
    end
end)

-- 免连接兜底: 电池广播包自带电压/电量, 未连接时也能收到 adv 事件
bydble.on("adv", function(v, soc)
    log.info("bydble", "广播快照", v, soc)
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
#include "byd_bms.h"

#define LUAT_LOG_TAG "bydble"
#include "luat_log.h"

/* ---------------- 事件定义 ---------------- */

typedef enum {
    EV_FOUND = 0,       /* 自动发现命中电池(name) */
    EV_SCAN,            /* 仅扫描结果(name, rssi, mac) */
    EV_SCAN_DONE,       /* 仅扫描结束 */
    EV_CONNECTED,       /* 链路就绪(mtu) */
    EV_DISCONNECTED,    /* 断链(reason) */
    EV_ADV,             /* 广播快照(voltage_v, soc_pct) */
    EV_DATA,            /* 一轮轮询完成(无参, 用 info() 取) */
    EV_READY,           /* 首次快照到达 */
    EV_READ,            /* 原始读结果(addr, payload) */
    EV_READ_TIMEOUT,    /* 原始读超时(addr) */
    EV_COUNT,
} byd_ev_t;

static const char *const k_ev_names[EV_COUNT] = {
    "found", "scan", "scan_done", "connected", "disconnected",
    "adv", "data", "ready", "read", "read_timeout",
};

static const char *const k_pub_names[EV_COUNT] = {
    "BYDBLE_FOUND", "BYDBLE_SCAN", "BYDBLE_SCAN_DONE", "BYDBLE_CONNECTED",
    "BYDBLE_DISCONNECTED", "BYDBLE_ADV", "BYDBLE_DATA", "BYDBLE_READY",
    "BYDBLE_READ", "BYDBLE_READ_TIMEOUT",
};

/* 扫描结果事件载荷 */
typedef struct {
    uint8_t mac[6];
    int16_t rssi;
    char    name[33];
} byd_scan_result_t;

static struct {
    bool     ble_inited;
    bool     started;           /* 用户已 start/connect, worker 自动重连 */
    bool     scanning;

    /* 仅扫描延迟启动 */
    bool     scan_pend;
    uint32_t scan_at;
    uint32_t scan_timeout;

    uint32_t reconn_ms;         /* 自动重连退避 2s→12s */
    uint32_t last_start_ms;

    bool     got_data;          /* 已收到过有效快照(EV_READY 只发一次) */

    /* 轮询间隔: 允许在 start/connect 之前就设(0 = 用协议核默认 3000ms),
       首次 ensure_init 时补下发给协议核 */
    uint32_t interval_ms;

    /* 广播快照(免连接降级显示) */
    byd_adv_snap_t adv;

    /* 遥测快照 */
    byd_bms_data_t snap;
    SemaphoreHandle_t lock;
} G;

/* 回调注册表存放在 lua registry 中, 以本地址为 key */
static int reg_key;

static uint32_t byd_now_ms(void)
{
    return (uint32_t)(((uint64_t)xTaskGetTickCount()) * portTICK_PERIOD_MS);
}

/* ---------------- 事件派发 ---------------- */

static int bydble_ev_handler(lua_State *L, void *ptr);

static void push_ev(byd_ev_t ev, int a1, const void *data, size_t len)
{
    rtos_msg_t msg = {0};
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
    msg.handler = bydble_ev_handler;
    luat_msgbus_put(&msg, 0);
}

/* ---------------- BLE 回调（NimBLE host 任务上下文） ---------------- */

static void ble_on_found(const char *name, int rssi, const uint8_t *mac)
{
    (void)rssi;
    (void)mac;
    if (G.scanning) {
        byd_scan_result_t r;
        memset(&r, 0, sizeof(r));
        r.rssi = (int16_t)rssi;
        if (mac) {
            memcpy(r.mac, mac, 6);
        }
        strncpy(r.name, name, sizeof(r.name) - 1);
        push_ev(EV_SCAN, 0, &r, sizeof(r));
        return;
    }
    push_ev(EV_FOUND, 0, name, strlen(name) + 1);
}

static void ble_on_scan_done(void)
{
    G.scanning = false;
    push_ev(EV_SCAN_DONE, 0, NULL, 0);
}

static void ble_on_connected(uint16_t mtu)
{
    G.reconn_ms = 0;
    LLOGI("已连接电池 MTU=%u", (unsigned)mtu);
    push_ev(EV_CONNECTED, (int)mtu, NULL, 0);
}

static void ble_on_disconnected(int reason)
{
    byd_bms_reset();    /* 丢弃半截帧/挂起轮次, 挂起的 raw 读报超时 */

    /* 快照立即失效: 避免 info() 一直返回掉线前的旧值 */
    if (G.lock && xSemaphoreTake(G.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        memset(&G.snap, 0, sizeof(G.snap));
        xSemaphoreGive(G.lock);
    }
    G.got_data = false;

    push_ev(EV_DISCONNECTED, reason, NULL, 0);
}

static void ble_on_data(const uint8_t *data, size_t len)
{
    byd_bms_on_notify(data, len);
}

/** 广播厂商数据: 免连接解析电压/电量（连接失败时的降级显示来源） */
static void ble_on_adv(const char *name, int rssi, const uint8_t *mac,
                       const uint8_t *mfr, size_t mfr_len)
{
    (void)rssi;
    (void)mac;
    byd_adv_snap_t a;

    /* 名字能判断时要求 FD 前缀; 无名广播交给解析结果说话 */
    if (name && name[0] != '\0' && strncmp(name, "FD", 2) != 0) {
        return;
    }
    if (!byd_bms_parse_adv(mfr, mfr_len, &a)) {
        return;
    }
    bool changed = false;
    if (G.lock && xSemaphoreTake(G.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        changed = (!G.adv.valid || G.adv.voltage_mv != a.voltage_mv ||
                   G.adv.soc_x10 != a.soc_x10);
        G.adv = a;
        xSemaphoreGive(G.lock);
    }
    if (changed) {
        /* 以 0.01V / 0.1% 为单位打包, Lua 侧换算成 V / % */
        uint16_t v[2] = { a.voltage_mv, a.soc_x10 };
        push_ev(EV_ADV, 0, v, sizeof(v));
    }
}

/* ---------------- BMS 回调 ---------------- */

static void bms_on_cmd(const char *hex, size_t len)
{
    nb_ble_write((const uint8_t *)hex, len);
}

static void bms_on_snapshot(const byd_bms_data_t *data)
{
    bool first = false;
    if (G.lock && xSemaphoreTake(G.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        G.snap = *data;
        first = !G.got_data;
        G.got_data = true;
        xSemaphoreGive(G.lock);
    }
    if (first) {
        push_ev(EV_READY, 0, NULL, 0);
    }
    push_ev(EV_DATA, 0, NULL, 0);
}

static void bms_on_raw(uint16_t addr, const uint8_t *payload, size_t len)
{
    if (!payload) {
        push_ev(EV_READ_TIMEOUT, (int)addr, NULL, 0);
        return;
    }
    if (len > 60) {
        len = 60;
    }
    uint8_t buf[2 + 60];
    buf[0] = (uint8_t)(addr >> 8);
    buf[1] = (uint8_t)(addr & 0xFF);
    memcpy(buf + 2, payload, len);
    push_ev(EV_READ, len, buf, (size_t)len + 2);
}

static const nb_ble_cb_t k_ble_cb = {
    .on_found = ble_on_found,
    .on_scan_done = ble_on_scan_done,
    .on_connected = ble_on_connected,
    .on_disconnected = ble_on_disconnected,
    .on_data = ble_on_data,
    .on_adv = ble_on_adv,
};

static const byd_bms_cb_t k_bms_cb = {
    .on_cmd = bms_on_cmd,
    .on_snapshot = bms_on_snapshot,
    .on_raw = bms_on_raw,
};

/* ---------------- worker 任务: 轮询 tick + 自动重连 ---------------- */

static void bydble_worker(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10));   /* 10ms 粒度: 2.5Hz~10Hz 轮询的调度抖动可控 */
        if (!G.ble_inited) {
            continue;
        }
        uint32_t now = byd_now_ms();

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
            /* 自动重连（带退避, 与 nbdash worker 同策略） */
            if (!G.scanning && (uint32_t)(now - G.last_start_ms) >= G.reconn_ms) {
                G.last_start_ms = now;
                nb_ble_start();
                G.reconn_ms = (G.reconn_ms < 1000) ? 2000
                            : (G.reconn_ms < 11000) ? (G.reconn_ms + 1000)
                            : 12000;
            }
            continue;
        }

        /* 已连接: 驱动轮询状态机（发帧/超时重试/收齐解析均在内部完成） */
        byd_bms_tick(now);
    }
}

/* ---------------- msgbus handler（Lua 任务上下文执行） ---------------- */

static int bydble_ev_handler(lua_State *L, void *ptr)
{
    (void)ptr;
    rtos_msg_t *msg = (rtos_msg_t *)lua_topointer(L, -1);
    byd_ev_t ev = (byd_ev_t)msg->arg1;
    if (ev < 0 || ev >= EV_COUNT) {
        if (msg->ptr) {
            luat_heap_free(msg->ptr);
        }
        return 0;
    }

    /* 1) 调用 bydble.on 注册的回调 */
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
            case EV_READ_TIMEOUT:
                lua_pushinteger(L, msg->arg2);
                nargs = 1;
                break;
            case EV_SCAN: {
                const byd_scan_result_t *r = (const byd_scan_result_t *)msg->ptr;
                lua_pushstring(L, r->name);
                lua_pushinteger(L, r->rssi);
                lua_pushlstring(L, (const char *)r->mac, 6);
                nargs = 3;
                break;
            }
            case EV_ADV: {
                const uint16_t *v = (const uint16_t *)msg->ptr;
                lua_pushnumber(L, v[0] / 100.0);    /* V */
                lua_pushnumber(L, v[1] / 10.0);     /* % */
                nargs = 2;
                break;
            }
            case EV_READ: {
                const uint8_t *p = (const uint8_t *)msg->ptr;
                lua_pushinteger(L, (p[0] << 8) | p[1]);     /* addr */
                lua_pushlstring(L, (const char *)p + 2, (size_t)msg->arg2);
                nargs = 2;
                break;
            }
            case EV_SCAN_DONE:
            case EV_DATA:
            case EV_READY:
            default:
                nargs = 0;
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
        case EV_READ_TIMEOUT:
            lua_pushinteger(L, msg->arg2);
            nargs = 2;
            break;
        case EV_SCAN: {
            const byd_scan_result_t *r = (const byd_scan_result_t *)msg->ptr;
            lua_pushstring(L, r->name);
            lua_pushinteger(L, r->rssi);
            lua_pushlstring(L, (const char *)r->mac, 6);
            nargs = 4;
            break;
        }
        case EV_ADV: {
            const uint16_t *v = (const uint16_t *)msg->ptr;
            lua_pushnumber(L, v[0] / 100.0);
            lua_pushnumber(L, v[1] / 10.0);
            nargs = 3;
            break;
        }
        case EV_READ: {
            const uint8_t *p = (const uint8_t *)msg->ptr;
            lua_pushinteger(L, (p[0] << 8) | p[1]);
            lua_pushlstring(L, (const char *)p + 2, (size_t)msg->arg2);
            nargs = 3;
            break;
        }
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

static int bydble_ensure_init(void)
{
    if (G.ble_inited) {
        /* 已初始化过: 确保回调仍归我们所有（可能被 nbdash 接管过） */
        if (!nb_ble_attach("bydble", &k_ble_cb)) {
            LLOGW("BLE 传输层被其它协议库占用, 请先调用对方的 stop()");
            return -2;
        }
        return 0;
    }
    /* 先抢所有权再建资源: attach 失败时不泄漏锁/协议核状态 */
    if (!nb_ble_attach("bydble", &k_ble_cb)) {
        LLOGW("BLE 传输层被其它协议库占用, 请先调用 nbdash.stop()");
        return -2;
    }
    byd_bms_init(&k_bms_cb);
    if (G.interval_ms) {
        byd_bms_set_interval(G.interval_ms);    /* 补下发 start 之前设的间隔 */
    }
    G.lock = xSemaphoreCreateMutex();
    if (xTaskCreate(bydble_worker, "bydble", 4096, NULL, 3, NULL) != pdPASS) {
        LLOGE("worker 任务创建失败");
        return -1;
    }
    G.ble_inited = true;
    LLOGI("bydble 初始化完成");
    return 0;
}

/*
启动扫描/连接
@api bydble.start(name)
@string 电池广播名, 可选; 传 nil 则自动连接广播名 "FD" 开头的第一台电池
@return boolean 是否已受理(true 即由 worker 接管重试)
@return integer 启动码: 1 已启动, 0 已在扫描/连接中, -1 协议栈未就绪(worker 自动重试)
@usage
bydble.start()              -- 自动发现 FD 电池
bydble.start("FDA90705")    -- 定点连接
*/
static int l_bydble_start(lua_State *L)
{
    int rc = bydble_ensure_init();
    if (rc != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }

    G.scanning = false;
    G.scan_pend = false;
    if (lua_isstring(L, 1)) {
        const char *name = lua_tostring(L, 1);
        nb_ble_set_target(name, NULL, false);
    } else {
        nb_ble_set_target_prefix("FD");
    }
    G.started = true;
    G.reconn_ms = 0;
    G.last_start_ms = byd_now_ms();
    rc = nb_ble_start();
    /* -1 仅表示协议栈尚未 sync 完成, worker 会自动重试 → 视为已受理 */
    lua_pushboolean(L, 1);
    lua_pushinteger(L, rc);
    return 2;
}

/*
仅扫描: 发现 FD 前缀电池后经 scan 事件上报(name/rssi/mac), 不自动连接
@api bydble.scan(timeout)
@int 扫描时长 ms, 默认 10000; 0 表示一直扫描到 bydble.stop_scan()
@return boolean 是否已受理(协议栈未就绪/链路未释放时由 worker 自动补启)
@usage
bydble.scan(10000)
bydble.on("scan", function(name, rssi, mac) ... end)
bydble.on("scan_done", function() ... end)
*/
static int l_bydble_scan(lua_State *L)
{
    if (bydble_ensure_init() != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }
    int timeout = luaL_optinteger(L, 1, 10000);
    if (timeout < 0) {
        timeout = 0;
    }
    G.started = false;

    /* 扫描与连接互斥: 停止任何连接/连接流程扫描, 释放控制器 */
    nb_ble_stop();
    nb_ble_set_target_prefix("FD");

    G.scan_pend = false;
    int rc = nb_ble_scan_start((uint32_t)timeout);
    if (rc == 1 || rc == 2) {
        G.scanning = true;
        lua_pushboolean(L, 1);
        return 1;
    }

    /* 协议栈尚未 sync 完成 / 旧链路尚未释放 → 挂起, 由 worker 自动补启 */
    G.scanning = true;
    G.scan_pend = true;
    G.scan_at = byd_now_ms() + 300;
    G.scan_timeout = (uint32_t)timeout;
    LLOGI("扫描延后启动(rc=%d), worker 将自动重试", rc);
    lua_pushboolean(L, 1);
    return 1;
}

/*
停止仅扫描(不触发 scan_done 事件)
@api bydble.stop_scan()
@return nil 无返回值
*/
static int l_bydble_stop_scan(lua_State *L)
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
连接到选定的电池（扫描列表选中后调用）
@api bydble.connect(name, mac)
@string 电池广播名, 必填
@string 电池 MAC 地址(6字节), 可选; 提供后优先免扫描直连
@return boolean 是否已受理
@return integer 启动码, 同 bydble.start
@usage
bydble.connect("FDA90705", mac)
*/
static int l_bydble_connect(lua_State *L)
{
    size_t nlen = 0, mlen = 0;

    if (bydble_ensure_init() != 0) {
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

    G.scanning = false;
    G.scan_pend = false;
    nb_ble_scan_stop();
    nb_ble_set_target(name, mac, have_mac);
    G.started = true;
    G.reconn_ms = 0;
    G.last_start_ms = byd_now_ms();
    int rc = nb_ble_start();
    lua_pushboolean(L, 1);
    lua_pushinteger(L, rc);
    return 2;
}

/*
断开并停止连接
@api bydble.stop()
@return nil 无返回值
*/
static int l_bydble_stop(lua_State *L)
{
    (void)L;
    G.started = false;
    G.scanning = false;
    G.scan_pend = false;
    G.reconn_ms = 0;
    if (G.ble_inited) {
        nb_ble_stop();
        nb_ble_detach("bydble");    /* 释放 BLE 传输层, 允许 nbdash 等库接管 */
    }
    return 0;
}

/*
是否已连接电池
@api bydble.connected()
@return boolean 已连接返回 true
*/
static int l_bydble_connected(lua_State *L)
{
    lua_pushboolean(L, (G.ble_inited && nb_ble_connected()) ? 1 : 0);
    return 1;
}

/*
对端(电池)BLE MAC 地址
@api bydble.peer()
@return string 6字节MAC, 未曾连接过返回 nil
*/
static int l_bydble_peer(lua_State *L)
{
    uint8_t mac[6];
    if (G.ble_inited && nb_ble_peer_addr(mac)) {
        lua_pushlstring(L, (const char *)mac, 6);
        return 1;
    }
    return 0;
}

/*
当前目标广播名(自动发现模式下为发现到的名字)
@api bydble.target()
@return string 广播名, 未知返回 nil
*/
static int l_bydble_target(lua_State *L)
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
设置/获取轮询间隔
@api bydble.interval(ms)
@int 轮询间隔 ms, 可选; 下限 100, 上限 60000。
     400 = 2.5Hz 实时刷新(电压/电流/温度/压差/SoC 每轮都读);
     电芯电压/均衡/探针/循环次数走全量轮, 约每 10 轮补齐一次(400ms 时 ≈4s);
     电池响应跟不上的话往 500~1000 调, 越快越容易丢包
@return integer 当前轮询间隔 ms
@usage
bydble.interval(400)    -- 2.5Hz: 电压/电流/SoC 跟手
*/
static int l_bydble_interval(lua_State *L)
{
    if (lua_isnumber(L, 1)) {
        int ms = luaL_checkinteger(L, 1);
        if (ms < 100) {
            ms = 100;
        }
        if (ms > 60000) {
            ms = 60000;
        }
        G.interval_ms = (uint32_t)ms;
        /* 未初始化时协议核没有锁, set 会静默忽略; ensure_init 里按 G 补下发 */
        byd_bms_set_interval(G.interval_ms);
    }
    lua_pushinteger(L, (int)(G.interval_ms ? G.interval_ms : byd_bms_interval()));
    return 1;
}

/*
读取全部电池数据快照
@api bydble.info()
@return table 电池信息, 只包含已收到过的数据; 各键含义见示例
@usage
local info = bydble.info()
-- info.voltage       总电压 V
-- info.current       电流 A(带符号, 充电为正)
-- info.power         功率 W(带符号)
-- info.charge_state  0 静置 / 1 充电 / 2 放电
-- info.soc           电量 %
-- info.soh          健康度 %
-- info.delta         电芯压差 mV
-- info.cell_count    电芯串数
-- info.cells         电芯电压表 { [1]=3300, [2]=3301, ... } 单位 mV
-- info.temp_min      最低温度 ℃
-- info.temp_max      最高温度 ℃
-- info.cell_temp     电芯温度 ℃
-- info.env_temp      环境温度 ℃
-- info.mos_temp      MOS 温度 ℃
-- info.cycles        循环次数
-- info.cap_remain    剩余容量 Ah
-- info.cap_full      满充容量 Ah
-- info.mos_on        MOS 状态位图(bit0 放电 / bit1 充电)
-- info.balance       均衡位图(bit n = 第 n 串均衡中)
-- info.timestamp     BMS 时间戳(unix 秒)
-- info.time          采样时刻(开机毫秒)
-- info.flags         原始状态字节 0..15 的 hex 串(32 字符, 逆向调试用)
-- info.adv_voltage   广播快照电压 V(未连接时的降级显示)
-- info.adv_soc       广播快照电量 %
*/
static int l_bydble_info(lua_State *L)
{
    byd_bms_data_t d = {0};
    byd_adv_snap_t a = {0};
    bool have = false;
    bool have_adv = false;

    if (G.lock) {
        if (xSemaphoreTake(G.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
            d = G.snap;
            have = G.got_data;
            a = G.adv;
            have_adv = G.adv.valid;
            xSemaphoreGive(G.lock);
        }
    }
    if (!have && !have_adv) {
        return 0;
    }

    lua_newtable(L);
    if (have) {
        lua_pushnumber(L, d.voltage_mv / 100.0);
        lua_setfield(L, -2, "voltage");
        lua_pushnumber(L, d.current_ca / 100.0);
        lua_setfield(L, -2, "current");
        lua_pushinteger(L, d.power_w);
        lua_setfield(L, -2, "power");
        lua_pushinteger(L, d.charge_state);
        lua_setfield(L, -2, "charge_state");
        lua_pushnumber(L, d.soc_x10 / 10.0);
        lua_setfield(L, -2, "soc");
        lua_pushnumber(L, d.soh_x10 / 10.0);
        lua_setfield(L, -2, "soh");
        lua_pushnumber(L, d.delta_mv);
        lua_setfield(L, -2, "delta");
        lua_pushinteger(L, d.cell_count);
        lua_setfield(L, -2, "cell_count");
        if (d.cell_count > 0) {
            lua_newtable(L);
            for (int i = 0; i < d.cell_count && i < BYD_CELL_MAX; i++) {
                lua_pushinteger(L, d.cell_mv[i]);
                lua_rawseti(L, -2, i + 1);
            }
            lua_setfield(L, -2, "cells");
        }
        lua_pushnumber(L, d.temp_min_x10 / 10.0);
        lua_setfield(L, -2, "temp_min");
        lua_pushnumber(L, d.temp_max_x10 / 10.0);
        lua_setfield(L, -2, "temp_max");
        lua_pushnumber(L, d.temp_cell_x10 / 10.0);
        lua_setfield(L, -2, "cell_temp");
        lua_pushnumber(L, d.temp_env_x10 / 10.0);
        lua_setfield(L, -2, "env_temp");
        lua_pushnumber(L, d.temp_mos_x10 / 10.0);
        lua_setfield(L, -2, "mos_temp");
        lua_pushinteger(L, d.cycles);
        lua_setfield(L, -2, "cycles");
        lua_pushnumber(L, d.cap_remain_e3 / 1000.0);
        lua_setfield(L, -2, "cap_remain");
        lua_pushnumber(L, d.cap_full_e3 / 1000.0);
        lua_setfield(L, -2, "cap_full");
        lua_pushinteger(L, d.mos_on);
        lua_setfield(L, -2, "mos_on");
        lua_pushinteger(L, (int)d.balance_mask);
        lua_setfield(L, -2, "balance");
        lua_pushinteger(L, (int)d.timestamp);
        lua_setfield(L, -2, "timestamp");
        lua_pushinteger(L, (int)d.tick_ms);
        lua_setfield(L, -2, "time");
        /* 原始状态字节 0..15 → 32 字符 hex */
        {
            char hex[33];
            static const char kd[] = "0123456789ABCDEF";
            for (int i = 0; i < 16; i++) {
                hex[2 * i] = kd[d.flags[i] >> 4];
                hex[2 * i + 1] = kd[d.flags[i] & 0x0F];
            }
            hex[32] = '\0';
            lua_pushstring(L, hex);
            lua_setfield(L, -2, "flags");
        }
    }
    if (have_adv) {
        lua_pushnumber(L, a.voltage_mv / 100.0);
        lua_setfield(L, -2, "adv_voltage");
        lua_pushnumber(L, a.soc_x10 / 10.0);
        lua_setfield(L, -2, "adv_soc");
        lua_pushstring(L, (const char *)a.sn);
        lua_setfield(L, -2, "sn");
    }
    return 1;
}

/*
发起一次自定义寄存器读（异步, 结果经 read/read_timeout 事件返回）
@api bydble.raw(addr, len)
@int 寄存器地址（如 0x1000）
@int 读取字节数, 1~60, 默认 4
@return boolean 是否受理（已有挂起请求/未初始化返回 false）
@usage
-- 逆向定位电流字段时可用本接口抓寄存器原始数据
bydble.raw(0x1000, 60)
bydble.on("read", function(addr, payload)
    log.info("bydble", string.format("0x%04X", addr), (payload:toHex()))
end)
*/
static int l_bydble_raw(lua_State *L)
{
    int addr = luaL_checkinteger(L, 1);
    int len = luaL_optinteger(L, 2, 4);
    if (addr < 0 || addr > 0xFFFF || len < 1 || len > 60) {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pushboolean(L, byd_bms_request((uint16_t)addr, (uint8_t)len) ? 1 : 0);
    return 1;
}

/*
注册事件回调
@api bydble.on(event, func)
@string 事件名: found / scan / scan_done / connected / disconnected /
             adv / data / ready / read / read_timeout
@function 回调函数
@return nil 无返回值
@usage
-- 各事件参数:
-- found(name) scan(name, rssi, mac) scan_done()
-- connected(mtu) disconnected(reason)
-- adv(voltage_v, soc_pct)   广播快照(免连接)
-- data() ready()            轮询快照(用 bydble.info() 取)
-- read(addr, payload) read_timeout(addr)
bydble.on("data", function() ... end)
*/
static int l_bydble_on(lua_State *L)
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

static const rotable_Reg_t reg_bydble[] =
{
    { "start",     ROREG_FUNC(l_bydble_start)},
    { "scan",      ROREG_FUNC(l_bydble_scan)},
    { "stop_scan", ROREG_FUNC(l_bydble_stop_scan)},
    { "connect",   ROREG_FUNC(l_bydble_connect)},
    { "stop",      ROREG_FUNC(l_bydble_stop)},
    { "connected", ROREG_FUNC(l_bydble_connected)},
    { "peer",      ROREG_FUNC(l_bydble_peer)},
    { "target",    ROREG_FUNC(l_bydble_target)},
    { "interval",  ROREG_FUNC(l_bydble_interval)},
    { "info",      ROREG_FUNC(l_bydble_info)},
    { "raw",       ROREG_FUNC(l_bydble_raw)},
    { "on",        ROREG_FUNC(l_bydble_on)},

    { NULL, ROREG_INT(0)}
};

LUAMOD_API int luaopen_bydble(lua_State *L)
{
    rotable2_newlib(L, reg_bydble);
    return 1;
}

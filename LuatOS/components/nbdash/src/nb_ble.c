// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// BLE 传输层：NimBLE Central / GATT Client，连接 Ninebot 车机的 NUS 服务。
//
// 设计要点
//   · 只做"搬运"，不解析任何协议内容；数据原样回调给 nb_session。
//   · 两种连接方式：
//       - 定点：已知广播名 → 扫描时精确匹配；若连地址也存了，直接连不再扫描。
//       - 自动：广播名为空（首次配对）→ 匹配"像 Ninebot 广播名"的设备。
//   · 只有在 CCCD 写入成功后才置 READY，避免上层过早发帧。

#include "nb_ble.h"

#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"

#include "nb_config.h"

#define TAG "NB_BLE"

/* Nordic UART Service（128 位 UUID，按小端字节序书写） */
static const ble_uuid128_t NUS_SVC = BLE_UUID128_INIT(
    0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0,
    0x93, 0xF3, 0xA3, 0xB5, 0x01, 0x00, 0x40, 0x6E);

static const ble_uuid128_t NUS_WRITE_CHR = BLE_UUID128_INIT(
    0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0,
    0x93, 0xF3, 0xA3, 0xB5, 0x02, 0x00, 0x40, 0x6E);

static const ble_uuid128_t NUS_NOTIFY_CHR = BLE_UUID128_INIT(
    0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0,
    0x93, 0xF3, 0xA3, 0xB5, 0x03, 0x00, 0x40, 0x6E);

/* CCCD 的 16 位 UUID */
#define BLE_UUID_CCCD 0x2902

/* 单次通知最大字节数：胎压帧 23B，留足余量 */
#define NB_NOTIFY_MAX 512

typedef enum {
    ST_IDLE = 0,
    ST_SCANNING,
    ST_CONNECTING,
    ST_DISCOVERING,
    ST_READY,
} ble_state_t;

static struct {
    nb_ble_cb_t cb;
    volatile ble_state_t state;

    char     target_name[33];
    uint8_t  target_mac[6];
    bool     have_mac;
    bool     auto_discover;   /* target_name 为空 → 按广播名特征自动挑选 */
    bool     scan_only;       /* 仅扫描模式: 发现即回调, 不连接 */
    uint32_t scan_timeout_ms; /* 普通扫描单次时长: 0 = 一直扫(默认); >0 = 超时停扫等上层重试 */
    char     match_prefix[12]; /* 广播名前缀匹配（非空时优先于其它启发式） */

    /* 扫描时记住的地址（含类型, 供去重与直连时使用正确的地址类型） */
    struct {
        uint8_t type;
        uint8_t val[6];
    } seen[20];
    int      seen_n;

    /* 扫描/连接过程取消后, 迟到的 DISC_COMPLETE 需要忽略一次 */
    bool     cancel_pend;

    uint8_t  own_addr_type;
    volatile uint16_t conn_handle;

    uint16_t svc_start;
    uint16_t svc_end;
    uint16_t chr_write;
    uint16_t chr_notify;

    uint16_t mtu;
    volatile bool synced;
    volatile bool connected;

    uint8_t  peer_mac[6];
    volatile bool peer_valid;

    bool     cccd_ok;
} B;

/* ------------------------------------------------------------------ */

static void start_scan(void);
static int  addr_type_of(const uint8_t mac[6]);
static void try_connect(const ble_addr_t *addr);
static int  gap_event_cb(struct ble_gap_event *event, void *arg);
static int  chr_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                        const struct ble_gatt_chr *chr, void *arg);
static int  dsc_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                        uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc,
                        void *arg);

static void ble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ------------------------------------------------------------------ */
/* 广播名启发式                                                        */
/* ------------------------------------------------------------------ */

/**
 * Ninebot 车机广播名形如 "N2GZ1234ABCD5678"：14 位大写字母 + 数字，无分隔符。
 * 这里放宽一点：长度 8~32、只含 A-Z/0-9、至少含一位数字、至多 2 位非字母数字。
 */
static bool looks_like_ninebot_name(const char *s, size_t len)
{
    size_t i, digits = 0;

    if (len < 8 || len > 32) {
        return false;
    }
    for (i = 0; i < len; i++) {
        char c = s[i];
        if (c >= '0' && c <= '9') {
            digits++;
        } else if (c >= 'A' && c <= 'Z') {
            /* ok */
        } else if (c >= 'a' && c <= 'z') {
            /* 少数固件用大写，容忍小写 */
        } else {
            return false;
        }
    }
    return digits >= 1;
}

/** 广播里是否带了 NUS 服务 UUID（部分固件会在广播/扫描响应中带上） */
static bool adv_advertises_nus(const struct ble_hs_adv_fields *f)
{
    int i;

    if (!f->uuids128 || f->num_uuids128 == 0) {
        return false;
    }
    for (i = 0; i < f->num_uuids128; i++) {
        if (ble_uuid_cmp(&f->uuids128[i].u, &NUS_SVC.u) == 0) {
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* 扫描 / 连接                                                         */
/* ------------------------------------------------------------------ */

static void start_scan(void)
{
    struct ble_gap_disc_params params;
    int rc;

    if (!B.synced) {
        return;
    }
    if (B.state == ST_SCANNING || B.state == ST_CONNECTING) {
        return;
    }
    ble_gap_disc_cancel();
    memset(&params, 0, sizeof(params));
    params.itvl = NB_SCAN_ITVL;
    params.window = NB_SCAN_WINDOW;
    params.passive = 0;            /* 主动扫描：广播名常在 Scan Response 中 */
    params.filter_duplicates = 0;
    params.limited = 0;

    B.state = ST_SCANNING;
    rc = ble_gap_disc(B.own_addr_type,
                      B.scan_timeout_ms ? B.scan_timeout_ms : BLE_HS_FOREVER,
                      &params, gap_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "启动扫描失败 rc=%d", rc);
        B.state = ST_IDLE;
        return;
    }
    if (B.auto_discover) {
        ESP_LOGI(TAG, "开始扫描：自动发现模式");
    } else {
        ESP_LOGI(TAG, "开始扫描：目标 '%s'", B.target_name);
    }
}

/** 查询扫描时记住的地址类型；未扫到过返回 -1 */
static int addr_type_of(const uint8_t mac[6])
{
    for (int i = 0; i < B.seen_n; i++) {
        if (memcmp(B.seen[i].val, mac, 6) == 0) {
            return B.seen[i].type;
        }
    }
    return -1;
}

static void try_connect(const ble_addr_t *addr)
{
    int rc;
    bool was_scanning = (B.state == ST_SCANNING);

    B.state = ST_CONNECTING;
    memcpy(B.peer_mac, addr->val, 6);
    B.peer_valid = true;
    /* 取消扫描是异步的, 迟到的 DISC_COMPLETE 需要忽略一次 */
    B.cancel_pend = was_scanning;
    ble_gap_disc_cancel();
    rc = ble_gap_connect(B.own_addr_type, addr, NB_CONNECT_TIMEOUT_MS, NULL,
                         gap_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "发起连接失败 rc=%d", rc);
        B.cancel_pend = false;
        B.state = ST_IDLE;
    }
}

/* ------------------------------------------------------------------ */
/* GATT 发现链：服务 → 特征 → 描述符 → 写 CCCD → READY                  */
/* ------------------------------------------------------------------ */

static int svc_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *svc, void *arg)
{
    (void)conn_handle;
    (void)arg;

    if (error->status == BLE_HS_EDONE) {
        if (B.svc_start == 0) {
            ESP_LOGE(TAG, "未发现 NUS 服务（0x6E400001），对方可能不是车机");
            ble_gap_terminate(B.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        if (ble_gattc_disc_all_chrs(B.conn_handle, B.svc_start, B.svc_end,
                                    chr_disc_cb, NULL) != 0) {
            ESP_LOGE(TAG, "特征发现启动失败");
            ble_gap_terminate(B.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }
    if (error->status != 0 || !svc) {
        return 0;
    }
    if (ble_uuid_cmp(&svc->uuid.u, &NUS_SVC.u) == 0) {
        B.svc_start = svc->start_handle;
        B.svc_end = svc->end_handle;
        ESP_LOGI(TAG, "发现 NUS 服务 0x%04X-0x%04X", B.svc_start, B.svc_end);
    }
    return 0;
}

static int chr_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg)
{
    (void)conn_handle;
    (void)arg;

    if (error->status == BLE_HS_EDONE) {
        if (B.chr_write == 0 || B.chr_notify == 0) {
            ESP_LOGE(TAG, "NUS 特征不完整（write=%u notify=%u）",
                     B.chr_write, B.chr_notify);
            ble_gap_terminate(B.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        if (ble_gattc_disc_all_dscs(B.conn_handle, B.chr_notify, B.svc_end,
                                    dsc_disc_cb, NULL) != 0) {
            ESP_LOGE(TAG, "描述符发现启动失败");
            ble_gap_terminate(B.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }
    if (error->status != 0 || !chr) {
        return 0;
    }
    if (ble_uuid_cmp(&chr->uuid.u, &NUS_WRITE_CHR.u) == 0) {
        B.chr_write = chr->val_handle;
    } else if (ble_uuid_cmp(&chr->uuid.u, &NUS_NOTIFY_CHR.u) == 0) {
        B.chr_notify = chr->val_handle;
    }
    return 0;
}

/**
 * 钳制连接参数: 间隔不低于 NB_CONN_ITVL_MIN (60ms), 避免外设请求过短间隔
 * 让 BLE 连接事件变密, 与同射频的 WiFi 争抢时隙。
 */
static void clamp_conn_params(struct ble_gap_upd_params *p)
{
    if (!p) {
        return;
    }
    if (p->itvl_min < NB_CONN_ITVL_MIN) {
        p->itvl_min = NB_CONN_ITVL_MIN;
    }
    if (p->itvl_max < p->itvl_min) {
        p->itvl_max = p->itvl_min;
    }
    /* 约束(10ms 单位): supervision_timeout > (1+latency)*itvl_max/4 */
    uint32_t max_lat = (p->itvl_max > 0 && p->itvl_max <= 12800u)
                           ? (12800u / p->itvl_max - 1) : 0;
    if (p->latency > max_lat) {
        p->latency = (uint16_t)max_lat;
    }
    uint32_t min_to = ((uint32_t)(p->latency + 1) * p->itvl_max) / 4 + 1;
    if (p->supervision_timeout < min_to) {
        uint32_t to = (min_to < NB_CONN_SUPERVISION) ? NB_CONN_SUPERVISION : min_to;
        p->supervision_timeout = (uint16_t)((to > 3200u) ? 3200u : to);
    }
}

/** 建链后主动请求较长的连接间隔(60~100ms), 降低空口占空、给 WiFi 共存让路 */
static void request_conn_params(void)
{
    struct ble_gap_upd_params p;

    memset(&p, 0, sizeof(p));
    p.itvl_min = NB_CONN_ITVL_MIN;
    p.itvl_max = NB_CONN_ITVL_MAX;
    p.latency = 0;
    p.supervision_timeout = NB_CONN_SUPERVISION;
    p.min_ce_len = 0;
    p.max_ce_len = 0;
    int rc = ble_gap_update_params(B.conn_handle, &p);
    if (rc != 0) {
        ESP_LOGW(TAG, "请求连接参数失败 rc=%d", rc);
    } else {
        ESP_LOGI(TAG, "请求连接参数 %u~%u ms（1.25ms 单位 %u~%u）",
                 (unsigned)(NB_CONN_ITVL_MIN * 5 / 4),
                 (unsigned)(NB_CONN_ITVL_MAX * 5 / 4),
                 (unsigned)NB_CONN_ITVL_MIN, (unsigned)NB_CONN_ITVL_MAX);
    }
}

static void link_ready(void)
{
    B.state = ST_READY;
    B.connected = true;
    ESP_LOGI(TAG, "链路就绪 MTU=%u 有效载荷=%u", (unsigned)B.mtu,
             (unsigned)((B.mtu > 23) ? (B.mtu - 3) : 20));
    request_conn_params();
    if (B.cb.on_connected) {
        B.cb.on_connected(B.mtu);
    }
}

static int dsc_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc,
                       void *arg)
{
    (void)conn_handle;
    (void)chr_val_handle;
    (void)arg;

    if (error->status == BLE_HS_EDONE) {
        if (!B.cccd_ok) {
            ESP_LOGE(TAG, "未找到 CCCD，无法开启通知");
            ble_gap_terminate(B.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        link_ready();
        return 0;
    }
    if (error->status != 0 || !dsc) {
        return 0;
    }
    if (dsc->uuid.u.type == BLE_UUID_TYPE_16 &&
        BLE_UUID16(&dsc->uuid.u)->value == BLE_UUID_CCCD) {
        uint8_t val[2] = { 0x01, 0x00 };   /* notify 使能 */
        int rc = ble_gattc_write_flat(B.conn_handle, dsc->handle, val, sizeof(val),
                                      NULL, NULL);
        if (rc == 0) {
            B.cccd_ok = true;
            ESP_LOGI(TAG, "已开启通知（CCCD handle=%u）", dsc->handle);
        } else {
            ESP_LOGE(TAG, "写 CCCD 失败 rc=%d", rc);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 广播处理                                                            */
/* ------------------------------------------------------------------ */

static void handle_disc(const struct ble_gap_event *event)
{
    struct ble_hs_adv_fields fields;
    char name[33];
    size_t nlen;

    if (B.state != ST_SCANNING) {
        return;
    }
    if (ble_hs_adv_parse_fields(&fields, event->disc.data,
                                event->disc.length_data) != 0) {
        return;
    }
    const char *nm = (fields.name && fields.name_len > 0 &&
                      fields.name_len <= 32) ? (const char *)fields.name : NULL;
    nlen = nm ? fields.name_len : 0;
    if (nm) {
        memcpy(name, fields.name, nlen);
        name[nlen] = '\0';
    } else {
        name[0] = '\0';
    }

    /* 原始厂商数据回调: 免连接解析用（如比亚迪广播里的电压/电量）, 上层自行按名过滤 */
    if (B.cb.on_adv) {
        B.cb.on_adv(nlen > 0 ? name : "", event->disc.rssi,
                    event->disc.addr.val, fields.mfg_data, fields.mfg_data_len);
    }

    if (B.scan_only) {
        /* 仅扫描模式: 判定候选 → 去重 → 回调, 不连接 */
        bool match = false;
        if (nlen > 0) {
            if (B.target_name[0] != '\0' && strcmp(name, B.target_name) == 0) {
                match = true;   /* 已选定目标: 精确匹配也上报 */
            } else if (B.match_prefix[0] &&
                       strncmp(name, B.match_prefix, strlen(B.match_prefix)) == 0) {
                match = true;   /* 前缀命中 */
            } else if (looks_like_ninebot_name(name, nlen)) {
                match = true;
            } else if (adv_advertises_nus(&fields)) {
                match = true;
            }
        } else if (adv_advertises_nus(&fields)) {
            match = true;
        }
        if (!match) {
            return;
        }
        /* 地址去重（一次扫描会话内同一设备只上报一次） */
        for (int i = 0; i < B.seen_n; i++) {
            if (memcmp(B.seen[i].val, event->disc.addr.val, 6) == 0) {
                return;
            }
        }
        if (B.seen_n < (int)(sizeof(B.seen) / sizeof(B.seen[0]))) {
            B.seen[B.seen_n].type = (uint8_t)event->disc.addr.type;
            memcpy(B.seen[B.seen_n].val, event->disc.addr.val, 6);
            B.seen_n++;
        }
        if (B.cb.on_found) {
            B.cb.on_found(nlen > 0 ? name : "", event->disc.rssi,
                          event->disc.addr.val);
        }
        return;
    }

    if (B.match_prefix[0]) {
        /* 前缀模式: 广播名以指定前缀开头的第一个设备直接连接 */
        size_t plen = strlen(B.match_prefix);
        if (nlen == 0 || strncmp(name, B.match_prefix, plen) != 0) {
            return;
        }
        ESP_LOGI(TAG, "发现目标 '%s' rssi=%d (前缀 '%s' 命中)", name,
                 event->disc.rssi, B.match_prefix);
        memcpy(B.target_name, name, nlen + 1);
        if (B.cb.on_found) {
            B.cb.on_found(B.target_name, event->disc.rssi,
                          event->disc.addr.val);
        }
        try_connect(&event->disc.addr);
        return;
    }

    if (!B.auto_discover) {
        /* 定点模式：广播名或 MAC 匹配即可（部分车机广播包不总带名字）。
           MAC 匹配独立于 have_mac（直连失败会清 have_mac 走扫描自愈, 但 MAC 仍参与匹配） */
        static const uint8_t zero[6] = {0};
        bool name_ok = (nlen > 0 && strcmp(name, B.target_name) == 0);
        bool mac_ok  = memcmp(B.target_mac, zero, 6) != 0 &&
                       memcmp(event->disc.addr.val, B.target_mac, 6) == 0;
        if (!name_ok && !mac_ok) {
            return;
        }
        ESP_LOGI(TAG, "发现目标 '%s' rssi=%d (%s)", name,
                 event->disc.rssi, mac_ok ? "MAC匹配" : "名字匹配");
    } else {
        /* 自动模式：优先看广播里是否带 NUS，其次看名字特征 */
        bool by_nus  = adv_advertises_nus(&fields);
        bool by_name = looks_like_ninebot_name(name, nlen);

        if (!by_nus && !by_name) {
            return;
        }
        ESP_LOGI(TAG, "发现候选 '%s' rssi=%d (%s)", name, event->disc.rssi,
                 by_nus ? "广播含 NUS" : "名字匹配");
        memcpy(B.target_name, name, nlen + 1);
        if (B.cb.on_found) {
            B.cb.on_found(B.target_name, event->disc.rssi,
                          event->disc.addr.val);
        }
    }

    try_connect(&event->disc.addr);
}

/* ------------------------------------------------------------------ */
/* GAP 事件                                                            */
/* ------------------------------------------------------------------ */

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        handle_disc(event);
        return 0;

    case BLE_GAP_EVENT_DISC_COMPLETE:
        if (B.cancel_pend) {
            /* 这是此前主动取消扫描产生的迟到事件, 忽略 */
            B.cancel_pend = false;
            return 0;
        }
        if (B.scan_only && B.state == ST_SCANNING) {
            /* 仅扫描会话自然结束 */
            B.scan_only = false;
            B.state = ST_IDLE;
            ESP_LOGI(TAG, "仅扫描结束");
            if (B.cb.on_scan_done) {
                B.cb.on_scan_done();
            }
            return 0;
        }
        if (B.state == ST_SCANNING) {
            /* 先退回 IDLE，否则 start_scan 会因状态仍是 SCANNING 而直接返回 */
            B.state = ST_IDLE;
            if (B.scan_timeout_ms > 0) {
                /* 有限时长扫描结束（正常超时或控制器中断）→ 不再立即续扫,
                   让上层按重连退避重试, 避免连不上时持续占空扫描饿死 WiFi */
                ESP_LOGW(TAG, "扫描结束 reason=%d（限时 %ums），等待重试",
                         event->disc_complete.reason, (unsigned)B.scan_timeout_ms);
            } else {
                /* 扫描被意外终止（控制器复位等）→ 续扫 */
                ESP_LOGW(TAG, "扫描中断 reason=%d，重新开始", event->disc_complete.reason);
                start_scan();
            }
        }
        return 0;

    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status != 0) {
            ESP_LOGW(TAG, "连接失败 status=%d", event->connect.status);
            /* 直连失败（地址类型不对/车机暂不可连）→ 之后改走扫描匹配自愈 */
            B.have_mac = false;
            B.state = ST_IDLE;
            return 0;
        }
        B.conn_handle = event->connect.conn_handle;
        B.state = ST_DISCOVERING;
        B.svc_start = 0;
        B.svc_end = 0;
        B.chr_write = 0;
        B.chr_notify = 0;
        B.cccd_ok = false;
        B.mtu = 23;
        ESP_LOGI(TAG, "已连接，协商 MTU 并发现 NUS…");
        ble_att_set_preferred_mtu(247);
        ble_gattc_exchange_mtu(B.conn_handle, NULL, NULL);
        if (ble_gattc_disc_all_svcs(B.conn_handle, svc_disc_cb, NULL) != 0) {
            ESP_LOGE(TAG, "服务发现启动失败");
            ble_gap_terminate(B.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGW(TAG, "断开 reason=0x%x", event->disconnect.reason);
        B.connected = false;
        B.conn_handle = BLE_HS_CONN_HANDLE_NONE;
        B.cccd_ok = false;
        B.chr_write = 0;
        B.chr_notify = 0;
        /* terminate 是异步的: 若此时已因 stop()+scan() 转入仅扫描,
           不要把扫描状态覆盖成 IDLE（否则 scan_done 会丢失） */
        if (!(B.scan_only && B.state == ST_SCANNING)) {
            B.state = ST_IDLE;
        }
        if (B.cb.on_disconnected) {
            B.cb.on_disconnected(event->disconnect.reason);
        }
        return 0;

    case BLE_GAP_EVENT_MTU:
        B.mtu = event->mtu.value;
        ESP_LOGI(TAG, "MTU = %u（有效载荷 %u）", (unsigned)B.mtu,
                 (unsigned)((B.mtu > 23) ? (B.mtu - 3) : 20));
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX: {
        uint8_t buf[NB_NOTIFY_MAX];
        uint16_t len = 0;

        /* 只认通知特征上的数据，其余（如服务变更）忽略 */
        if (event->notify_rx.attr_handle != B.chr_notify) {
            return 0;
        }
        if (ble_hs_mbuf_to_flat(event->notify_rx.om, buf, sizeof(buf), &len) == 0 &&
            len > 0 && B.cb.on_data) {
            B.cb.on_data(buf, len);
        }
        return 0;
    }

    case BLE_GAP_EVENT_ENC_CHANGE:
        ESP_LOGI(TAG, "加密状态变化 status=%d", event->enc_change.status);
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE_REQ: {
        /* 外设请求更新连接参数: 默认 self_params = peer_params,
           这里钳制过短的间隔, 避免连接事件变密争抢 WiFi 时隙 */
        struct ble_gap_upd_params *sp = event->conn_update_req.self_params;
        if (sp) {
            uint16_t old_min = sp->itvl_min, old_max = sp->itvl_max;
            clamp_conn_params(sp);
            if (old_min != sp->itvl_min || old_max != sp->itvl_max) {
                ESP_LOGI(TAG, "钳制对端连接参数 %u~%u -> %u~%u (1.25ms)",
                         (unsigned)old_min, (unsigned)old_max,
                         (unsigned)sp->itvl_min, (unsigned)sp->itvl_max);
            }
        }
        return 0;
    }

    case BLE_GAP_EVENT_CONN_UPDATE: {
        struct ble_gap_conn_desc d;
        if (event->conn_update.status == 0 &&
            ble_gap_conn_find(event->conn_update.conn_handle, &d) == 0) {
            ESP_LOGI(TAG, "连接参数已更新: itvl=%u(%ums) latency=%u timeout=%u(%ums)",
                     (unsigned)d.conn_itvl, (unsigned)(d.conn_itvl * 5 / 4),
                     (unsigned)d.conn_latency,
                     (unsigned)d.supervision_timeout,
                     (unsigned)((uint32_t)d.supervision_timeout * 10u));
        } else {
            ESP_LOGW(TAG, "连接参数更新失败 status=%d",
                     event->conn_update.status);
        }
        return 0;
    }

    default:
        return 0;
    }
}

/* ------------------------------------------------------------------ */
/* 多协议库共享传输层: 所有权管理                                       */
/* ------------------------------------------------------------------ */

static bool s_inited;
static char s_owner[16];

bool nb_ble_attach(const char *owner, const nb_ble_cb_t *cb)
{
    if (!owner || !cb) {
        return false;
    }
    if (s_owner[0] && strcmp(s_owner, owner) != 0) {
        ESP_LOGW(TAG, "BLE 传输层被 '%s' 占用, '%s' attach 失败（请先让对方 stop）",
                 s_owner, owner);
        return false;
    }
    if (!s_inited) {
        nb_ble_init(cb);
        s_inited = true;
    } else {
        B.cb = *cb;
    }
    strncpy(s_owner, owner, sizeof(s_owner) - 1);
    return true;
}

void nb_ble_detach(const char *owner)
{
    if (!owner || !s_owner[0] || strcmp(s_owner, owner) != 0) {
        return;
    }
    nb_ble_stop();
    /* 清空目标/匹配状态, 避免上一个库设置的定点目标或前缀
       泄漏给下一个接管的库（如 bydble 的 "FD" 前缀） */
    memset(B.target_name, 0, sizeof(B.target_name));
    memset(B.target_mac, 0, sizeof(B.target_mac));
    memset(B.match_prefix, 0, sizeof(B.match_prefix));
    B.scan_timeout_ms = 0;
    B.have_mac = false;
    B.auto_discover = true;
    s_owner[0] = '\0';
    ESP_LOGI(TAG, "BLE 传输层所有权已释放");
}

const char *nb_ble_owner(void)
{
    return s_owner;
}

/* ------------------------------------------------------------------ */
/* 协议栈生命周期                                                      */
/* ------------------------------------------------------------------ */

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);

    if (rc != 0) {
        ESP_LOGE(TAG, "无可用 BLE 地址 rc=%d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &B.own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "地址类型推断失败 rc=%d", rc);
        return;
    }
    ble_att_set_preferred_mtu(247);
    B.synced = true;
    ESP_LOGI(TAG, "NimBLE 就绪，地址类型=%u", B.own_addr_type);
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE 复位 reason=%d", reason);
    B.synced = false;
    B.connected = false;
    B.state = ST_IDLE;
}

void nb_ble_init(const nb_ble_cb_t *cb)
{
    memset(&B, 0, sizeof(B));
    if (cb) {
        B.cb = *cb;
    }
    B.conn_handle = BLE_HS_CONN_HANDLE_NONE;
    B.mtu = 23;
    B.state = ST_IDLE;
    B.auto_discover = true;   /* 未设目标前默认为自动 */

    ESP_ERROR_CHECK(nimble_port_init());

    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_svc_gap_init();
    ble_svc_gap_device_name_set("nbdash");

    nimble_port_freertos_init(ble_host_task);
}

void nb_ble_set_target(const char *name, const uint8_t *mac, bool have_mac)
{
    memset(B.target_name, 0, sizeof(B.target_name));
    if (name && name[0] != '\0') {
        strncpy(B.target_name, name, sizeof(B.target_name) - 1);
    }
    B.auto_discover = (B.target_name[0] == '\0');
    B.have_mac = have_mac && mac != NULL;
    if (B.have_mac) {
        memcpy(B.target_mac, mac, 6);
    } else {
        memset(B.target_mac, 0, sizeof(B.target_mac));
    }
    memset(B.match_prefix, 0, sizeof(B.match_prefix));
}

void nb_ble_set_target_prefix(const char *prefix)
{
    memset(B.match_prefix, 0, sizeof(B.match_prefix));
    memset(B.target_name, 0, sizeof(B.target_name));
    memset(B.target_mac, 0, sizeof(B.target_mac));
    B.have_mac = false;
    if (prefix && prefix[0] != '\0') {
        strncpy(B.match_prefix, prefix, sizeof(B.match_prefix) - 1);
        B.auto_discover = true;   /* 扫描发现前缀命中即连 */
        ESP_LOGI(TAG, "目标改为前缀匹配 '%s'", B.match_prefix);
    } else {
        B.auto_discover = true;
    }
}

int nb_ble_scan_start(uint32_t duration_ms)
{
    if (!B.synced) {
        return -1;
    }
    if (B.state == ST_SCANNING && B.scan_only) {
        return 2;               /* 已在仅扫描中（视为运行中） */
    }
    if (B.state != ST_IDLE) {
        return 0;               /* 连接流程占用中 */
    }
    ble_gap_disc_cancel();
    memset(&B.seen, 0, sizeof(B.seen));
    B.seen_n = 0;
    B.scan_only = true;

    struct ble_gap_disc_params params;
    memset(&params, 0, sizeof(params));
    params.itvl = NB_SCAN_ITVL;
    params.window = NB_SCAN_WINDOW;
    params.passive = 0;
    params.filter_duplicates = 0;
    params.limited = 0;

    B.state = ST_SCANNING;
    int rc = ble_gap_disc(B.own_addr_type,
                          (duration_ms > 0) ? duration_ms : BLE_HS_FOREVER,
                          &params, gap_event_cb, NULL);
    if (rc != 0) {
        B.scan_only = false;
        B.state = ST_IDLE;
        ESP_LOGE(TAG, "仅扫描启动失败 rc=%d", rc);
        return -1;
    }
    ESP_LOGI(TAG, "仅扫描启动 %ums", (unsigned)duration_ms);
    return 1;
}

void nb_ble_scan_stop(void)
{
    if (B.scan_only) {
        if (B.state == ST_SCANNING) {
            B.cancel_pend = true;
            ble_gap_disc_cancel();
        }
        B.scan_only = false;
        B.state = ST_IDLE;
        ESP_LOGI(TAG, "仅扫描手动停止");
    }
}

void nb_ble_set_scan_timeout(uint32_t ms)
{
    B.scan_timeout_ms = ms;
}

int nb_ble_start(void)
{
    if (!B.synced) {
        return -1;      /* 协议栈还没起来，让上层稍后再试 */
    }
    if (B.state != ST_IDLE) {
        return 0;
    }
    if (B.have_mac && !B.auto_discover) {
        int type = addr_type_of(B.target_mac);
        if (type >= 0) {
            /* 本开机周期扫到过该设备: 用广播包里的真实地址类型直连 */
            ble_addr_t addr;
            memset(&addr, 0, sizeof(addr));
            addr.type = (uint8_t)type;
            memcpy(addr.val, B.target_mac, 6);
            ESP_LOGI(TAG, "使用已保存地址直连 (类型=%u)", (unsigned)addr.type);
            try_connect(&addr);
            if (B.state == ST_CONNECTING) {
                return 1;
            }
            /* 直连发起失败退回扫描 */
        }
        /* 地址类型未知（如重启后未扫描过）→ 定点扫描匹配后用原始地址连接,
           避免猜错地址类型导致永远连不上 */
    }
    start_scan();
    return (B.state == ST_SCANNING) ? 1 : 0;
}

void nb_ble_stop(void)
{
    if (B.state == ST_SCANNING) {
        B.cancel_pend = true;
    }
    ble_gap_disc_cancel();
    B.scan_only = false;
    if (B.conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(B.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    B.state = ST_IDLE;
    B.connected = false;
}

bool nb_ble_connected(void)
{
    return B.connected;
}

bool nb_ble_is_scanning(void)
{
    return B.state == ST_SCANNING;
}

uint16_t nb_ble_mtu(void)
{
    return B.mtu;
}

bool nb_ble_peer_addr(uint8_t out[6])
{
    if (!B.peer_valid || !out) {
        return false;
    }
    memcpy(out, B.peer_mac, 6);
    return true;
}

const char *nb_ble_target_name(void)
{
    return B.target_name;
}

int nb_ble_write(const uint8_t *data, size_t len)
{
    size_t chunk;
    int rc;

    if (!B.connected || B.chr_write == 0 || !data) {
        return -1;
    }
    chunk = (B.mtu > 23) ? (size_t)(B.mtu - 3) : 20;

    while (len > 0) {
        size_t n = (len < chunk) ? len : chunk;

        /* 与安卓端一致：用 Write Without Response，降低轮询延迟 */
        rc = ble_gattc_write_no_rsp_flat(B.conn_handle, B.chr_write, data,
                                        (uint16_t)n);
        if (rc != 0) {
            /* 部分车机只支持 Write Request，退回带响应写 */
            rc = ble_gattc_write_flat(B.conn_handle, B.chr_write, data,
                                      (uint16_t)n, NULL, NULL);
        }
        if (rc != 0) {
            ESP_LOGE(TAG, "写入失败 rc=%d", rc);
            return rc;
        }
        data += n;
        len -= n;
    }
    return 0;
}

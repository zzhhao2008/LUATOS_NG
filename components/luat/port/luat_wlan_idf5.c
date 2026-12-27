#include "luat_base.h"
#include "luat_msgbus.h"
#include "luat_wlan.h"
#include "luat_timer.h"


#include "esp_attr.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_wifi_types.h"
#include "esp_smartconfig.h"
#include "esp_mac.h"
#include "esp_netif_net_stack.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "esp_timer.h"
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
#include "esp_coexist.h"
#endif

#define LUAT_LOG_TAG "wlan"
#include "luat_log.h"

#include "lwip/netif.h"
#include "luat_network_adapter.h"
#include "luat_timer.h"
#include "net_lwip2.h"
#include "lwip/tcp.h"

void net_lwip2_set_link_state(uint8_t adapter_index, uint8_t updown);

static uint8_t wlan_inited = 0;
static uint8_t wlan_is_ready = 0;

static smartconfig_event_got_ssid_pswd_t *sc_evt;

static char sta_connected_bssid[6];

char luat_sta_hostname[32];

static uint8_t smartconfig_state = 0; // 0 - idle, 1 - running
static uint8_t auto_reconnection = 0;
static uint8_t dhcp_enable = 1;

/* ---- WiFi/BLE 共存: STA 连接状态跟踪与掉线退避重连 ---- */
#define WIFI_RECON_MIN_MS      500     /* 首次重连退避 */
#define WIFI_RECON_MAX_MS      5000    /* 退避上限 */
#define WIFI_EVT_RECONNECT     0x7F01  /* 内部 msgbus 事件: 退避到期后重连 */

static volatile uint8_t  sta_linking = 0;   /* STA 正在连接/重连 */
static volatile uint8_t  sta_scanning = 0;  /* WiFi 扫描进行中 */
static uint32_t          recon_delay_ms = 0;
static esp_timer_handle_t recon_timer = NULL;

// static uint8_t ap_stack_inited = 0;
static esp_netif_t* wifiAP;
static esp_netif_t* wifiSTA;
static esp_netif_ip_info_t wlan_ap_ip_info;
static uint8_t wlan_ap_post_registered = 0;

// 从nvs恢复mac地址
#if 1
static void macaddr_restore(int id) {
    nvs_handle_t handle;
    uint8_t mac[16] = {0};
    uint8_t mac2[16] = {0};
    uint8_t empty[] = {0, 0, 0, 0, 0, 0};
    int ret = 0;
    size_t len = 6;
    // LLOGW("尝试恢复mac %d", id);
    ret = nvs_open("macaddr", NVS_READONLY, &handle);
    if (ret) {
        // LLOGD("未自定义mac地址");
        return;
    }
    if (id == 0) {
        ret = nvs_get_blob(handle, "sta", mac, &len);
        if (ESP_OK == ret && wifiSTA && 6 == len && memcmp(empty, mac, 6)) {
            esp_netif_get_mac(wifiSTA, (uint8_t*)mac2);
            LLOGD("恢复sta的自定义mac地址 %02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
            ret = esp_netif_set_mac(wifiSTA, (uint8_t*)mac);
            if (ret) {
                LLOGE("恢复sta的自定义mac地址失败");
            }
        }
        else {
            // LLOGD("没有sta的自定义mac地址");
        }
    }
    else if (id == 1) {
        ret = nvs_get_blob(handle, "ap", mac, &len);
        if (ESP_OK == ret && wifiAP && 6 == len && memcmp(empty, mac, 6)) {
            esp_netif_get_mac(wifiAP, (uint8_t*)mac2);
            LLOGD("恢复ap的自定义mac地址 %02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
            ret = esp_netif_set_mac(wifiAP, (uint8_t*)mac);
            if (ret) {
                LLOGE("恢复ap的自定义mac地址失败");
            }
        }
        else {
            // LLOGD("没有ap的自定义mac地址");
        }
    }
    
    // LLOGD("恢复mac结束 %d", id);
    nvs_close(handle);
}

static void macaddr_set(int id, uint8_t* mac) {
    nvs_handle_t handle;
    int ret = 0;
    // LLOGD("保存mac地址到nvs %d", id);
    ret = nvs_open("macaddr", NVS_READWRITE, &handle);
    if (ret) {
        // LLOGD("未自定义mac地址");
        return;
    }
    if (id == 0) {
        if (mac == NULL) {
            nvs_erase_key(handle, "sta");
            nvs_commit(handle);
            nvs_close(handle);
            return;
        }
        // LLOGD("存储sta的mac地址为 %02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        ret = nvs_set_blob(handle, "sta", mac, 6);
        if (ret) {
            LLOGE("存储sta的自定义mac地址失败");
        }
        else {
            nvs_commit(handle);
        }
    }
    else if (id == 1) {
        if (mac == NULL) {
            nvs_erase_key(handle, "ap");
            nvs_commit(handle);
            nvs_close(handle);
            return;
        }
        // LLOGD("存储ap的mac地址为 %02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        ret = nvs_set_blob(handle, "ap", mac, 6);
        if (ret) {
            LLOGE("存储ap的自定义mac地址失败");
        }
        else {
            nvs_commit(handle);
        }
    }
    // LLOGD("保存结果 %d", ret);
    nvs_close(handle);
}
#else
static void macaddr_restore(int id) {}
static void macaddr_set(int id, uint8_t* mac) {}
#endif

static int l_wlan_handler(lua_State *L, void* ptr);

/* 定时器回调: 仅投递事件, 真正的 esp_wifi_connect() 仍在 Lua 主任务上下文执行 */
static void wifi_recon_timer_cb(void *arg) {
    (void)arg;
    rtos_msg_t msg = {0};
    msg.handler = l_wlan_handler;
    msg.arg1 = WIFI_EVT_RECONNECT;
    msg.arg2 = 0;
    luat_msgbus_put(&msg, 0);
}

static void wifi_recon_start_timer(uint32_t delay_ms) {
    if (recon_timer == NULL) {
        esp_timer_create_args_t args = {
            .callback = wifi_recon_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "wifi_recon",
        };
        if (esp_timer_create(&args, &recon_timer) != ESP_OK) {
            recon_timer = NULL;
            LLOGE("wifi_recon timer create failed");
            return;
        }
    }
    esp_timer_stop(recon_timer);
    esp_timer_start_once(recon_timer, (uint64_t)delay_ms * 1000);
}

static int l_wlan_handler(lua_State *L, void* ptr) {
    rtos_msg_t* msg = (rtos_msg_t*)lua_topointer(L, -1);
    int32_t event_id = msg->arg1;
    int32_t event_tp = msg->arg2;
    char buff[64] = {0};
    lua_getglobal(L, "sys_pub");
    if (event_tp == 0) {
        switch (event_id)
        {
        case WIFI_EVENT_WIFI_READY:
            LLOGD("wifi protocol is ready");
            lua_pushstring(L, "WLAN_READY");
            lua_pushinteger(L, 1);
            //esp_netif_get_ip_info(ESP_IF_WIFI_STA,&ip_info);
            lua_call(L, 2, 0);
            break;
        case WIFI_EVENT_STA_CONNECTED:
            LLOGD("wifi connected!!!");
            /* 已关联上 AP: 结束"连接中"状态, 复位重连退避 */
            sta_linking = 0;
            recon_delay_ms = 0;
            if (recon_timer) {
                esp_timer_stop(recon_timer);
            }
            lua_pushstring(L, "WLAN_STA_CONNECTED");
            lua_call(L, 1, 0);
            lua_getglobal(L, "sys_pub");
            lua_pushstring(L, "WLAN_STATUS");
            lua_pushinteger(L, 1);
            lua_call(L, 2, 0);
            if (!dhcp_enable) {
                LLOGD("dhcp is disabled, static ip, send IP_READY");
                lua_getglobal(L, "sys_pub");
                lua_pushstring(L, "IP_READY");
                luat_wlan_get_ip(0, buff);
                lua_pushstring(L, buff);
                lua_pushinteger(L, NW_ADAPTER_INDEX_LWIP_WIFI_STA);
                lua_call(L, 3, 0);
            }
            break;
        case WIFI_EVENT_STA_DISCONNECTED:
            LLOGD("wifi disconnected!!!");
            lua_pushstring(L, "WLAN_STA_DISCONNECTED");
            lua_call(L, 1, 0);
            lua_getglobal(L, "sys_pub");
            lua_pushstring(L, "WLAN_STATUS");
            lua_pushinteger(L, 0);
            lua_call(L, 2, 0);
            lua_getglobal(L, "sys_pub");
            lua_pushstring(L, "WLAN_READY");
            lua_pushinteger(L, 0);
            lua_call(L, 2, 0);
            if (auto_reconnection && smartconfig_state == 0) {
                sta_linking = 1;
                /* 指数退避 500ms→1s→2s→4s→5s 封顶:
                   立即重连会在 BLE 扫描/轮询期间形成正反馈, 一直连不上 */
                if (recon_delay_ms < WIFI_RECON_MIN_MS) {
                    recon_delay_ms = WIFI_RECON_MIN_MS;
                } else if (recon_delay_ms * 2 > WIFI_RECON_MAX_MS) {
                    recon_delay_ms = WIFI_RECON_MAX_MS;
                } else {
                    recon_delay_ms *= 2;
                }
                LLOGD("auto reconnecting in %u ms ...", (unsigned)recon_delay_ms);
                wifi_recon_start_timer(recon_delay_ms);
            }
            break;
        case WIFI_EVT_RECONNECT:
            if (auto_reconnection && smartconfig_state == 0) {
                sta_linking = 1;
                LLOGD("auto reconnecting ...");
                esp_wifi_connect();
            }
            break;
        case WIFI_EVENT_STA_START:
            LLOGD("wifi station start");
            macaddr_restore(0);
            break;
        case WIFI_EVENT_STA_STOP:
            LLOGD("wifi station stop");
            sta_linking = 0;
            if (recon_timer) {
                esp_timer_stop(recon_timer);
            }
            break;
        case WIFI_EVENT_SCAN_DONE:
            LLOGD("wifi scan done");
            sta_scanning = 0;
            lua_pushstring(L, "WLAN_SCAN_DONE");
            lua_call(L, 1, 0);
            break;
        case WIFI_EVENT_AP_START:
            LLOGD("wifi ap start");
            macaddr_restore(1);
            break;
        case WIFI_EVENT_AP_STOP:
            LLOGD("wifi ap stop");
            break;
        case WIFI_EVENT_AP_STACONNECTED :
            LLOGD("wifi ap sta connected");
            lua_pushstring(L, "WLAN_AP_CONNECTED");
            lua_call(L, 1, 0);
            break;
        case WIFI_EVENT_AP_STADISCONNECTED :
            LLOGD("wifi ap sta disconnected");
            lua_pushstring(L, "WLAN_AP_DISCONNECTED");
            lua_call(L, 1, 0);
            break;
        default:
            LLOGI("unkown event %d", event_id);
            break;
        }
    }
    else if (event_tp == 1) {
        if (event_id == IP_EVENT_STA_GOT_IP) {
            /* 拿到 IP: 连接流程结束, 复位重连退避 */
            sta_linking = 0;
            recon_delay_ms = 0;
            if (recon_timer) {
                esp_timer_stop(recon_timer);
            }
            luat_wlan_get_ip(0, buff);
            LLOGD("sta_ip %s", buff);
            lua_pushstring(L, "IP_READY");
            lua_pushstring(L, buff);
            lua_pushinteger(L, NW_ADAPTER_INDEX_LWIP_WIFI_STA);
            lua_call(L, 3, 0);
        }
        else if (event_id == IP_EVENT_AP_STAIPASSIGNED) {
            LLOGD("wifi ap sta connected");
            lua_pushstring(L, "WLAN_AP_STA_IP_READY");
            char tmp[32];
            esp_ip4_addr_t ip4 = {
                .addr = (uint32_t)ptr
            };
            sprintf(tmp, IPSTR, IP2STR(&ip4));
            lua_pushstring(L, tmp);
            lua_call(L, 2, 0);
        }
    }
    else if (event_tp == 2) {
        if (event_id == SC_EVENT_SCAN_DONE) {
            LLOGD("smartconfig Scan done");
        }
        else if (event_id == SC_EVENT_SCAN_DONE) {
            LLOGD("smartconfig Found channel");
        }
        else if (event_id == SC_EVENT_GOT_SSID_PSWD) {
            LLOGD("smartconfig Got ssid and password");
            smartconfig_event_got_ssid_pswd_t *evt = sc_evt;
            wifi_config_t wifi_config;
            uint8_t ssid[33] = { 0 };
            uint8_t password[65] = { 0 };
            // uint8_t rvd_data[33] = { 0 };

            bzero(&wifi_config, sizeof(wifi_config_t));
            memcpy(wifi_config.sta.ssid, evt->ssid, sizeof(wifi_config.sta.ssid));
            memcpy(wifi_config.sta.password, evt->password, sizeof(wifi_config.sta.password));
            wifi_config.sta.bssid_set = evt->bssid_set;
            if (wifi_config.sta.bssid_set == true) {
                memcpy(wifi_config.sta.bssid, evt->bssid, sizeof(wifi_config.sta.bssid));
            }

            memcpy(ssid, evt->ssid, sizeof(evt->ssid));
            memcpy(password, evt->password, sizeof(evt->password));
            LLOGD("SSID [%s] PASSWORD [%s]", ssid, password);
            // ESP_LOGI(TAG, "SSID:%s", ssid);
            // ESP_LOGI(TAG, "PASSWORD:%s", password);
            // if (evt->type == SC_TYPE_ESPTOUCH_V2) {
            //     ESP_ERROR_CHECK( esp_smartconfig_get_rvd_data(rvd_data, sizeof(rvd_data)) );
            //     ESP_LOGI(TAG, "RVD_DATA:");
            //     for (int i=0; i<33; i++) {
            //         printf("%02x ", rvd_data[i]);
            //     }
            //     printf("\n");
            // }

            esp_wifi_disconnect();
            esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
            esp_wifi_connect();

            lua_pushstring(L, "SC_RESULT");
            lua_pushstring(L, (const char*)ssid);
            lua_pushstring(L, (const char*)password);
            lua_call(L, 3, 0);
        }
        else if (event_id == SC_EVENT_SEND_ACK_DONE) {
            esp_smartconfig_stop();
            smartconfig_state = 0;
        }
    }
    return 0;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data) {
    rtos_msg_t msg = {0};
    msg.handler = l_wlan_handler;
    msg.arg1 = event_id;

    LLOGD("wifi event %d", event_id);
    switch (event_id) {
        case WIFI_EVENT_STA_DISCONNECTED: {
            wlan_is_ready = 0;
            #ifdef LUAT_USE_NETWORK
            net_lwip2_set_link_state(NW_ADAPTER_INDEX_LWIP_WIFI_STA, 0);
            #endif
            // wifi_event_sta_disconnected_t* sta = (wifi_event_sta_disconnected_t*)event_data;
            memset(sta_connected_bssid, 0, sizeof(sta_connected_bssid));
            break;
        }
        case WIFI_EVENT_STA_CONNECTED: {
            wifi_event_sta_connected_t *sta = (wifi_event_sta_connected_t*)event_data;
            memcpy(sta_connected_bssid, sta->bssid, 6);
            break;
        }
        case WIFI_EVENT_AP_START: {
            #ifdef LUAT_USE_NETWORK
            net_lwip2_set_netif(NW_ADAPTER_INDEX_LWIP_WIFI_AP, esp_netif_get_netif_impl(wifiAP));
            net_lwip2_set_link_state(NW_ADAPTER_INDEX_LWIP_WIFI_AP, 1);
            #endif
            break;
        }
        case WIFI_EVENT_AP_STOP: {
            #ifdef LUAT_USE_NETWORK
            net_lwip2_set_link_state(NW_ADAPTER_INDEX_LWIP_WIFI_AP, 0);
            #endif
            break;
        }
        case WIFI_EVENT_STA_BEACON_TIMEOUT : {
            LLOGD("wifi sta beacon timeout");
            return;
        }
        case WIFI_EVENT_AP_STACONNECTED: {
            wifi_event_ap_staconnected_t *e = (wifi_event_ap_staconnected_t *)event_data;
            if (e) {
                LLOGI("ap sta joined aid=%u mac=%02x:%02x:%02x:%02x:%02x:%02x intheap=%u/%u",
                      (unsigned)e->aid, e->mac[0], e->mac[1], e->mac[2],
                      e->mac[3], e->mac[4], e->mac[5],
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            }
            break;
        }
        case WIFI_EVENT_AP_STADISCONNECTED: {
            wifi_event_ap_stadisconnected_t *e = (wifi_event_ap_stadisconnected_t *)event_data;
            if (e) {
                LLOGI("ap sta left reason=%d aid=%u mac=%02x:%02x:%02x:%02x:%02x:%02x intheap=%u/%u",
                      (int)e->reason, (unsigned)e->aid, e->mac[0], e->mac[1], e->mac[2],
                      e->mac[3], e->mac[4], e->mac[5],
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            }
            break;
        }
    }
    luat_msgbus_put(&msg, 0);
}

static void ip_event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data) {
    rtos_msg_t msg = {0};
    msg.handler = l_wlan_handler;
    msg.arg1 = event_id;
    msg.arg2 = 1;
    // ip_event_got_ip_t *event;
    ip_event_ap_staipassigned_t* ap_sta_event;

    LLOGD("ip event %d", event_id);
    if (event_id == IP_EVENT_STA_GOT_IP) {
        wlan_is_ready = 1;
        // event = (ip_event_got_ip_t*)event_data;
        // sprintf(sta_ip, IPSTR, IP2STR(&event->ip_info.ip));
        // sprintf(sta_gw, IPSTR, IP2STR(&event->ip_info.gw));
        #ifdef LUAT_USE_NETWORK
        net_lwip2_set_netif(NW_ADAPTER_INDEX_LWIP_WIFI_STA, esp_netif_get_netif_impl(wifiSTA));
        net_lwip2_set_link_state(NW_ADAPTER_INDEX_LWIP_WIFI_STA, 1);
        #endif
    }
    else if (event_id == IP_EVENT_AP_STAIPASSIGNED) {
        ap_sta_event = (ip_event_ap_staipassigned_t*)event_data;
        char tmp[32];
        sprintf(tmp, IPSTR, IP2STR(&ap_sta_event->ip));
        LLOGI("ap sta ip assigned %s", tmp);
        msg.ptr = (void*)ap_sta_event->ip.addr;
    }
    luat_msgbus_put(&msg, 0);
    // LLOGD("ip_event_handler is done");
}

static void sc_event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data) {
    rtos_msg_t msg = {0};
    msg.handler = l_wlan_handler;
    msg.arg1 = event_id;
    msg.arg2 = 2;
    
    if (event_id == SC_EVENT_GOT_SSID_PSWD && sc_evt != NULL) {
        memcpy(sc_evt, event_data, sizeof(smartconfig_event_got_ssid_pswd_t));
    }

    LLOGD("sc event %d", event_id);
    luat_msgbus_put(&msg, 0);
}

extern void luat_ntp_autosync(void);
int luat_wlan_init(luat_wlan_config_t *conf) {
    int ret = 0;
    if (wlan_inited == 0) {
        esp_netif_init();
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL);
        esp_event_handler_register(IP_EVENT,   ESP_EVENT_ANY_ID, &ip_event_handler,   NULL);
        esp_event_handler_register(SC_EVENT,   ESP_EVENT_ANY_ID, &sc_event_handler,   NULL);

        wifiSTA = esp_netif_create_default_wifi_sta();

        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        /* 注意: 静态 RX 缓冲必须保持 2。本固件内部 RAM 紧张(LVGL/音频等),
           调大到 6 时 esp_wifi_init 分配静态 RX 缓冲失败(OOM 0x101,
           "Expected to init 6 rx buffer, actual is 2"), 导致 WiFi 初始化失败。
           共存稳定性靠关省电/coex 偏向 WiFi/BLE 侧限流解决, 不靠加缓冲。 */
        cfg.static_rx_buf_num = 2;
        cfg.static_tx_buf_num = 2;

        ret = esp_wifi_init(&cfg);
        if (ret)
            LLOGD("esp_wifi_init ret %d", ret);
        esp_wifi_set_mode(WIFI_MODE_STA);
        ret = esp_netif_set_hostname(wifiSTA, luat_wlan_get_hostname(0));
        #ifdef LUAT_USE_NETWORK
            net_lwip2_register_adapter(NW_ADAPTER_INDEX_LWIP_WIFI_AP);
            net_lwip2_register_adapter(NW_ADAPTER_INDEX_LWIP_WIFI_STA);
        #endif
        if (ret)
            LLOGD("esp_netif_set_hostname ret %d", ret);
        if (dhcp_enable) {
            // LLOGD("自动启动dhcp");
            ret = esp_netif_dhcpc_start(wifiSTA);
            if (ret)
                LLOGD("esp_netif_dhcpc_start ret %d", ret);
        }
        else {
            // LLOGD("禁用dhcp");
        }
    }
    ret = esp_wifi_start();
    if (ret)
        LLOGD("esp_wifi_start ret %d", ret);

#ifdef LUAT_USE_NIMBLE
#if CONFIG_BT_ENABLED
    /* BLE 同时工作时关闭 WiFi 省电:
       默认 MIN_MODEM 下 WiFi 只在 DTIM 醒来, 被 BLE 连接事件/扫描挤占后
       容易丢 beacon → 掉线 → 立即重连 → 更难连上; 关闭省电可显著提高稳定性 */
    esp_wifi_set_ps(WIFI_PS_NONE);
#endif
#endif
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
    /* 共存策略偏向 WiFi: BLE 扫描/高频轮询时优先保证 WiFi 扫描/关联/吞吐 */
    if (wlan_inited == 0) {
        esp_err_t coex_ret = esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
        if (coex_ret != ESP_OK) {
            LLOGD("esp_coex_preference_set ret %d", (int)coex_ret);
        }
    }
#endif

    wlan_inited = 1;

    // 是否自动开启ntp
#ifndef LUAT_USE_SNTP_NOT_AUTO
    luat_ntp_autosync();
#endif

    return 0;
}

// 设置wifi模式
int luat_wlan_mode(luat_wlan_config_t *conf) {
    switch (conf->mode)
    {
    case LUAT_WLAN_MODE_NULL:
        esp_wifi_set_mode(WIFI_MODE_NULL);
        break;
    case LUAT_WLAN_MODE_STA:
        esp_wifi_set_mode(WIFI_MODE_STA);
        break;
    case LUAT_WLAN_MODE_AP:
        esp_wifi_set_mode(WIFI_MODE_AP);
        break;
    case LUAT_WLAN_MODE_APSTA:
        esp_wifi_set_mode(WIFI_MODE_APSTA);
        break;
    }
    return 0;
}

// 是否已经连上wifi
int luat_wlan_ready(void) {
    return wlan_is_ready;
}

// STA 是否正在扫描/连接/重连中（供 BLE 侧共存让路: 降低轮询/扫描占空）
int luat_wlan_sta_linking(void) {
    return (sta_linking || sta_scanning) ? 1 : 0;
}

int luat_wlan_connect(luat_wlan_conninfo_t* info) {
    int ret = 0;
    wifi_config_t cfg = {0};
    // 允许重用一起的ssid和passwd数据直接重连
    if (strlen(info->ssid) || info->bssid[5]) {
        // LLOGD("connect %s %s", info->ssid, info->password);
        memcpy(cfg.sta.ssid, info->ssid, strlen(info->ssid));
        memcpy(cfg.sta.password, info->password, strlen(info->password));
        memcpy(cfg.sta.bssid, info->bssid, 6);
        esp_wifi_set_config(WIFI_IF_STA, &cfg);
    }
    auto_reconnection = 1;
    recon_delay_ms = 0;
    if (recon_timer) {
        esp_timer_stop(recon_timer);
    }
    sta_linking = 1;

    ret = esp_wifi_connect();
    if (ret) {
        sta_linking = 0;
        LLOGD("esp_wifi_connect ret %d", ret);
    }
    return ret;
}

int luat_wlan_disconnect(void) {
    int ret = 0;
    auto_reconnection = 0;
    sta_linking = 0;
    recon_delay_ms = 0;
    if (recon_timer) {
        esp_timer_stop(recon_timer);
    }
    ret = esp_wifi_disconnect();
    if (ret)
        LLOGD("esp_wifi_disconnect ret %d", ret);
    return ret;
}

int luat_wlan_scan(void) {
    static const wifi_scan_config_t conf = {0};
    int ret = esp_wifi_scan_start(&conf, false);
    if (ret == 0) {
        sta_scanning = 1;
    }
    return ret;
}

int luat_wlan_scan_get_result(luat_wlan_scan_result_t *results, size_t ap_limit) {
    uint16_t num = ap_limit;
    luat_wlan_scan_result_t *tmp = results;
    wifi_ap_record_t *ap_info = luat_heap_malloc(sizeof(wifi_ap_record_t) * ap_limit);
    if (ap_info == NULL)
        return 0;
    esp_wifi_scan_get_ap_records(&num, ap_info);
    for (size_t i = 0; i < num; i++)
    {
        memcpy(tmp[i].ssid, ap_info[i].ssid, strlen((const char*)ap_info[i].ssid));
        memcpy(tmp[i].bssid, ap_info[i].bssid, 6);
        tmp[i].rssi = ap_info[i].rssi;
    }
    luat_heap_free(ap_info);
    return num;
}

int luat_wlan_smartconfig_start(int tp) {
    if (smartconfig_state != 0) {
        LLOGI("smartconfig is running");
        return 0;
    }
    switch (tp)
    {
    case LUAT_SC_TYPE_ESPTOUCH:
        esp_smartconfig_set_type(SC_TYPE_ESPTOUCH);
        break;
    case LUAT_SC_TYPE_ESPTOUCH_AIRKISS:
        esp_smartconfig_set_type(SC_TYPE_ESPTOUCH_AIRKISS);
        break;
    case LUAT_SC_TYPE_AIRKISS:
        esp_smartconfig_set_type(SC_TYPE_AIRKISS);
        break;
    case LUAT_SC_TYPE_ESPTOUCH_V2:
        esp_smartconfig_set_type(SC_TYPE_ESPTOUCH_V2);
        break;
    default:
        esp_smartconfig_set_type(SC_TYPE_ESPTOUCH);
        break;
    }
    if (sc_evt == NULL) {
        sc_evt = luat_heap_malloc(sizeof(smartconfig_event_got_ssid_pswd_t));
    }
    smartconfig_start_config_t cfg = SMARTCONFIG_START_CONFIG_DEFAULT();
    esp_smartconfig_start(&cfg);
    smartconfig_state = 1;
    return 0;
}

int luat_wlan_smartconfig_stop(void) {
    esp_smartconfig_stop();
    smartconfig_state = 0;
    return 0;
}

int luat_wlan_get_mac(int id, char* mac) {
    // LLOGD("尝试读取MAC %d", id);
    int ret = -1;
    if (id == 0 && wifiSTA != NULL) {
        ret = esp_netif_get_mac(wifiSTA, (uint8_t*)mac);
    }
    if (id == 1 && wifiAP != NULL) {
        ret = esp_netif_get_mac(wifiAP, (uint8_t*)mac);
    }
    return ret;
}

int luat_wlan_set_mac(int id, const char* mac) {
    const char emac[6] = {0,0,0,0,0,0};
    // LLOGD("设置MAC地址 %d %02X%02X%02X%02X%02X%02X", id, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    int ret = -1;
    if (id == 0 && wifiSTA != NULL) {
        if (!memcmp(mac, emac, 6)) {
            // 清除自定义mac
            macaddr_set(0, NULL);
            return 0;
        }
        ret = esp_netif_set_mac(wifiSTA, (uint8_t*)mac);
        if (ret == 0) {
            macaddr_set(0, (uint8_t*)mac);
        }
    }
    if (id == 1 && wifiAP != NULL) {
        if (!memcmp(mac, emac, 6)) {
            // 清除自定义mac
            macaddr_set(1, NULL);
            return 0;
        }
        ret = esp_netif_set_mac(wifiAP, (uint8_t*)mac);
        if (ret == 0) {
            macaddr_set(1, (uint8_t*)mac);
        }
    }
    if (ret)
        LLOGE("设置结果 %d", ret);
    return ret;
}

static inline uint32_t to_esp_ipv4(uint8_t* data) {
    return data[0] + (data[1] << 8) + (data[2] << 16) + (data[3] << 24);
}

// AP_START 之后兜底: 确保 netif 已 UP 且 DHCP 服务确实在运行(status=STARTED)
// 该 handler 注册在 IDF 默认 AP handler 之后, 因此执行时 netif 已由 IDF 启动
static void wlan_ap_post_start_handler(void *arg, esp_event_base_t event_base,
                                       int32_t event_id, void *event_data)
{
    (void)arg; (void)event_base; (void)event_id; (void)event_data;
    if (wifiAP == NULL) {
        return;
    }
    esp_netif_dhcp_status_t st = ESP_NETIF_DHCP_INIT;
    bool up = esp_netif_is_netif_up(wifiAP);
    esp_netif_dhcps_get_status(wifiAP, &st);
    LLOGI("ap_post_start: netif_up=%d dhcps_status=%d", up ? 1 : 0, (int)st);
    if (!up) {
        // esp_netif_start() 属于 private API, 这里走公开的 action_start 包装
        esp_netif_action_start(wifiAP, WIFI_EVENT, WIFI_EVENT_AP_START, NULL);
        up = esp_netif_is_netif_up(wifiAP);
        LLOGI("ap_post_start: action_start up=%d", up ? 1 : 0);
    }
    if (wlan_ap_ip_info.ip.addr == 0) {
        return;
    }
    // 无条件重建 DHCP 服务(AP 刚启动尚无客户端): 确保走 netif_up 分支真正 dhcps_start
    esp_err_t e1 = esp_netif_dhcps_stop(wifiAP);
    esp_err_t e2 = esp_netif_set_ip_info(wifiAP, &wlan_ap_ip_info);
    esp_err_t e3 = esp_netif_dhcps_start(wifiAP);
    esp_netif_dhcps_get_status(wifiAP, &st);
    LLOGI("ap_post_start: dhcps stop=%d setip=%d start=%d status=%d up=%d",
          (int)e1, (int)e2, (int)e3, (int)st, up ? 1 : 0);
}

int luat_wlan_ap_start(luat_wlan_apinfo_t *apinfo) {
    wifi_mode_t mode = 0;
    int ret = 0;
    wifi_config_t cfg = {0};

    cfg.ap.channel = 1;
    cfg.ap.max_connection = 5;

    memcpy(cfg.ap.ssid, apinfo->ssid, strlen(apinfo->ssid));
    cfg.ap.ssid_len = strlen(apinfo->ssid);
    if (strlen(apinfo->password) >= 6) {
        memcpy(cfg.ap.password, apinfo->password, strlen(apinfo->password));
        cfg.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK;
    }
    else {
        cfg.ap.authmode = WIFI_AUTH_OPEN;
    }
    if (apinfo->channel) {
        cfg.ap.channel = apinfo->channel;
    }
    if (apinfo->hidden) {
        cfg.ap.ssid_hidden = apinfo->hidden;
    }
    if (apinfo->max_conn) {
        cfg.ap.max_connection = apinfo->max_conn;
    }

    LLOGD("softap %s %s", apinfo->ssid, apinfo->password);

    ret = esp_wifi_stop();
    if (ret)
        LLOGD("esp_wifi_stop ret %d", ret);

    if (wifiAP == NULL) {
        wifiAP = esp_netif_create_default_wifi_ap();
    }
    esp_netif_ip_info_t ipInfo = {0};
    if (apinfo->gateway[0]) {
        ipInfo.ip.addr = apinfo->gateway[0] + (apinfo->gateway[1] << 8) + (apinfo->gateway[2] << 16) + (apinfo->gateway[3] << 24);
        ipInfo.gw.addr =   apinfo->gateway[0] + (apinfo->gateway[1] << 8) + (apinfo->gateway[2] << 16) + (apinfo->gateway[3] << 24);
        ipInfo.netmask.addr =   apinfo->netmask[0] + (apinfo->netmask[1] << 8) + (apinfo->netmask[2] << 16) + (apinfo->netmask[3] << 24);
        ret = esp_netif_dhcps_stop(wifiAP);
        if (ret)
            LLOGD("esp_netif_dhcps_stop ret %d", ret);
        ret = esp_netif_set_ip_info(wifiAP, &ipInfo);
        if (ret)
            LLOGD("esp_netif_set_ip_info ret %d", ret);
        ret = esp_netif_dhcps_start(wifiAP);
        if (ret)
            LLOGD("esp_netif_dhcps_start ret %d", ret);
    }
    else {
        ip4_addr_t ip4, mask4;
        IP4_ADDR(&ip4, 192, 168, 4, 1);
        IP4_ADDR(&mask4, 255, 255, 255, 0);
        ipInfo.ip.addr = ip4.addr;
        ipInfo.gw.addr = ip4.addr;
        ipInfo.netmask.addr = mask4.addr;
        LLOGD("default gw 192.168.4.1 mask 255.255.255.0");
    }
    wlan_ap_ip_info = ipInfo;

    if (!wlan_ap_post_registered) {
        // 在 IDF 默认 AP_START handler 之后执行(先注册的先执行)
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_START,
                                   &wlan_ap_post_start_handler, NULL);
        wlan_ap_post_registered = 1;
    }

    ret = esp_wifi_get_mode(&mode);
    if (mode == WIFI_MODE_NULL || mode == WIFI_MODE_STA) {
        LLOGI("auto set to APSTA mode");
        ret = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (ret)
            LLOGD("esp_wifi_set_mode ret %d", ret);
    }
    ret = esp_wifi_set_config(WIFI_IF_AP, &cfg);
    if (ret)
        LLOGD("esp_wifi_set_config ret %d", ret);
    ret = esp_wifi_start();
    if (ret)
        LLOGD("esp_wifi_start ret %d", ret);
    return ret;
}

int luat_wlan_get_ip(int type, char* data) {
    struct netif* nt = NULL;
    if (type == 0) {
        if (wifiSTA != NULL)
            nt = esp_netif_get_netif_impl(wifiSTA);
    }
    else {
        if (wifiAP != NULL)
            nt = esp_netif_get_netif_impl(wifiAP);
    }
    if (nt == NULL) {
        data[0] = 0;
        return 0;
    }
    sprintf(data, IPSTR, IP2STR(&nt->ip_addr));
    return 0;
}

int luat_wlan_set_ps(int mode) {
    if (mode == 0) {
        esp_wifi_set_ps(WIFI_PS_NONE);
    }
    else if (mode == 1) {
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    }
    else if (mode == 2) {
        esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
    }
    else {
        LLOGE("unkown wifi ps mode %d", mode);
        return -1;
    }
    return 0;
}

int luat_wlan_get_ps(void) {
    wifi_ps_type_t mode = WIFI_PS_NONE;
    esp_wifi_get_ps(&mode);
    return mode;
}

int luat_wlan_get_ap_bssid(char* buff) {
    memcpy(buff, sta_connected_bssid, 6);
    return 0;
}

int luat_wlan_get_ap_rssi(void) {
    wifi_ap_record_t ap;
    esp_wifi_sta_get_ap_info(&ap);
    return ap.rssi;
}

int luat_wlan_get_ap_gateway(char* buff) {
    esp_netif_ip_info_t ipInfo = {0};
    buff[0] = 0x00;
    if (wifiSTA == NULL) {
        return 0;
    }
    int ret = esp_netif_get_ip_info(wifiSTA, &ipInfo);
    if (ret == 0) {
        sprintf(buff, IPSTR, IP2STR(&ipInfo.gw));
    }
    return 0;
}

const char* luat_wlan_get_hostname(int id) {
    if (luat_sta_hostname[0] == 0) {
        char mac[6];
        esp_read_mac((uint8_t*)mac, 0);
        sprintf_(luat_sta_hostname, "LUATOS_%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    return (const char*)luat_sta_hostname;
}

int luat_wlan_set_hostname(int id, const char* hostname) {
    if (hostname == NULL || hostname[0] == 0) {
        return 0;
    }
    memcpy(luat_sta_hostname, hostname, strlen(hostname) + 1);
    esp_netif_set_hostname(wifiSTA, luat_sta_hostname);
    return 0;
}

int luat_wlan_ap_stop(void) {
    esp_wifi_stop();
    return 0;
}

int luat_wlan_set_station_ip(luat_wlan_station_info_t *info) {
    esp_netif_ip_info_t ipInfo = {0};
    int ret = 0;
    if (wifiSTA == NULL) {
        LLOGE("call wlan.init() first");
        return -1;
    }
    dhcp_enable = info->dhcp_enable;
    if (!info->dhcp_enable) {
        esp_netif_dhcpc_stop(wifiSTA);
        ipInfo.ip.addr = to_esp_ipv4(info->ipv4_addr);
        ipInfo.gw.addr = to_esp_ipv4(info->ipv4_gateway);
        ipInfo.netmask.addr = to_esp_ipv4(info->ipv4_netmask);
        ret = esp_netif_set_ip_info(wifiSTA, &ipInfo);
        if (ret)
            LLOGD("esp_netif_set_ip_info ret %d", ret);
        LLOGD("dhcp is disabled");
        LLOGD("Sta IP %d.%d.%d.%d MASK %d.%d.%d.%d GW %d.%d.%d.%d", 
                info->ipv4_addr[0],   info->ipv4_addr[1],   info->ipv4_addr[2],   info->ipv4_addr[3],
                info->ipv4_netmask[0],info->ipv4_netmask[1],info->ipv4_netmask[2],info->ipv4_netmask[3],
                info->ipv4_gateway[0],info->ipv4_gateway[1],info->ipv4_gateway[2],info->ipv4_gateway[3]
        );
    }
    else {
        ret = esp_netif_dhcpc_start(wifiSTA);
        if (ret)
            LLOGD("esp_netif_dhcpc_start ret %d", ret);
        LLOGD("dhcp enabled");
    }
    return ret;
}

// 比亚迪骑行堡垒电池 BMS 蓝牙读取组件
// 协议来源:
//   · https://byd.joytech.fun/ （Web BLE 在线演示, 实测可用, 寄存器映射以此为准）
//   · yu1745/ble-battery + linux.do/t/topic/2644911
//   · ESP32-NBDASH docs/05-byd-bms.md（响应帧格式与电压偏移与实测不符, 已修正）
// SPDX-License-Identifier: MIT

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 电芯串数上限（X1 76V 45Ah 为 24S） */
#define BYD_CELL_MAX 24

/** 一次完整轮询拿到的 124 字节寄存器缓冲长度 */
#define BYD_REG_BUF_LEN 124

/** BMS 寄存器区起始地址 */
#define BYD_REG_BASE 0x1000

/**
 * 全量数据快照（寄存器映射以 byd.joytech.fun 实测代码为准）。
 * 所有字段只有一轮轮询完成后才整体有效。
 */
typedef struct {
    uint32_t tick_ms;        /* 采样时刻（开机毫秒） */
    uint32_t timestamp;      /* BMS 时间戳, unix 秒（off 16, LE32） */

    uint16_t voltage_mv;     /* 总电压 mV（off 20, ×0.01V） */
    int16_t  current_ca;     /* 电流 ×0.01A, 充电为正（off 26, LE16 有符号） */
    int16_t  avg_current_ca; /* 平均电流 ×0.01A（off 24） */
    int32_t  power_w;        /* 功率 = V×I, 带符号 */

    uint16_t soc_x10;        /* 电量 ×0.1%（off 48）, SoC 为 0 时用容量比兜底 */
    uint16_t soh_x10;        /* 健康度 ×0.1%（off 50） */
    uint32_t cap_remain_e3;  /* 剩余容量 ×0.001Ah（off 52, LE32） */
    uint32_t cap_full_e3;    /* 满充容量 ×0.001Ah（off 56, LE32） */
    uint16_t cycles;         /* 循环次数（off 60） */

    int16_t  temp_cell_x10;  /* 电芯温度 ×0.1℃（off 28） */
    int16_t  temp_env_x10;   /* 环境温度 ×0.1℃（off 30） */
    int16_t  temp_mos_x10;   /* MOS 温度 ×0.1℃（off 32） */
    int16_t  probe_x10[4];   /* 温度探针 ×0.1℃（off 116/118/120/122, 异常值剔除） */
    uint8_t  probe_count;
    int16_t  temp_min_x10;   /* 上述全部温度的最小值 */
    int16_t  temp_max_x10;   /* 上述全部温度的最大值 */

    uint16_t cell_mv[BYD_CELL_MAX]; /* 电芯电压 mV（off 68 起） */
    uint8_t  cell_count;     /* 电芯串数（off 63 单字节, 截断到 24） */
    uint16_t delta_mv;       /* 压差: off 40 的 BMS 计算值, 为 0 时用电芯 max-min */

    uint8_t  mos_on;         /* bit0=放电 MOS 开, bit1=充电 MOS 开（off 12） */
    uint8_t  charge_state;   /* 0 静置 / 1 充电 / 2 放电（按平均电流判定） */
    uint32_t balance_mask;   /* 均衡位图（off 64, LE32, bit n = 第 n 串均衡中） */
    uint8_t  flags[16];      /* 原始状态字节 0..15（控制/保护/故障/告警/状态区） */
} byd_bms_data_t;

/** 广播（免连接）快照: manufacturer data 里解析出的电压/电量 */
typedef struct {
    bool     valid;
    uint8_t  sn[33];         /* ASCII 序列号（NUL 结尾） */
    uint16_t voltage_mv;     /* 总电压 mV */
    uint16_t soc_x10;        /* 电量 ×0.1% */
} byd_adv_snap_t;

typedef struct {
    /** 需要向外发一帧 ASCII hex 命令（由 BLE 层写入 NUS 写特征） */
    void (*on_cmd)(const char *hex, size_t len);
    /** 一轮 124 字节轮询完成且解析成功（回调在锁外, 但仍在 host/worker 任务上下文） */
    void (*on_snapshot)(const byd_bms_data_t *data);
    /** 用户原始读结果; payload==NULL 表示超时 */
    void (*on_raw)(uint16_t addr, const uint8_t *payload, size_t len);
} byd_bms_cb_t;

/** 初始化（幂等） */
void byd_bms_init(const byd_bms_cb_t *cb);

/** BLE 层 notify 原样喂入（NUS 通知特征收到的 ASCII hex 数据, 可能分片） */
void byd_bms_on_notify(const uint8_t *data, size_t len);

/**
 * 轮询调度 tick: 已连接状态下由 worker 周期调用。
 * 内部完成分块发送/超时重试/收齐解析; 连续失败自动降级分块
 * 60 → 32 → 20 → 12 → 4（对齐 byd.joytech.fun 的降级策略）。
 */
void byd_bms_tick(uint32_t now_ms);

/** 断链复位: 丢弃半截帧/挂起轮次（快照数据保留, 由上层决定是否清） */
void byd_bms_reset(void);

/** 设置轮询间隔 ms（默认 3000, 建议 2000~5000） */
void byd_bms_set_interval(uint32_t ms);
uint32_t byd_bms_interval(void);

/** 取最近一轮快照拷贝; 从未成功过返回 false */
bool byd_bms_snapshot(byd_bms_data_t *out);

/**
 * 发起一次用户自定义寄存器读（异步, 结果经 on_raw 返回）。
 * 与轮询共用链路, 会插队在下一轮分块之前; 同时只允许一个挂起请求。
 * @param addr 寄存器地址（如 0x1000）
 * @param len  读取字节数（1~60）
 */
bool byd_bms_request(uint16_t addr, uint8_t len);

/** 是否有挂起的用户读请求 */
bool byd_bms_request_busy(void);

/**
 * 解析广播 manufacturer data（比亚迪格式: 序列号 ASCII + LE16 电压 + LE16 电量）。
 * 兼容 BLE 规范的 2 字节 Company ID 前缀（NimBLE 的 mfg_data 就带它）:
 * 电压/电量按尾部 4 字节定位, 序列号取中间最长可打印 ASCII 段。
 * @return true 解析成功并填充 out
 */
bool byd_bms_parse_adv(const uint8_t *mfr, size_t len, byd_adv_snap_t *out);

/** Modbus CRC16（多项式 0xA001, 初值 0xFFFF）——测试辅助, 也导出供外部自检 */
uint16_t byd_modbus_crc16(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif

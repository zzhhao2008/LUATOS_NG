# bydble 组件 - 比亚迪骑行堡垒电池蓝牙读取

> 目标：ESP32 作为 NimBLE Central 连接比亚迪骑行堡垒电池（如 X1 76V 45Ah，
> 广播名 `FD` 开头），轮询读取电压 / 电流 / 功率 / 电量 / 温度 / 电芯压差等实时数据。
> 协议来源：**https://byd.joytech.fun/（Web BLE 在线演示，实测可用，寄存器映射以此为准）**
> + `yu1745/ble-battery` + linux.do/t/topic/2644911。
> 注意：ESP32-NBDASH 的 `docs/05-byd-bms.md` 中响应帧格式与电压偏移和实测不符，本文已修正。

## 1. 组件结构

```
LuatOS/components/bydble/
├── inc/byd_bms.h            # 数据结构与协议核 API
└── src/
    ├── byd_bms.c            # 协议核: Modbus CRC16 / 帧组包重组 / 124B 寄存器解析 / 轮询状态机
    └── luat_lib_bydble.c    # Lua 库: worker 任务 / 自动重连 / 事件派发 / Lua API
```

与 `nbdash` 组件共用同一条 NimBLE 主机传输层（`nb_ble.c`），**两者互斥**，
通过 `nb_ble_attach("nbdash"/"bydble")` 所有权机制协调：
先调用的库占用 BLE，另一个库 start 时会失败并提示先 `stop()` 对方。
`nbdash.stop()` / `bydble.stop()` 会释放所有权。

## 2. 协议要点

- 设备识别：广播名 `FD` 前缀（例 `FDA90705`）；连接后暴露 NUS
  `6E400001-B5A3-F393-E0A9-E50E24DCCA9E`（写 0x...02 / Notify 0x...03）。
- 帧全部是 ASCII hex 文本：
  - 命令：`F403 + addr(4hex) + len(2hex) + CRC(4hex)`
    （示例：读 0x1000 起 60 字节 → `F40310003C9445`）
  - **响应：`F403 + len(2hex) + payload(len*2hex) + CRC(4hex)`**
    ⚠ 响应**不带 addr 回显**，第 4-5 字符是数据长度；完整帧长度 = `10 + len*2` 字符。
    （05-byd-bms.md 里写的 "F403+addr+payload" 是错的，joytech 实测代码
    以 `slice(4,6)` 为长度、`slice(6,-4)` 为 payload。）
  - CRC = Modbus CRC16（0xA001 / 0xFFFF），小端序传输（低字节在前）。
- 批量读：`0x1000` 起 124 字节，分块首选 60B（响应 130 字符，MTU 247 单包可容），
  连续失败自动降级 `60 → 32 → 20 → 12 → 4`（对齐 joytech 的降级表）；
  单块 3s 超时重试 1 次，再失败整轮作废，下一 tick 重来。
- **快/慢双速轮询**（`interval(400)` = 2.5Hz，下限 100）：
  - 快轮询只读 **0x1000 起 60 字节**（flags/时间戳/电压/电流/温度/压差/SoC/SoH/容量），
    一次请求一次响应；快轮超时 = `interval+200ms`（下限 400、上限 3s），**不重试**
    （丢一包直接作废，别连拖两轮）。
  - 每第 10 轮插一次 **124 字节全量轮**，补齐电芯电压/均衡位图/温度探针/循环次数
    （这些字段刷太快没意义）；全量轮超时 3s、重试 1 次。400ms 间隔时全量轮约 4s 一次。
  - 快轮只覆盖部分字段，解析时**保留**上一全量轮的电芯/探针/均衡数据不被清空。
  - 轮询按"本轮起始时刻 + interval"对齐，轮询耗时不吃掉间隔，节奏是等周期。
- 广播 manufacturer data 免连接可解析：序列号 ASCII + LE16 电压(×0.01V)
  + LE16 电量(×0.1%)——做"未连接时降级显示"（`adv` 事件 / `info().adv_voltage`）。
  解析按**尾部 4 字节**定位电压/电量，开头的 2 字节 Company ID（BLE 规范要求，
  NimBLE 的 `mfg_data` 会带上）自动跳过。

## 3. 寄存器映射（0x1000 + 偏移，以 joytech 实测代码为准）

| 偏移 | 类型 | 字段 | 缩放/单位 |
|------|------|------|------|
| 0..15 | u8×16 | 状态字节区（0-3 控制 / 4-7 保护 / 8 故障 / 9-11 告警 / 12-15 状态） | 位图 |
| 12 | u8 | bit0=放电 MOS 开，bit1=充电 MOS 开 | — |
| 16 | LE32 | 时间戳 | unix 秒 |
| 20 | LE16 | **总电压** | ×0.01 V |
| 24 | LE16 有符号 | 平均电流（充放电判定 ±0.05A 死区） | ×0.01 A |
| 26 | LE16 有符号 | **电流**（充电为正） | ×0.01 A |
| 28 | LE16 有符号 | 电芯温度 | ×0.1 ℃ |
| 30 | LE16 有符号 | 环境温度 | ×0.1 ℃ |
| 32 | LE16 有符号 | MOS 温度 | ×0.1 ℃ |
| 40 | LE16 | 压差（BMS 自算） | mV |
| 48 | LE16 | SoC（为 0 时用容量比兜底） | ×0.1 % |
| 50 | LE16 | SoH | ×0.1 % |
| 52 | LE32 | 剩余容量 | ×0.001 Ah |
| 56 | LE32 | 满充容量 | ×0.001 Ah |
| 60 | LE16 | 循环次数 | ×1 |
| 63 | u8 | **电芯串数** | ×1 |
| 64 | LE32 | 均衡位图（bit n = 第 n 串均衡中） | — |
| 68 起 | LE16×N | 电芯电压 | mV |
| 116/118/120/122 | LE16 有符号 | 4 路温度探针（\|t\|≥100℃ 剔除；第 3/4 路为 0 视作未接） | ×0.1 ℃ |

温度 min/max 取：电芯(28) / 环境(30) / MOS(32) + 有效探针 的全域最值。
功率 = 总电压 × 电流（带符号）。

> 相比 05-byd-bms.md 的推测：电压在 off 20 而非 22；电流字段**已定位**（off 26），
> 不再需要差分法；串数直接读 off 63，不再启发式探测；容量是 LE32 而非 LE16。

## 4. Lua API

| API | 说明 |
|-----|------|
| `bydble.start([name])` | 连接；`name` 缺省时自动连接 FD 前缀的第一台电池 |
| `bydble.scan([timeout])` | 仅扫描 FD 前缀电池，结果经 `scan` 事件上报 |
| `bydble.stop_scan()` | 停止扫描 |
| `bydble.connect(name, [mac])` | 定点连接 |
| `bydble.stop()` | 断开并释放 BLE 传输层所有权 |
| `bydble.connected()` | 链路是否就绪 |
| `bydble.peer()` / `bydble.target()` | 对端 MAC / 目标广播名 |
| `bydble.interval([ms])` | 设置/获取轮询间隔（默认 3000ms；下限 100、上限 60000，`400` = 2.5Hz） |
| `bydble.info()` | 全量快照 table，见示例注释 |
| `bydble.raw(addr, len)` | 自定义寄存器读（异步，`read`/`read_timeout` 事件返回） |
| `bydble.on(event, func)` | 注册事件回调 |

事件：`found(name)`、`scan(name, rssi, mac)`、`scan_done()`、
`connected(mtu)`、`disconnected(reason)`、`adv(voltage_v, soc_pct)`、
`data()`、`ready()`、`read(addr, payload)`、`read_timeout(addr)`。
同时以 `BYDBLE_*` 事件名经 `sys_pub` 广播（兼容 sys 框架订阅）。

示例脚本见 `demo/bydble_demo.lua`。

## 5. 实现细节（对齐 nbdash 风格）

- worker 任务（10ms tick）：延迟扫描补启、自动重连退避 2s→12s、
  连接后驱动 `byd_bms_tick()`（发帧/超时重试/收齐解析都在协议核内完成）。
  10ms 粒度让 400ms（2.5Hz）轮询的调度抖动 < 3%。
- notify 重组：只收 hex 字符，帧长度由响应自带的 len 字节决定（`10+len*2`），
  支持一包 notify 多帧与跨包分片，CRC 不符自动 resync。
- 分块降级：连续 2 轮作废自动切小分块（60→32→20→12→4），成功后保持当前档位。
- 并发：协议核与 Lua 库各持一把 FreeRTOS 互斥锁；`on_snapshot`/`on_raw`
  回调一律在锁外投递（原始读结果先暂存，解锁后再回调）。
- 配置：`include/luat_conf_bsp.h` 中 `#define LUAT_USE_BYDBLE 1`
  （且依赖 `CONFIG_BT_ENABLED` / `LUAT_USE_NIMBLE`）。
- 与 nbdash 共用 `nb_ble.c`：建链后会请求 60~100ms 长连接间隔并钳制外设过短的
  连接参数请求，降低 BLE 空口占空，利于 WiFi 共存（对 BYDBLE 的 3s 轮询无影响）。

## 6. 验证清单

1. nRF Connect 扫描：确认 `FD` 前缀设备名 + manufacturer data 格式；
2. 连接后写 `F40310003C9445`，notify 应回 130 字符 hex（`F403`+`3C`+120+CRC），
   末 4 位 CRC 自校验；
3. 静置/骑行/充电各观察一轮：核对电流方向（充电为正）、功率、
   off 40 压差与电芯 max-min 一致性；
4. `bydble.raw()` 仍可用于逆向写命令（F4xx）与保护位等扩展；
5. 编译：按惯例由用户手动执行 `idf.py build`。

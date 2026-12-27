# nbdash 库 — 九号车机蓝牙配对与车辆信息读取（Lua 应用层文档）

`nbdash` 将 ESP32-NBDASH 的 Ninebot 车机 BLE 协议完整封装为 LuatOS Lua 库：
自动扫描/连接车机的 NUS 服务、完成 0x5B 预通信 → 0x5C 配对 → 0x5D 认证握手，
并内置 worker 任务周期轮询车速、电量、电压、胎压等遥测寄存器。
Lua 代码只面对「发起连接 → 收事件 → 读 info」三个动作，无需了解加密协议细节。

> **重要约束**
> 1. 本库自建 NimBLE 主机（Central 模式），**与 `nimble` 库互斥**，同一脚本不要同时使用。
> 2. 所有事件回调在 Lua 主任务上下文执行，回调里可以安全调用任何 Lua API，但**不要长时间阻塞**（会拖慢其他事件派发）。
> 3. 事件派发依赖 msgbus；若你的脚本框架提供 `sys.subscribe`，本库事件也会同时通过 `sys_pub("NBDASH_xxx", ...)` 广播一份。

---

## 目录

1. [前置条件](#1-前置条件)
2. [核心概念](#2-核心概念)
3. [快速开始](#3-快速开始)
4. [API 参考](#4-api-参考)
5. [事件参考](#5-事件参考)
6. [会话状态机](#6-会话状态机)
7. [遥测数据字段参考](#7-遥测数据字段参考)
8. [凭证管理与持久化](#8-凭证管理与持久化)
9. [完整应用示例](#9-完整应用示例)
10. [原始寄存器访问](#10-原始寄存器访问)
11. [常见问题与排错](#11-常见问题与排错)
12. [注意事项与限制](#12-注意事项与限制)
13. [附：组件构成与构建接入](#13-附组件构成与构建接入)

---

## 1. 前置条件

- 固件已包含 nbdash 组件（`include/luat_conf_bsp.h` 中 `LUAT_USE_NBDASH` 已定义，
  且 sdkconfig 开启了 `CONFIG_BT_ENABLED` + `CONFIG_BT_NIMBLE_ENABLED`）。
  **固件编译请由用户手动执行。**
- 脚本框架建议带 `sys`（sys.taskInit/sys.wait/sys.subscribe），非必须。
- 车机为九号（Ninebot）智能电动车，支持 BLE 配对（广播名为 14 位左右的大写字母+数字，
  如 `3UDBH2625J2816`；广播数据一般含 Nordic UART Service UUID `6E400001-...`）。

## 2. 核心概念

| 概念 | 说明 |
| --- | --- |
| **广播名（ble_name）** | 车机 BLE 广播名，例如 `N2GZ1234ABCD5678`。它是 0x5B 握手密钥派生的材料，**配对后不可更改**，必须持久化保存。 |
| **32 字节密钥（key）** | 配对时通过 0x5C 命令写入车机的新密钥，`pair_done` 事件返回原始 32 字节串。认证（0x5D）时用它派生会话密钥。 |
| **SN** | 车辆序列号原始字节，0x5B 握手时车机下发并自动更新，认证时随 0x5D 上送。 |
| **凭证（cred）** | 广播名 + 密钥 + SN 的合称。日常连接（非配对）必须先 `nbdash.cred(name, key)` 设置。 |
| **仅扫描（scan）** | `nbdash.scan()` 只发现并上报候选车机（名字/RSSI/MAC），**不自动连接**；用户（Lua/UI）选定后再 `nbdash.connect(name, mac)` 定点连接。 |
| **遥测快照** | worker 任务在会话就绪后按轮询间隔（默认 200ms，可用 `nbdash.interval()` 调整）读取各寄存器，解码后缓存在组件内；`nbdash.info()` / `nbdash.get()` 读的是这份快照。 |

## 3. 快速开始

**推荐流程（对齐原版 App）：扫描 → 用户选定 → 连接 → 配对 → 读数。**

### 3.1 场景 A：首次配对（车辆未与任何设备配对）

```lua
-- 步骤1: 仅扫描, 结果经 scan 事件上报
nbdash.on("scan", function(name, rssi, mac)
    log.info("nbdash", string.format("发现 %s rssi=%d", name, rssi),
             mac and mac:toHex() or "")
    -- 在此把候选加入 UI 列表(如 lvgl list)供用户选择
end)
nbdash.on("scan_done", function()
    log.info("nbdash", "扫描结束")
end)
nbdash.scan(15000)

-- 步骤2: 用户从列表中选定某台车后调用 connect(名字 + MAC)
-- （下面的 demo 假设 selectedName / selectedMac 来自用户选择）
-- nbdash.connect(selectedName, selectedMac)

-- 步骤3: 连接成功后发起配对
nbdash.on("connected", function(mtu)
    log.info("nbdash", "已连接 MTU=" .. mtu)
    nbdash.pair()   -- 组件内部有防重入保护, 重复触发是空操作
end)

nbdash.on("pair_ready", function()
    log.info("nbdash", "请在 60 秒内短按车上的 P 键")
end)

-- 步骤4: 配对完成, 持久化凭证, 之后进入读取流程
nbdash.on("pair_done", function(key)
    log.info("nbdash", "配对成功")
    fskv.init()
    fskv.set("nb_name", nbdash.target())   -- 广播名, 绝不能丢
    fskv.set("nb_key", key)                -- 32 字节密钥
    fskv.set("nb_mac", nbdash.peer())      -- 可选, 下次免扫描直连
end)

nbdash.on("pair_fail", function(reason)
    log.warn("nbdash", "配对失败:", reason)
end)
```

流程：`scan` 上报候选 → 用户选定 `connect(name, mac)`（**只连选中的车**，
其它设备一律不再匹配）→ `connected` → `pair()`（断链 1.5s 后定点重连，
重发带配对意图的 0x5B）→ 车机就绪 → `pair_ready` → **按 P 键** →
`pair_done`（拿到密钥）。

> `connect()` 会自动把广播名同步到凭证（0x5B 的 KDF 材料），
> 因此**首次配对（本地无任何凭证）不需要先调用 `cred()`**。

### 3.2 场景 B：日常读取车辆信息（已完成配对）

```lua
local name = fskv.get("nb_name")
local key  = fskv.get("nb_key")
if not name or not key then error("尚未配对, 先执行场景 A") end

nbdash.cred(name, key)          -- 设置凭证（必须在 connect 之前或断连状态下设置）
nbdash.connect(name)            -- 定点扫描; 若存了 MAC: nbdash.connect(name, fskv.get("nb_mac"))

nbdash.on("ready", function()
    log.info("nbdash", "认证通过, 开始轮询车辆数据")
end)

sys.taskInit(function()
    while 1 do
        local info = nbdash.info()
        if info then
            log.info("nbdash", json.encode(info))
            -- {"speed":0,"battery":80,"voltage":58.32,"range":45.2,...}
        end
        sys.wait(500)
    end
end)
```

认证通过后 worker 自动轮询，Lua 只需定时读 `nbdash.info()`。

## 4. API 参考

### nbdash.scan(timeout)

**仅扫描**：发现候选车机即触发 `scan` 事件（名字/RSSI/MAC），**不自动连接**；
每个地址一次扫描会话内只上报一次。首次调用会完成 NimBLE 协议栈初始化并创建 worker 任务。

| 参数 | 类型 | 说明 |
| --- | --- | --- |
| `timeout` | integer, 可选 | 扫描时长 ms，默认 10000；0 = 一直扫到 `nbdash.stop_scan()` |

- 返回：`boolean 是否受理`，`integer 启动码`（1=已启动或已受理，0=已在扫描中）。
- 首次开机时 NimBLE 协议栈是异步就绪的；若此刻尚不能启动（协议栈未 ready 或
  旧链路未释放），组件会挂起扫描并由 worker 在 300ms 内自动补启，**不会**向 Lua 报失败。
- 扫描自然超时触发 `scan_done` 事件；`nbdash.stop_scan()` 手动停止不触发。
- 扫描期间 worker 的常规自动重连暂停；调用 `scan()` 会先断开当前链路。
- 自动重连时的普通扫描单次限时 5s（`CONFIG_NB_RECON_SCAN_MS`），超时后停扫并按退避
  再试，避免车机不在范围内时 BLE 持续扫描拖慢同射频的 WiFi。

### nbdash.stop_scan()

手动停止仅扫描（不触发 `scan_done`）。返回 nil。

### nbdash.connect(name, mac)

**连接到选定的车机**（扫描列表选中后调用）。停止扫描并固定目标：
后续只匹配该广播名或 MAC（**不会**再连接其它设备）。

| 参数 | 类型 | 说明 |
| --- | --- | --- |
| `name` | string, 必填 | 车机广播名（扫描结果中的名字，同时是配对密钥派生材料） |
| `mac` | string(6字节), 可选 | 车机 BLE MAC；配合名字用于精确匹配 |

- 返回：`boolean 是否已受理`，`integer 启动码`（同 start）。
- **自动同步凭证广播名**：`connect()` 会把 `name` 写入凭证（0x5B 的 KDF 材料）。
  首次配对时本地没有凭证也能直接连接并 `pair()`，无需事先 `cred()`。
- **连接策略（自动处理地址类型）**：
  1. 若本开机周期扫描到过该 MAC（已记住其真实地址类型）→ 直接免扫描直连；
  2. 否则 → 定点扫描，广播名或 MAC 任一命中即连接（部分车机广播包不总带名字，
     MAC 兜底保证能连上）；
  3. 直连失败（车机暂不可连/地址变化）→ 自动退回定点扫描，无需干预。
- 连接由 worker 任务自动维持：掉线后按 **2s→3s→…→12s** 退避自动重连；
  连续 5 次会话失败会**熔断**停止重连（见 11. FAQ）。
- 会话失败时会主动断开链路再重连（对齐原版 App），因此不会出现
  “链路还连着但会话已死、永不重连”的僵持状态。
- 再次调用可重新启动（熔断后恢复也用本函数），并重置熔断计数与退避。

### nbdash.interval(ms)

设置 / 获取遥测轮询间隔。**默认 200ms（5Hz）**，对车速/功率仪表显示足够；
原 40ms（25 请求/秒）在单射频 ESP32 上与 WiFi 共存时会把 WiFi 挤到连不上/极慢。

| 参数 | 类型 | 说明 |
| --- | --- | --- |
| `ms` | integer, 可选 | 轮询间隔 ms，下限 20、上限 60000；不传则仅查询 |

- 返回：`integer` 当前设定的间隔 ms。
- **WiFi 共存让路**：当 WiFi STA 正在扫描/连接/重连（`wlan.scan()`、`wlan.connect()`、
  掉线重连期间）时，实际轮询间隔会自动放慢到至少 `CONFIG_NB_WIFI_BUSY_POLL_MS`
  （默认 600ms），WiFi 连上后自动恢复为设定值；可通过 `nbdash.interval()` 再调大。
- 另：建链后组件会主动请求 BLE 连接参数 60~100ms 间隔（`NB_CONN_ITVL_MIN/MAX`），
  并钳制外设请求的更短间隔，降低连接事件密度以给 WiFi 留出射频时隙。

```lua
nbdash.interval(200)   -- 5Hz（默认）
nbdash.interval(1000)  -- WiFi 下方优先时降到 1Hz
local ms = nbdash.interval()
```

### nbdash.start(name, mac)

兼容入口（旧流程）：`name` 省略时按启发式规则自动发现并连接第一台匹配设备；
`name` 给出时等同 `nbdash.connect(name, mac)`。**新代码建议用 scan + connect 组合。**

### nbdash.stop()

断开链路并停止 worker 的自动重连/扫描。熔断计数、退避间隔、配对标志全部复位。返回 nil。

### nbdash.cred(name, key, sn)

设置/获取车机凭证。**不带参数调用返回当前凭证 table**。

| 参数 | 类型 | 说明 |
| --- | --- | --- |
| `name` | string | 配对时的广播名（≤32 字节），密钥派生材料 |
| `key` | string, 可选 | 32 字节密钥（`pair_done` 返回的原始字节串） |
| `sn` | string, 可选 | SN 原始字节（一般无需手动设置，握手时车机会下发） |

- 返回：`table {name=..., key=..., sn=...}`（key/sn 为原始字节串，可能含 \0）。
- 建议在 `connect()` 之前设置；运行中修改会在下一次握手生效。
- 凭证只保存在内存中，**持久化由 Lua 层负责**（推荐 fskv）。

### nbdash.pair() / nbdash.pair_abort()

- `pair()`：发起配对。**要求当前已连接**。内部流程：置配对标志 → 主动断链 →
  1.5s 后**定点重连原车**并重发带配对意图的 0x5B → 0x5C 流程。
  - 配对期间**禁用常规自动重连**，只允许受控恢复（对齐原版 App）：
    0x5B/等待车机就绪阶段意外断链，最多自动重连 2 次；
    等待 P 键/验证阶段断链直接 `pair_fail`。
  - 配对进行中重复调用是**空操作并返回 false**（防重入，避免断链循环）。
  - 返回 `boolean`。
- **配对成功后组件会主动断链**，1.5s 后用新密钥重新走 0x5B/0x5D 认证（与原版 App
  一致）。这一步是必须的：让车机结束配对会话并把新密钥落盘；若直接在配对会话上
  继续读数，下次开机 0x5D 会因车机侧密钥未持久化而被静默丢弃（表现为「握手超时」）。
  因此 `pair_done` 之后会短暂断开再上线，随后触发 `ready`。
- 本地**没有密钥**时，车机 `0x5B` 回包无论是「未配对」还是「已被配对」，
  组件都**不会报错**，而是保持链路并停在「等待发起配对」，由 Lua 调 `pair()` 进入 P 键流程。
- `pair_abort()`：中止配对流程；若会话已 READY 则保持链路继续读数，否则断链重连恢复。

> ⚠️ `connected` 事件**每次重连都会触发**。在 `on("connected")` 中调用 `pair()` 是安全的（组件有防重入），
> 但建议只在「确需配对」时调用，例如首次使用、或本地没有保存密钥时。

### nbdash.info()

读取全部遥测数据快照。返回 `table`，只包含**已成功收到过**的字段；组件从未启动或尚未收到任何数据时返回 nil。

| 键 | 类型 | 说明 |
| --- | --- | --- |
| `speed` | number | 车速 km/h |
| `power` | number | 功率 W，负数 = 动能回收 |
| `battery` | integer | 电量 % |
| `voltage` | number | 电压 V |
| `locked` | boolean | 是否锁车（仪表状态 bit1） |
| `powered_on` | boolean | VCU 主电源是否开启 |
| `range` | number | 剩余续航 km（优先用寄存器 0x25，其次 0xAF 预估值） |
| `trip` | number | 单次里程 km |
| `trip_time` | integer | 运行时长 s |
| `gear` | integer | 档位 |
| `tp_front` / `tp_rear` | number | 前/后胎压 bar |
| `tt_front` / `tt_rear` | number | 前/后胎温 ℃ |

快照带互斥锁保护，可在任意 Lua 上下文安全读取。

### nbdash.get(field)

读取单个遥测字段。`field` 用 `nbdash.FIELD_*` 常量（见第 7 节）。
返回该字段的值（类型见 `info()` 表），无有效数据时返回 nil。

```lua
local speed = nbdash.get(nbdash.FIELD_SPEED)
local tire  = nbdash.get(nbdash.FIELD_TIRE)
-- tire = {tp_front=2.4, tp_rear=2.3, tt_front=18, tt_rear=17}
```

### nbdash.on(event, func)

注册事件回调（见第 5 节）。同一事件重复注册会覆盖旧回调。
同时若全局存在 `sys_pub`，事件还会以 `sys_pub("NBDASH_XXX", ...)` 形式广播（兼容 sys.subscribe）。

### 状态查询类

| 函数 | 返回 | 说明 |
| --- | --- | --- |
| `nbdash.connected()` | boolean | BLE 链路是否就绪（CCCD 已订阅） |
| `nbdash.state()` | integer | 会话状态码，见第 6 节 `STATE_*` |
| `nbdash.mtu()` | integer | 当前协商 MTU（未连接为 23） |
| `nbdash.peer()` | string 或 nil | 车机 BLE MAC（6 字节原始串），从未连上过返回 nil |
| `nbdash.target()` | string 或 nil | 当前目标广播名；自动发现模式下为发现到的名字 |

### nbdash.raw_read(board, reg, len)

发起一次原始寄存器读取（异步）。结果经 `read` / `read_timeout` 事件返回。
要求会话已 READY；同一时刻只允许一个未完成的 raw_read（轮询占用的请求不算）。
返回 `boolean 是否成功发出`。详见第 10 节。

## 5. 事件参考

所有事件用 `nbdash.on(事件名, 回调)` 注册。下表给出触发时机、参数与注意点：

| 事件 | 参数 | 触发时机 | 注意 |
| --- | --- | --- | --- |
| `scan` | `name, rssi, mac` | `nbdash.scan()` 发现候选车机 | name 可能为空串（仅广播 NUS 的设备）；mac 为 6 字节原始串，选中后传给 `connect()`；每设备一次扫描会话只上报一次 |
| `scan_done` | 无 | 仅扫描自然超时结束 | `stop_scan()` 手动停止不触发 |
| `found` | `name` | `start()` 兼容入口的自动发现连接流程发现候选 | scan + connect 新流程不触发本事件 |
| `connected` | `mtu` | 链路就绪（服务发现 + CCCD 订阅完成），**每次重连都会触发** | 在此调用 `pair()` 是安全的（有防重入）；日常读取场景不要在此做重活 |
| `disconnected` | `reason` | 链路断开 | 非 pairing 状态下 worker 自动重连（带退避）；reason 为 BLE 断开码（0x08=连接超时，0x13=远端主动断开，0x16=本端终止 等） |
| `state` | `state, msg` | 会话状态变化 | state 见 `STATE_*` 常量；msg 为可读描述。建议仅调试时注册 |
| `ready` | 无 | 0x5D 认证通过，进入只读会话 | 此后轮询自动开始；也可在此发起 `raw_read` |
| `fail` | `reason` | 会话失败（握手超时、校验失败、车辆未配对等） | 组件会**主动断链**并按退避重连重试（与原版 App 一致）；**连续 5 次 fail 会熔断**停止自动重连，重新 `connect()` 即可恢复 |
| `pair_ready` | 无 | 配对：车机已就绪 | 提示用户**在 60 秒内短按 P 键** |
| `pair_done` | `key` | 配对成功 | key 为 32 字节新密钥，**必须持久化**（fskv）；此后组件已自动更新内存凭证 |
| `pair_fail` | `reason` | 配对失败 | 常见：`等待 P 键超时`、`校验失败（勿提前按 P）`、`等待按P键期间链路断开`、`链路反复断开，配对中止` |
| `read` | `board, reg, payload` | `raw_read` 的回包 | payload 为原始字节串；轮询数据不触发本事件（进入快照） |
| `read_timeout` | `board, reg` | `raw_read` 超时（450ms 无回包） | — |

事件同时以 `sys_pub` 广播，事件名映射：`scan→NBDASH_SCAN`、`scan_done→NBDASH_SCAN_DONE`、
`found→NBDASH_FOUND`、`connected→NBDASH_CONNECTED`、
`disconnected→NBDASH_DISCONNECTED`、`state→NBDASH_STATE`、`ready→NBDASH_READY`、`fail→NBDASH_FAIL`、
`pair_ready→NBDASH_PAIR_READY`、`pair_done→NBDASH_PAIR_DONE`、`pair_fail→NBDASH_PAIR_FAIL`、
`read→NBDASH_READ`、`read_timeout→NBDASH_READ_TIMEOUT`。

## 6. 会话状态机

```
        nbdash.connect()/start() / 自动重连
                          │  BLE 连接就绪
                          ▼
   ┌─────────────── STATE_PRECOMM ────────────────┐
   │  发送 0x5B 预通信(密钥由广播名派生)              │
   └──────┬──────────────────────────┬─────────────┘
          │ 0x5B 回包 idx!=0          │ 0x5B 回包 idx==0 且配对模式
          ▼ (已配对车辆)              ▼ (未配对车辆/配对流程)
   ┌─────────────── STATE_AUTH ────────   STATE_PAIR_WAIT_READY
   │ 发送 0x5D(SN), 等认证结果            │ 发送 0x5C(新密钥), 每秒重发
   │                                     ▼ 车机就绪(0x5C idx=0)
   │                              STATE_PAIR_WAIT_KEY
   │                              │ 等待按 P 键(60s)
   │                              ▼ 收到 P 键确认(0x5C idx=1)
   │                              STATE_PAIR_VERIFY
   │                              │ 用新密钥发 0x5D 验证
   │                              ▼ 验证通过
   │                              ┌────────────┐
   └──────► STATE_READY ◄────────┘  pair_done 事件
            │ 按轮询间隔读取遥测寄存器(默认200ms, WiFi忙时≥600ms)
            ▼ 读取结果写入快照 → nbdash.info()
```

状态常量：

| 常量 | 值 | 含义 |
| --- | --- | --- |
| `STATE_IDLE` | 0 | 空闲/未连接 |
| `STATE_PRECOMM` | 1 | 已发 0x5B，等待响应（超时 2.5s） |
| `STATE_AUTH` | 2 | 已发 0x5D，等待认证结果（超时 2.5s） |
| `STATE_READY` | 3 | 认证通过，可读寄存器 |
| `STATE_PAIR_WAIT_READY` | 4 | 配对：已发 0x5C，等待车机就绪（重发周期 1.5s，总超时 20s） |
| `STATE_PAIR_WAIT_KEY` | 5 | 配对：等待按 P 键（重发周期 2s，总超时 60s） |
| `STATE_PAIR_VERIFY` | 6 | 配对：新密钥验证中（超时 3s） |

超时/校验失败 → `fail` 或 `pair_fail` 事件 → 状态回到 IDLE，等待重连重试。

## 7. 遥测数据字段参考

`FIELD_*` 常量、对应板地址与寄存器。轮询按仪表需求**分层调度**（不是轮转）：

| 层级 | 字段 | 间隔 | 说明 |
| --- | --- | --- | --- |
| 最快 | 车速、功率 | 0（受全局轮询间隔门控，默认 200ms） | 两者交替，间隔由 `nbdash.interval()` 控制 |
| 1Hz | 电压、档位 | 1s | 电压未锁定时会依次探测备用寄存器 |
| 10s | 电量、剩余续航(0x25)、单次旅程时间、单次距离、锁车状态 | 10s | |
| 兜底 | 预估续航(0xAF) | 30s | 仅当 0x25 无数据时使用 |
| 不轮询 | 极速、均速、胎压胎温、主电源(VCU 0x03)、氮气 | — | 需要时用 `raw_read` |

每 3 次高频插 1 次**到期**的低频（低频不到期就继续读高频）；失败冷却中的字段自动跳过。

| 常量 | 板 | 寄存器 | 解码 | 新鲜度窗口 |
| --- | --- | --- | --- | --- |
| `FIELD_SPEED` | DIS(0x01) | 0x26 | le16 × 0.1 → km/h | 6s |
| `FIELD_POWER` | DIS | 0xBD | le16 有符号 → W | 3s |
| `FIELD_BATTERY` | DIS | 0xB5 | 字节0 → % | 15s |
| `FIELD_VOLTAGE` | DIS | 0x33 | le16 × 0.01 → V；读不到时自动依次尝试 0x07/0x06/0x05:0x1A、0x01:0xB1，成功后锁定 | 15s |
| `FIELD_DIS_STATUS` | DIS | 0xB2 | bit1 → locked | 15s |
| `FIELD_RANGE_REMAIN` | DIS | 0x25 | le16 × 0.1 → km | 15s |
| `FIELD_RANGE_EST` | DIS | 0xAF | 预估续航（仅当 0x25 无数据时使用） | 15s |
| `FIELD_TRIP_DIST` | DIS | 0xB9 | le16 × 0.1 → km | 15s |
| `FIELD_TRIP_TIME` | DIS | 0xBA | le16 → s | 15s |
| `FIELD_TRIP_MAX` | DIS | 0x24 | 本次极速（只校验有效性；**不参与自动轮询**，需要时用 `raw_read`） | 15s |
| `FIELD_TRIP_AVG` | DIS | 0x27 | 本次均速（只校验有效性；**不参与自动轮询**，需要时用 `raw_read`） | 15s |
| `FIELD_TIRE` | BLE(0x04) | 0x8A | 胎压 bar / 胎温 ℃（**不参与自动轮询**，需要时用 `raw_read`） | 75s |
| `FIELD_GEAR` | DIS | 0x09 | 字节0 → 档位 | 15s |
| `FIELD_MAIN_POWER` | VCU(0x09) | 0x03 | le16 != 0 → powered_on（**不参与自动轮询**） | 15s |
| `FIELD_NOS` | DIS | 0x5E | 氮气（**不参与自动轮询**） | 6s |

板地址常量：`BOARD_DIS = 0x01`（仪表）、`BOARD_BLE = 0x04`（BLE 板，胎压在它名下）、`BOARD_VCU = 0x09`。

解码前组件做合理性校验（如电压 25~115V、电量 ≤100%），异常数据直接丢弃不进快照。
某字段连续读取失败会进入 **15s→30s→…→300s** 的指数冷却，避免不支持的寄存器
每轮都占用 450ms 超时拖慢车速刷新；断链后冷却与快照一并清零。

## 8. 凭证管理与持久化

**凭证是配对的全部记忆，丢失只能重新配对。** 推荐用 fskv 持久化三件套：

```lua
-- 配对成功时保存
fskv.set("nb_name", nbdash.target())  -- 广播名
fskv.set("nb_key",  key)              -- pair_done 的 32 字节密钥
fskv.set("nb_mac",  nbdash.peer())    -- 可选

-- 下次启动读取
local name = fskv.get("nb_name")
local key  = fskv.get("nb_key")
local mac  = fskv.get("nb_mac")
```

要点：

1. **广播名绝不能手改**。配对后车机广播名不变；若改动会导致 0x5B 校验失败
   （事件 `fail`，reason 含「广播名不匹配」）。
2. **key 是原始 32 字节串**（含不可见字符），直接 `fskv.set`/`get` 整串存取，
   不要 `toHex()` 后截断再存。
3. SN 由握手自动维护，一般无需保存；如需离线复现可存 `nbdash.cred().sn`。
4. 更换手机/重装后重新配对：车机会分配**新密钥**，`pair_done` 返回后覆盖旧 key 即可。
   若车机已被其它设备配对，`pair_fail("车辆已配对，无需重新配对")`——需要先在原设备解绑或车机复位。

## 9. 完整应用示例

以下是核心流程脚本（完整带按键/错误页 UI 的版本见 `demo/nbdash_demo.lua` 与
测试工程 `D:\Workspace\ESP32-NBDASH\luadb\main.lua`），覆盖
「扫描列表 → 用户选择 → 配对 → 持久化 → 日常连接 → 自动恢复 → 定时读取」：

```lua
fskv.init()

----------------------------------------------------------
-- 1. 事件注册
----------------------------------------------------------
nbdash.on("scan", function(name, rssi, mac)
    -- 加入 UI 列表; 这里用 log 代替
    log.info("nbdash", string.format("发现 %s rssi=%d", name, rssi))
end)
nbdash.on("scan_done", function()
    log.info("nbdash", "扫描结束, 等待用户选择")
end)

nbdash.on("connected", function(mtu)
    log.info("nbdash", "链路就绪 MTU=" .. mtu)
    -- 仅当本地没有密钥时才发起配对; 已配对设备不要在这里配对
    if not fskv.get("nb_key") then
        nbdash.pair()
    end
end)

nbdash.on("disconnected", function(reason)
    log.warn("nbdash", "链路断开 " .. string.format("0x%02X", reason),
             "将自动重连")
end)

nbdash.on("ready", function()
    log.info("nbdash", "认证通过, 开始读取车辆信息")
end)

nbdash.on("fail", function(reason)
    log.warn("nbdash", "会话失败", reason)
    -- 连续 5 次失败组件会熔断停止重连; 可在此决定是否重启:
    -- if not nbdash.connected() then nbdash.connect(fskv.get("nb_name")) end
end)

nbdash.on("pair_ready", function()
    log.info("nbdash", ">>> 请在 60 秒内短按车上的 P 键 <<<")
end)

nbdash.on("pair_done", function(key)
    log.info("nbdash", "配对成功, 保存凭证")
    fskv.set("nb_name", nbdash.target())
    fskv.set("nb_key", key)
    fskv.set("nb_mac", nbdash.peer())
end)

nbdash.on("pair_fail", function(reason)
    log.error("nbdash", "配对失败:", reason)
end)

----------------------------------------------------------
-- 2. 启动: 有凭证直接定点连接, 无凭证先扫描
----------------------------------------------------------
local name = fskv.get("nb_name")
local key  = fskv.get("nb_key")
local mac  = fskv.get("nb_mac")

if name and key then
    nbdash.cred(name, key)
    nbdash.connect(name, mac)       -- mac 可能为 nil, 兼容
    log.info("nbdash", "日常模式: 定点连接", name)
else
    nbdash.scan(15000)
    log.info("nbdash", "首次使用: 扫描并选择车辆配对")
end

----------------------------------------------------------
-- 3. 用户选择回调(示例: 从你的 UI 列表调用)
----------------------------------------------------------
function selectVehicle(selectedName, selectedMac)
    if selectedName and selectedName ~= "" then
        nbdash.connect(selectedName, selectedMac)
    end
end

----------------------------------------------------------
-- 4. 周期读取车辆信息
----------------------------------------------------------
sys.taskInit(function()
    while 1 do
        if nbdash.connected() and nbdash.state() == nbdash.STATE_READY then
            local info = nbdash.info()
            if info then
                log.info("车辆",
                    ("车速 %.1fkm/h 电量 %d%% 电压 %.2fV 续航 %.1fkm 里程 %.1fkm %s"):
                    format(info.speed or 0, info.battery or -1,
                           info.voltage or 0, info.range or 0,
                           info.trip or 0,
                           info.locked and "[已锁车]" or "[解锁]"))
            end
        end
        sys.wait(1000)
    end
end)
```

## 10. 原始寄存器访问

协议层的通用寄存器读命令（0x01）已暴露为 `nbdash.raw_read(board, reg, len)`，
适合访问上表之外的寄存器（自行查阅 Ninebot 协议资料确认地址与含义）：

```lua
nbdash.on("read", function(board, reg, payload)
    log.info("nbdash", string.format("board=%02X reg=%02X len=%d",
             board, reg, #payload), payload:toHex())
end)
nbdash.on("read_timeout", function(board, reg)
    log.warn("nbdash", string.format("读超时 board=%02X reg=%02X", board, reg))
end)

-- 必须 READY 后再发起
nbdash.on("ready", function()
    sys.taskInit(function()
        sys.wait(200)
        nbdash.raw_read(nbdash.BOARD_DIS, 0x26, 2)   -- 示例: 车速原始寄存器
    end)
end)
```

注意：

- `raw_read` 有独立的用户挂起标志，同一时刻只能有一个未完成的 `raw_read`；
- 内置轮询已经覆盖第 7 节字段，重复读同一寄存器没有必要；
- payload 为原始字节（未解码），解码方式参考第 7 节「解码」列。

## 11. 常见问题与排错

### Q1：扫描 → 连接 → 配对 → 又开始扫描 → 重新配对，死循环？

**历史 bug（已修复）**：旧版配对期间 worker 无限自动重连 + 自动发现会连到任意
"像九号"的设备，导致反复扫描、跳连、重启配对。

当前版本（对齐原版 App 的策略）：

1. **用户选定后才连接**：`connect(name, mac)` 固定目标，只连选中的车；
2. **配对期间禁用常规自动重连**：仅早期阶段（0x5B / 等待车机就绪）允许
   ≤2 次受控定点重连；等待 P 键 / 验证阶段断链立即 `pair_fail`；
3. **防重入**：配对进行中重复 `pair()` 直接返回 false；
4. **重连退避**：非配对状态掉线后 2s→3s→…→12s 再重连；
5. **熔断**：连续 5 次 `fail` 自动停止重连，直到再次调用 `connect()`。

若仍出现循环，检查脚本：
- 不要在 `on("fail")` 里立刻 `stop()+connect()`（交给组件自动重试）；
- 只在需要时配对（如示例中判断本地是否已有 key）。

### Q2：按 O 选定设备后一直显示"连接…"，车机蓝牙灯不亮？

**历史 bug（已修复）**：旧版直连硬编码 `BLE_ADDR_PUBLIC` 地址类型，
而车机实际多用随机地址，控制器按错误类型直连永远失败；且失败后不退回扫描，
worker 会反复做无效直连。当前版本：

1. 扫描时记住每个设备的**真实地址类型**，直连用它；
2. 本开机周期没扫到过 → 自动退回定点扫描，用广播包原始地址连接；
3. 直连失败 → 清除直连意图，自动改走扫描匹配自愈。

若仍出现，检查：车机是否已开机（BLE 未广播连不上）；RSSI 是否太弱（＜-90dBm）；
或用 nRF Connect 确认车机广播正常。

### Q3：`fail: 0x5B 校验失败：广播名不匹配`

`nbdash.cred()` 设置的广播名与配对时不一致（KDF 材料变了）。
用 fskv 里保存的原始广播名重新 `cred()`，不要手输。

### Q4：想给已被其它 App 配对的车重新配对

与原版 App 一致，本组件**不再拒绝已配对车辆**：0x5B 回包 `idx != 0` 时同样进入
0x5C + P 键流程，配对成功后车机密钥被覆盖（原 App/手机的凭证会失效）。
若车机 BLE 正被「九号出行」占用，先在 App 断开再配对。

### Q5：`pair_fail: 等待 P 键超时`

`pair_ready` 后 60 秒内未按 P 键。注意是**短按**一次；部分车型需要先上电开机。

### Q6：`fail: 车辆未配对（0x5B idx=0），请先执行配对`

设置了密钥但车辆认为尚未配对（如车机复位过、或 key 与车机不匹配）。
重新走一遍配对流程即可（本地旧 key 会被 `pair_done` 的新 key 覆盖）。

> 若本地**没有**密钥（首次使用），组件不会报这个错：它保持链路并停在
> “车辆未配对，等待发起配对”，由 Lua 调 `pair()` 进入 P 键流程。

### Q7：`fail: 帧校验失败，需重连` / `密钥不匹配`

本地 key 与车机不一致（常见于换车、复制错 key、车机重新配对过）。
确认 fskv 里的 key 是对应车辆的；不行就重新配对。

### Q8：一直收不到 `ready`，握手超时

- 确认 `cred()` 在 `connect()` 前调用且参数完整（name + key）；
- 观察串口日志（tag `NB_SESS`/`NB_BLE`/`nbdash`）确认是否连上了别的设备
  （自动发现模式附近有多个 Ninebot 设备时会连第一个匹配的，建议定点模式）；
- 车机需处于可连接状态（部分车型锁车后一段时间会关 BLE）。

### Q9：`info()` 返回 nil 或字段少

- nil：组件未启动或一条遥测都没收到（未 READY）；
- 字段少：轮询按新鲜度窗口节流，刚连接几秒内数据逐步补齐；
  胎压窗口 75s，出现更慢。

### Q10：`fail` 连发 5 次后不再重连了

这是熔断保护。排查原因（Q2~Q7）后**直接调用 `nbdash.connect(...)`** 即可恢复：
会话失败时组件已主动断链（状态回到 `STATE_IDLE`），`connect()` 能正常重新发起握手，
不再需要先 `stop()`。

### Q11：开机后总是「握手超时」，但第一次配对时读取正常

这是 **0x5D 认证没有回包**（`0x5D` 发出后 2.5s 无响应），说明车机不认当前这组
密钥/SN。最常见原因是**配对时车机没有把新密钥落盘**：旧版本配对成功后直接在配对会话上
继续读数、不断链，车机可能仍停留在「配对未收尾」；当前版本已在 `pair_done` 后主动断链
1.5s 再重连认证（与原版 App 一致）。

排查顺序：

1. 抓串口日志，对比「配对成功那次」与「重启后」的
   `链路就绪 MTU=.. cred name=.. key_len=.. keyhash=XXXX sn_len=..`：
   `keyhash` 不一致 → 本地 key 与配对时不同（旧 key 残留 / 手工改过 fskv）；
   一致 → 车机侧未落盘，重新配对一次。
2. 看 `0x5B ok ... idx=N`：`idx=0` 表示车机认为未配对，需重新配对；
   `idx!=0` 且本地有 key 仍超时，重点查 key/SN 是否与车机一致。
3. 重新配对时等 `pair_ready` 后**短按 P 键**，`pair_done` 后等组件自动断链重连
   （约 2s）再看是否 `ready`。
4. 车机曾被其它 App 配对过时，先在原 App 解绑或复位车机再配对。

### Q12：连上车机/开始扫描后 WiFi 连不上或极慢

单射频 ESP32（尤其单核 C3/S3）上 WiFi 与 BLE 共用 2.4G 天线，靠软件共存分时。
历史版本 NBDASH 轮询 40ms（约 25 请求/秒）+ 自动重连无限扫描，会挤占 WiFi 时隙；
BYDBLE 默认 3s 轮询所以不明显。当前版本已做以下处理：

1. 轮询默认 200ms，可用 `nbdash.interval(ms)` 再调大；
2. WiFi STA 扫描/连接/重连期间自动放慢到 ≥600ms；
3. 建链后请求 60~100ms 长连接间隔，并钳制外设请求的过短间隔；
4. 自动重连扫描单次限时 5s，超时停扫按退避重试；
5. 底层 WiFi 移植：BLE 使能时关闭 WiFi 省电（`WIFI_PS_NONE`）、共存偏向 WiFi
   （`ESP_COEX_PREFER_WIFI`）、STA 掉线重连增加 0.5s→5s 退避。
   （注意：静态 RX 缓冲保持 2，调大会因内部 RAM 不足导致 `esp_wifi_init` OOM 0x101、
   WiFi 初始化失败。）

若仍出现，先看 `wlan.powerSave()` 是否为 0（PS_NONE）、抓 WiFi 断开 reason，
并确认脚本没有循环调用 `nbdash.scan()`（每次 `scan()` 都会先断开车机并重新扫描）。

## 12. 注意事项与限制

1. **与 `nimble` 库互斥**：两者都会初始化 NimBLE 主机，同时使用会冲突。
2. `pair()` 对未配对车辆直接生效；对本组件已配对的车辆会覆盖密钥重新配对；
   车机正被第三方 App 占用时，先在原 App 断开再配对。
3. 组件是只读实现：不支持写寄存器/解锁/鸣笛等控制命令（协议只实现了 0x01 读与配对握手）。
   协议路径只实现 V2 长帧握手（0x5B/0x5C/0x5D）；原版 App 对部分老车型还有
   0x60/0x05 短帧兜底，本组件未实现，因此仅适用于支持 V2 的车型（如你在用的这台）。
4. 单连接设计：同一时间只连接一台车机；`connect()` 换目标前请先 `stop()`。
5. 事件回调在 Lua 主任务执行，回调内不要长时间阻塞（会延迟后续事件）。
6. 凭证（广播名/密钥）只存内存，重启即失，**必须 fskv 持久化**（见第 8 节）。
7. 遥测轮询按 `nbdash.interval()` 设定的节拍（默认 200ms；WiFi 扫描/连接/重连时自动
   放慢到 ≥600ms）、每次只发一个请求，按**分层间隔**调度（车速/功率跟随全局节拍、
   电压/档位 1Hz、其余 10s），并跳过失败冷却中的字段；对车机压力与原厂仪表相当。
   不要再额外高频调用 `raw_read` 打同一批寄存器，也不要把间隔调到 40ms 以下——
   单射频 WiFi/BLE 共存下会明显拖慢甚至连不上 WiFi。
8. MTU 协商目标 247；发送帧由组件按 MTU 自动分片，Lua 层无需关心。

## 13. 附：组件构成与构建接入

```
LuatOS/components/nbdash/
├── inc/          nb_ble.h nb_config.h nb_crypto.h nb_framer.h nb_log.h
│                 nb_session.h nb_telemetry.h        （移植自 ESP32-NBDASH，GPL-3.0-only）
└── src/          nb_ble.c nb_crypto.c nb_framer.c nb_session.c nb_telemetry.c
                  luat_lib_nbdash.c                  （Lua 绑定 + worker + 事件派发）
```

按 `docs/new_component.md` 流程的接入点：

1. 代码：`LuatOS/components/nbdash/`
2. `components/luat/CMakeLists.txt`：`CONFIG_BT_ENABLED` 时追加 src 目录与 include 目录
3. `components/luat/port/luat_base_idf5.c`：`{"nbdash", luaopen_nbdash}`
4. `LuatOS/luat/include/luat_libs.h`：`luaopen_nbdash` 声明
5. `include/luat_conf_bsp.h`：`#define LUAT_USE_NBDASH 1`

协议核心文件保留原始 GPL-3.0-only 许可头（移植自 NinebotDash）。
**固件编译由用户手动执行。**

移植适配备注：

1. IDF v5.1.6 的 NimBLE 中 `ble_gatt_svc/chr/dsc` 的 `uuid` 字段是值类型
（`ble_uuid_any_t`），比较需取 `&x->uuid.u`——与 ESP32-NBDASH 原工程（指针类型）不同，
本组件副本已适配。
2. 会话帧的 32 位 serial **只把低 16 位写入帧**，高 16 位由接收端按
`rx & 0xFFFF0000` 与 0x8000 半程位推断回绕（与 NinebotDash
`NinebotV2SessionCipher.decryptFrame` 一致）。只取 16 位的旧实现会在连续会话约
6.5 万帧（40ms/帧 ≈ 44 分钟）后因回绕丢包。
3. 0x5B 预通信在同一条链路上最多重发 **3 次**（2s 间隔），与车机自身响应慢的
场景对齐原版 App。
4. 0x5B/0x5C/0x5D 回包会校验 `src == BLE 板(0x04)` 且 `dst == App 板(0x3E)`，
与九号固件实际行为一致。

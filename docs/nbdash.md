# nbdash 组件：九号车机蓝牙配对与车辆信息读取

`nbdash` 组件将 [ESP32-NBDASH](D:/Workspace/ESP32-NBDASH) 的 Ninebot 车机 BLE 协议
（0x5B 预通信 / 0x5C 配对 / 0x5D 认证 + 加密寄存器遥测）封装为 LuatOS Lua 库，
Lua 用户代码无需了解协议细节即可完成配对和读取车速、电量、胎压等信息。

## 组件构成

```
LuatOS/components/nbdash/
├── inc/                 # 协议层头文件（移植自 ESP32-NBDASH/main）
│   ├── nb_config.h      # 协议参数（扫描/轮询间隔、超时等）
│   ├── nb_crypto.h      # SHA-1/AES-128/密钥派生/帧编解码
│   ├── nb_framer.h      # 5A A5 帧重组器
│   ├── nb_session.h     # 会话状态机（0x5B/0x5C/0x5D + 寄存器读）
│   ├── nb_telemetry.h   # 遥测字段映射与解码
│   └── nb_log.h
└── src/
    ├── nb_crypto.c / nb_framer.c / nb_session.c / nb_telemetry.c / nb_ble.c
    └── luat_lib_nbdash.c   # Lua 绑定：worker 任务 + 轮询 + 事件派发
```

协议核心代码保留原始 **GPL-3.0-only** 许可头（移植自 NinebotDash）。

## 构建接入点（按 docs/new_component.md 流程）

1. 代码：`LuatOS/components/nbdash/`（含 binding）
2. `components/luat/CMakeLists.txt`：CONFIG_BT_ENABLED 时追加 src 目录与 include 目录
3. `components/luat/port/luat_base_idf5.c`：注册 `{"nbdash", luaopen_nbdash}`
4. `LuatOS/luat/include/luat_libs.h`：添加 luaopen_nbdash 声明
5. `include/luat_conf_bsp.h`：`#define LUAT_USE_NBDASH 1`（默认已启用）

> 注意：组件自建 NimBLE 主机（Central），**与 `nimble` 库互斥**，同一脚本不要同时使用。

## API 一览

| 函数 | 说明 |
| --- | --- |
| `nbdash.start([name], [mac])` | 启动扫描/连接。name 省略 = 自动发现；name+mac = 免扫描直连 |
| `nbdash.stop()` | 断开并停止 |
| `nbdash.pair()` | 发起配对（需已连接；之后按车上 P 键） |
| `nbdash.pair_abort()` | 中止配对 |
| `nbdash.cred(name, [key], [sn])` | 设置/获取凭证（广播名 + 32B 密钥 + SN） |
| `nbdash.on(event, func)` | 注册事件回调 |
| `nbdash.connected()` / `nbdash.state()` / `nbdash.mtu()` | 链路状态查询 |
| `nbdash.peer()` / `nbdash.target()` | 对端 MAC / 目标广播名 |
| `nbdash.info()` | 读取全部遥测快照（table） |
| `nbdash.get(field)` | 读取单个遥测字段 |
| `nbdash.raw_read(board, reg, len)` | 原始寄存器读（结果经 read 事件返回） |

事件（`nbdash.on` 第二参）：
`found(name)` `connected(mtu)` `disconnected(reason)` `state(st, msg)` `ready()` `fail(reason)`
`pair_ready()` `pair_done(key)` `pair_fail(reason)` `read(board, reg, payload)` `read_timeout(board, reg)`

组件内置 worker 任务：自动重连、会话超时处理、就绪后按 40ms 间隔轮转轮询遥测字段
（数据在新鲜度窗口内会自动跳过），Lua 层只需调 `nbdash.info()` 取最新快照。

## 示例 1：首次配对

```lua
local fskv_ok, err = pcall(function() fskv.init() end)

nbdash.on("found", function(name)
    log.info("nbdash", "发现车机", name)
    -- 广播名是密钥派生材料，配对后必须原样保存！
end)

nbdash.on("connected", function(mtu)
    log.info("nbdash", "已连接 MTU=" .. mtu .. "，发起配对")
    nbdash.pair()
end)

nbdash.on("pair_ready", function()
    log.info("nbdash", "请短按车上的 P 键完成配对")
end)

nbdash.on("pair_done", function(key)
    -- key: 32 字节新密钥（原始字节串）
    log.info("nbdash", "配对成功，密钥=" .. (key:toHex()))
    fskv.set("nb_name", nbdash.target())
    fskv.set("nb_key", key)
    fskv.set("nb_mac", nbdash.peer())
end)

nbdash.on("pair_fail", function(reason)
    log.warn("nbdash", "配对失败", reason)
end)

-- 开始自动发现+连接
nbdash.start()
```

## 示例 2：日常读取车辆信息

```lua
local name = fskv.get("nb_name")
local key  = fskv.get("nb_key")
if not name or not key then
    log.warn("nbdash", "尚未配对，先运行示例 1")
    return
end

nbdash.on("ready", function()
    log.info("nbdash", "认证通过，开始读取车辆信息")
end)
nbdash.on("fail", function(reason)
    log.warn("nbdash", "会话失败", reason)   -- worker 会自动重连重试
end)

-- 设置凭证（广播名 + 密钥），然后定点连接
nbdash.cred(name, key)
nbdash.start(name)   -- 配合 fskv.get("nb_mac") 可传第二参免扫描直连

sys.taskInit(function()
    while 1 do
        if nbdash.connected() and nbdash.state() == nbdash.STATE_READY then
            local info = nbdash.info()
            if info then
                log.info("nbdash", json.encode(info))
                -- 示例输出:
                -- {"speed":12.5,"battery":80,"voltage":58.32,
                --  "range":45.2,"trip":3.1,"tp_front":2.4,...}
            end
        end
        sys.wait(500)
    end
end)
```

## 示例 3：原始寄存器读取

```lua
nbdash.on("read", function(board, reg, payload)
    log.info("nbdash", string.format("board=%02X reg=%02X", board, reg),
             payload and payload:toHex() or "")
end)
nbdash.raw_read(nbdash.BOARD_DIS, 0x26, 2)   -- 车速原始寄存器
```

## 遥测字段与寄存器映射

| 字段 | 常量 | 板 | 寄存器 | 单位/说明 |
| --- | --- | --- | --- | --- |
| 车速 | FIELD_SPEED | DIS(0x01) | 0x26 | km/h |
| 功率 | FIELD_POWER | DIS | 0xBD | W，负数=动能回收 |
| 电量 | FIELD_BATTERY | DIS | 0xB5 | % |
| 电压 | FIELD_VOLTAGE | DIS | 0x33 | V |
| 仪表状态 | FIELD_DIS_STATUS | DIS | 0xB2 | bit1=锁车 |
| 主电源 | FIELD_MAIN_POWER | VCU(0x09) | 0x03 | bool |
| 剩余续航 | FIELD_RANGE_REMAIN | DIS | 0x25 | km |
| 预估续航 | FIELD_RANGE_EST | DIS | 0xAF | km |
| 单次里程 | FIELD_TRIP_DIST | DIS | 0xB9 | km |
| 运行时长 | FIELD_TRIP_TIME | DIS | 0xBA | s |
| 胎压胎温 | FIELD_TIRE | BLE(0x04) | 0x8A | 前后轮 |
| 本次极速 | FIELD_TRIP_MAX | DIS | 0x24 | |
| 本次均速 | FIELD_TRIP_AVG | DIS | 0x27 | |
| 档位 | FIELD_GEAR | DIS | 0x09 | |
| 氮气 | FIELD_NOS | DIS | 0x5E | |

## 凭证持久化要点

- **广播名（ble_name）**：配对时的广播名参与 SHA-1 密钥派生（`pad16(名后16B) || authParam`），
  重新配对后车机广播名不变则无需修改；**绝不能手改**。
- **32 字节密钥**：`pair_done` 事件返回，写入 0x5C；务必用 `fskv` 保存。
- **SN**：0x5B 握手时车机会下发并自动更新；一般无需手动设置。
- **MAC**：可选保存，`nbdash.start(name, mac)` 时免扫描直连。

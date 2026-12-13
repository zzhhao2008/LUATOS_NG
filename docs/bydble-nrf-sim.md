# 用手机 nRF Connect 模拟比亚迪 BMS 调试 bydble

> 面向 `components/bydble` 的联调说明。手机端只做「假电池」，ESP32 侧跑 `demo/bydble_demo.lua` 或自己的脚本。
> 文中所有帧都是按 `byd_bms.c` 现有实现算出来的（CRC = Modbus CRC16 / 0xA001 / 0xFFFF，小端序），可直接粘贴。

## 0. 结论先行：手机能干什么、不能干什么

| 能力 | 手机 nRF Connect | 说明 |
|------|------------------|------|
| 模拟广播（名字以 `FD` 开头 + 厂商数据） | ✅ | 验证 `bydble.scan` / `found` / `adv` 事件 |
| 模拟 NUS 服务（写特征 + notify 特征 + CCCD） | ✅ | 验证建链、MTU 协商、CCCD 订阅、断线重连 |
| 手动发一条 notify 响应 | ✅ | 验证帧格式、CRC、分块重组、字段解析（`raw` 单帧） |
| **自动应答轮询** | ❌ | nRF Connect 没有「收到写就自动回」的脚本能力 |

**关键事实**：bydble 一轮完整读取是 `0x1000` 起 124B，分 `60 + 60 + 4` 三块，每块 **3s 超时**、
超时后**重发同一命令**一次，再失败整轮作废、`interval`（默认 3s）后重来。
（`interval` 设成 200ms 时是"快轮 60B + 每 10 轮一次 124B 全量"的双速模式，
快轮超时 400ms 且**不重试**——手工回帧更难抢窗口，联调请见 §2 的提醒。）
所以手工在手机上回帧，根本赶不上 3 秒窗口，日志只会一直刷「本轮读取作废 / 分块降级」。

**正确分工**：
- 手机 nRF Connect：验证「链路 + 单帧协议」（阶段 A~C），一次性、可控、足够定位 90% 的问题；
- 完整轮询回归：用第二块 ESP32（或 PC/树莓派 BlueZ）做自动应答假 BMS（阶段 D）。

---

## 1. 手机端配置

### 1.1 广播（Advertiser）

| 项 | 值 | 为什么 |
|----|----|--------|
| Connectable | ✅ 勾选 | ESP32 要主动连 |
| Complete Local Name | `FDA90705` | `nb_ble_set_target_prefix("FD")`，**名字必须以 FD 开头**，否则扫描阶段就被过滤掉 |
| TX Power / Interval | 默认即可 | — |
| Manufacturer data（可选） | `FF FF FF` + `46 44 41 39 30 37 30 35 ...`（见 §4.4） | 验证免连接解析：`adv` 事件 / `info().adv_voltage` |

> nRF Connect 的 Advertiser 默认把名字放在广播包；若勾了「Scan response」，名字也可能落在 scan rsp——
> 无所谓，`nb_ble.c` 是**主动扫描**（`passive = 0`），两处都能拿到名字。

### 1.2 GATT 服务（GATT Server）

必须先在 Advertiser 配置里挂一个 GATT server（Android 版在 Advertiser 页 `+` → GATT server；
iOS 版在 GATT Server 页编辑后回到 Advertiser 挂载）。

服务：`6E400001-B5A3-F393-E0A9-E50E24DCCA9E`（NUS）

| 特征 | UUID | 属性 | 备注 |
|------|------|------|------|
| 写（命令通道） | `6E400002-B5A3-F393-E0A9-E50E24DCCA9E` | **Write** + **Write Without Response** 都勾 | ESP32 先走 `write_no_rsp`（`ble_gattc_write_no_rsp_flat`），失败才回退带响应写 |
| 通知（数据通道） | `6E400003-B5A3-F393-E0A9-E50E24DCCA9E` | **Notify** | **必须自动带出 CCCD `0x2902`** |

三个「否则连上就断」的硬条件（`nb_ble.c` 的发现链）：
1. 服务下必须同时找到 `...02` 和 `...03` 两个特征，否则日志 `NUS 特征不完整` → 直接 terminate；
2. `...03` 下必须有 CCCD `0x2902`，ESP32 会写 `01 00` 开通知，找不到则 `未找到 CCCD，无法开启通知` → terminate；
3. CCCD 写成功后链路才置 READY，之后才会发第一帧命令。

> 若你的 nRF Connect 版本添加 Notify 特征后没自动生成 CCCD：换用「Add descriptor → Client Characteristic Configuration」手动补一个，或直接用 nRF Connect for Desktop 的 BLE app 建服务。

### 1.3 广播包长度提醒

Android 单包 31B：`Flags(3) + 128bit UUID(18) + Name(9) = 30B`，刚好塞得下。**不要再往广播包里加 128bit 服务 UUID**，
否则名字会被挤到 scan response（能工作，但第一次排查容易误判「扫不到」）。

---

## 2. ESP32 侧准备

```lua
-- 1) 先只扫描，确认假电池能被识别（不连接，避免误连真电池）
bydble.on("scan", function(name, rssi, mac)
    log.info("bydble", "scan", name, rssi, mac:toHex())
end)
bydble.scan(8000)

-- 2) 定点连接（名字必须与手机端 Complete Local Name 完全一致）
bydble.on("connected", function(mtu) log.info("bydble", "mtu", mtu) end)
bydble.interval(60000)          -- 轮询拉到 60s（set_interval 上限就是 60000），给手工应答留时间
bydble.start("FDA90705")

-- 3) 单帧协议验证：raw 有最高优先级，且超时 3s、只重试 1 次
bydble.on("read", function(addr, payload)
    log.info("bydble", string.format("0x%04X", addr), payload:toHex())
end)
bydble.on("read_timeout", function(addr) log.warn("bydble", "timeout", addr) end)
bydble.raw(0x1000, 4)           -- 期望回 F40304 00000000 5F3C
```

> ⚠ **手工联调必须先把 interval 拉大**：库里默认 3000ms，但如果脚本里设了
> `bydble.interval(400)`（2.5Hz 快轮询），快轮询超时只有 interval+200ms 且不重试，
> 手点回帧基本抢不到窗口，日志会刷「分块 off=0 超时」。联调期统一用
> `interval(60000)` + `raw()`，跑通后再改回 200。

打开日志关注两个 TAG：`NB_BLE`（建链/MTU/CCCD）和 `BYD_BMS`（发帧/CRC/分块/降级）。

---

## 3. 分阶段验证

### 阶段 A：广播与免连接解析

- 期望 `scan` 事件：`FDA90705` + RSSI；
- 期望 `found("FDA90705")`；
- 若配了厂商数据，期望 `adv` 事件带 `76.20V / 87.5%`（见 §4.4）。

### 阶段 B：建链与订阅

手机端日志应依次出现：Connected → MTU exchange（ESP32 请求 247）→ Service discovery →
**Write 到 CCCD（handle 不定）值 `0100`**。
ESP32 日志：`已连接，协商 MTU 并发现 NUS…` → `已开启通知（CCCD handle=N）` → `链路就绪 MTU=247 有效载荷=244`。

### 阶段 C：单帧协议（手工，每次只需回 1 帧）

手机端收到写特征上的 ASCII 文本（如 `F4031000049597`），到通知特征里粘贴对应响应并发送。
**先把响应文本复制到输入框里等着，收到命令后 3 秒内点发送**——这是能成功的唯一姿势。

命令 ↔ 响应对照表见 §4.1 / §4.2。

### 阶段 D：完整轮询（需要自动应答，手机做不到）

要看到 `ready` 事件和完整 `info()` 快照，必须连续正确回 3 帧（60/60/4）。
手工姿势：一轮 3 次点击、间隔不能超过 3 秒，第二轮起 60s 一次。**能跑通，但只能证明「链路+解析」，
不能作为回归手段。** 回归请用 §5 的方案。

---

## 4. 现成帧（直接粘贴）

仿真电池参数：24S / 76.20V / 充电 5.32A / SoC 87.5% / SoH 98.0% / 剩余 38.000Ah / 满充 45.000Ah /
循环 123 次 / 电芯 3.173~3.177V / 压差 45mV / 电芯 25.3℃ / 环境 24.5℃ / MOS 26.8℃ / 探针 25.1℃ & 24.9℃。

### 4.1 命令帧（ESP32 写下来的，用于核对）

| 请求 | 命令（ASCII hex 文本） |
|------|------------------------|
| `raw(0x1000, 4)` | `F4031000049597` |
| `raw(0x1000, 20)` | `F403100014945B` |
| 轮询第 1 块 0x1000/60 | `F40310003C9445` |
| 轮询第 2 块 0x103C/60 | `F403103C3C8545` |
| 轮询第 3 块 0x1078/4 | `F403107804B797` |

> 帧结构：`F403` + `addr`(4hex, 大端) + `len`(2hex) + `CRC`(4hex, 低字节先)。
> 响应**不带 addr 回显**：`F403` + `len`(2hex) + `payload`(len×2 hex) + `CRC`(4hex)，
> 总字符数 = `10 + len*2`；CRC 覆盖 `F4 03 len payload...`（小端输出）。

### 4.2 响应帧

`raw(0x1000, 4)` → 4B（18 字符，任何 MTU 都塞得下，先用这条打通）：

```
F40304000000005F3C
```

`raw(0x1000, 20)` → 20B（50 字符）：

```
F403140000000000000000000000000300000040C33369267F
```

`raw(0x101C, 12)` → 12B（电流/温度区，34 字符）：

```
F4030CFD00F5000C010000000000000DA3
```

`raw(0x1040, 20)` → 20B（压差/SoC/SoH/容量区，50 字符）：

```
F4031400000000650C660C670C680C690C650C660C670CBDDB
```

轮询第 1 块（0x1000/60，130 字符）：

```
F4033C0000000000000000000000000300000040C33369C41D000012021402FD00F5000C010000000000002D000000000000006B03D40370940000C8AF0000904F
```

轮询第 2 块（0x103C/60，130 字符）：

```
F4033C7B00001800000000650C660C670C680C690C650C660C670C680C690C650C660C670C680C690C650C660C670C680C690C650C660C670C680CFB00F900A7EF
```

轮询第 3 块（0x1078/4，18 字符）：

```
F40304000000005F3C
```

> 三块拼起来是 124 字节连续寄存器镜像，偏移映射见 `docs/bydble.md` §3。
> 想改数值（如验证 24S 满压、压差超限、温度越界），改对应偏移后重算 CRC 即可：
> CRC 覆盖 `F4 03 len + payload`，多项式 0xA001、初值 0xFFFF、结果低字节在前。

### 4.3 单帧最省事的组合

只验证「连接 + 一帧 + 解析」时，用 `raw(0x1000, 4)` + 18 字符响应：不涉及 MTU 分片、不涉及分块递进、一次点击就完成。
成功后再逐步加大到 20B、60B，用 130 字符帧去验证「单包 notify 不被截断」。

### 4.4 广播厂商数据（AD type 0xFF）

公司 ID 用 `FF FF`（未注册，仅测试），后面紧跟 `ASCII 序列号 + LE16 电压 + LE16 电量`：

```
FFFF46444139303730353132333435363738C41D6B03
```

- `46 44 41 39 30 37 30 35 ...` = `FDA9070512345678`
- `C4 1D` = 7620 → 76.20V；`6B 03` = 875 → 87.5%

> `byd_bms_parse_adv()` 按**尾部 4 字节**取电压/电量（`LE16 mV + LE16 ×0.1%`），
> 序列号取中段最长的可打印 ASCII 段；开头 2 字节 Company ID 会被自动跳过
> （NimBLE 的 `adv_fields.mfg_data` 含公司 ID），所以这里填 `FFFF` 或任意公司 ID 都能解析。

---

## 5. 需要真回归时：自动应答假 BMS

手机任何 app（nRF Connect / LightBlue / BLE Peripheral Simulator）都**不支持**「收到写自动回 notify」，
不要在这里继续投入。可用方案：

| 方案 | 适合度 | 要点 |
|------|--------|------|
| 第二块 ESP32 + NimBLE peripheral | ★★★★★ | 最贴近真机：广播名 `FDA90705`；NUS 服务两个特征；notify 特征带 CCCD；收到 `F403....` 后按 addr/len 从 124B 镜像切片、组 `F403+len+payload+CRC` 回 notify |
| Linux / 树莓派 + BlueZ（python `bless` 或 `dbus`） | ★★★★ | 调试期改数值最快，可脚本化构造异常场景（压差 500mV、单串掉压、探针 0） |
| nRF52840 dongle + Zephyr `ble_app_uart` | ★★★ | 改 `bt_gatt_notify` 一行即可；和手机方案同源，但能脚本化 |
| Windows PC 做 peripheral | ★ | Windows BLE 外设角色支持差，bleak 只做 central，不建议 |

假 BMS 只需实现一件事：**收写 → 解析 `addr`/`len` → 从镜像取 `len` 字节 → 回帧**。
这样就能稳定跑通 `ready`/`data`，并覆盖降级路径（故意让某块不回，看 60→32→20→12→4 降级是否触发）。

---

## 6. 排查表

| 现象 | 原因 | 处理 |
|------|------|------|
| 扫描看不到 `FDA90705` | 广播名不是 `FD` 开头 / 名字为空 / 手机未在广播 | 检查 Complete Local Name；确认 Advertiser 正在运行 |
| 连接后 1 秒内断开，日志 `未找到 CCCD` | notify 特征下没有 `0x2902` | 手动加 CCCD 描述符 |
| 连接后断开，日志 `NUS 特征不完整（write=0 notify=0）` | UUID 写错（比如写成 `...002` 之外）或属性不含 Write/Notify | 严格对照 §1.2 两个 UUID |
| 连上但收不到命令 | CCCD 没写成功 / 手机端没开 notify | 手机端看是否收到 `01 00` 写入 CCCD |
| 收到命令但 ESP32 没反应 | Write Without Response 未开，回退带响应写也失败 | 写特征勾上两个属性 |
| `CRC 校验失败 calc=xxxx recv=yyyy` | CRC 覆盖范围错（漏了 `F4 03 len`）或字节序反了 | 按 §4.1 注释重算 |
| 130 字符帧发出去后解析错乱 | MTU < 68，单包被截断 | 看 ESP32 日志 MTU；改用 20B 分块或让手机端协商大 MTU |
| 一直 `本轮读取作废` / `分块降级` | 手工应答超过 3s | 属预期；改用 §5 自动应答 |
| `bydble.start` 返回 false 提示被占用 | 与 nbdash 互斥（共用 nb_ble 传输层） | 先 `nbdash.stop()` 再 `bydble.start()` |

---

## 7. 可选的库改进（联调后按需）

- 缺「暂停轮询」API：联调时只能靠 `interval(60000)` 拉长间隔，建议加 `bydble.pause()` / `resume()`
  （置 `round_active=false` 且跳过 tick 的 `next_round_at` 判定），手工单帧验证会干净很多。
- `byd_bms.c` 的 `PACK_MV_MAX 90000` 与 `uint16_t mv` 冲突（上界校验恒真），高压包场景需改 `uint32_t`。

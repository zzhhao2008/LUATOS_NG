--[[
nbdash 完整应用示例 — 九号车机蓝牙配对与车辆信息读取

覆盖流程:
  1. 本地无凭证 → 自动发现车机 → 配对(P键) → 持久化凭证
  2. 本地有凭证 → 定点连接(可选免扫描直连) → 认证 → 周期读取车辆信息
  3. 掉线自动重连(带退避) / 连续失败熔断后的手动恢复

API 详情见 docs/nbdash.md
依赖: nbdash 组件固件 + fskv + sys 框架
]]

local NB_NAME_KEY = "nb_name"   -- 车机广播名(0x5B 密钥派生材料, 配对后不可改)
local NB_KEY_KEY  = "nb_key"    -- 32 字节配对密钥(原始字节串)
local NB_MAC_KEY  = "nb_mac"    -- 车机 BLE MAC(可选, 免扫描直连)

fskv.init()

------------------------------------------------------------
-- 1. 事件注册
------------------------------------------------------------

-- 自动发现模式发现候选车机(定点模式不触发)
nbdash.on("found", function(name)
    log.info("nbdash", "发现车机:", name)
end)

-- 链路就绪(每次重连都会触发!)
nbdash.on("connected", function(mtu)
    log.info("nbdash", "链路就绪 MTU=" .. mtu)
    -- 仅当本地没有密钥时才发起配对; 已配对设备不要在这里配对
    -- pair() 内部有防重入保护, 重复调用是空操作
    if not fskv.get(NB_KEY_KEY) then
        nbdash.pair()
    end
end)

-- 链路断开(组件会带退避自动重连)
nbdash.on("disconnected", function(reason)
    log.warn("nbdash", "链路断开 reason=" .. string.format("0x%02X", reason), "将自动重连")
end)

-- 0x5D 认证通过, 进入只读会话, 轮询自动开始
nbdash.on("ready", function()
    log.info("nbdash", "认证通过, 开始读取车辆信息")
end)

-- 会话失败(组件自动重试; 连续 5 次会熔断停止重连)
nbdash.on("fail", function(reason)
    log.warn("nbdash", "会话失败:", reason)
    -- 需要时可在延迟后重启(不要立刻 stop+start, 交给组件自动重试):
    -- sys.timerStart(function()
    --     if not nbdash.connected() then nbdash.start(fskv.get(NB_NAME_KEY)) end
    -- end, 15000)
end)

-- 配对: 车机已就绪, 等待用户按 P 键
nbdash.on("pair_ready", function()
    log.info("nbdash", ">>> 请在 60 秒内短按车上的 P 键 <<<")
end)

-- 配对成功: 保存三件套凭证
nbdash.on("pair_done", function(key)
    log.info("nbdash", "配对成功, 密钥=" .. key:toHex())
    fskv.set(NB_NAME_KEY, nbdash.target())
    fskv.set(NB_KEY_KEY, key)
    fskv.set(NB_MAC_KEY, nbdash.peer())
end)

nbdash.on("pair_fail", function(reason)
    log.error("nbdash", "配对失败:", reason)
    -- 常见: 车辆已配对(需在原App解绑) / 等待P键超时 / 校验失败
end)

-- 原始寄存器读回包(raw_read 专用)
nbdash.on("read", function(board, reg, payload)
    log.info("nbdash", string.format("raw board=%02X reg=%02X len=%d",
             board, reg, #payload), payload:toHex())
end)
nbdash.on("read_timeout", function(board, reg)
    log.warn("nbdash", string.format("raw 读超时 board=%02X reg=%02X", board, reg))
end)

------------------------------------------------------------
-- 2. 启动: 有凭证走日常连接, 没有则自动发现+配对
------------------------------------------------------------

local name = fskv.get(NB_NAME_KEY)
local key  = fskv.get(NB_KEY_KEY)
local mac  = fskv.get(NB_MAC_KEY)

if name and key then
    nbdash.cred(name, key)
    nbdash.start(name, mac)     -- mac 为 nil 时退化为定点扫描
    log.info("nbdash", "日常模式: 定点连接", name)
else
    nbdash.start()              -- 不带参数 = 自动发现
    log.info("nbdash", "首次使用: 自动发现并配对")
end

------------------------------------------------------------
-- 3. 周期读取并输出车辆信息
------------------------------------------------------------

sys.taskInit(function()
    while 1 do
        if nbdash.connected() and nbdash.state() == nbdash.STATE_READY then
            local info = nbdash.info()
            if info then
                log.info("车辆",
                    ("车速 %.1fkm/h 电量 %d%% 电压 %.2fV 续航 %.1fkm 里程 %.1fkm 胎压 %.1f/%.1fbar %s"):
                    format(info.speed or 0,
                           info.battery or -1,
                           info.voltage or 0,
                           info.range or 0,
                           info.trip or 0,
                           info.tp_front or 0,
                           info.tp_rear or 0,
                           info.locked and "[已锁车]" or "[解锁]"))
            end
        end
        sys.wait(1000)
    end
end)

------------------------------------------------------------
-- 4. (可选) 原始寄存器访问示例
--    认证通过 200ms 后读一次车速原始寄存器, 回包见 "read" 事件
------------------------------------------------------------
-- nbdash.on("ready", function()
--     sys.timerStart(function()
--         nbdash.raw_read(nbdash.BOARD_DIS, 0x26, 2)
--     end, 200)
-- end)

-- bydble 演示: 比亚迪骑行堡垒电池蓝牙读取
-- 用法: 把本脚本放进脚本区运行即可。依赖固件已启用 LUAT_USE_BYDBLE。
-- 注意: 与 nbdash 库共用同一条 BLE 传输层, 二者互斥;
--       若之前用过 nbdash, 请先调用 nbdash.stop() 释放所有权。

local TAG = "bydble_demo"

----------------------------------------
-- 事件回调
----------------------------------------

-- 广播快照(免连接): 电池广播包自带电压/电量, 未连接也能收
bydble.on("adv", function(v, soc)
    log.info(TAG, string.format("广播快照 电压=%.2fV 电量=%.1f%%", v, soc))
end)

-- 仅扫描结果
bydble.on("scan", function(name, rssi, mac)
    log.info(TAG, "发现电池", name, string.format("rssi=%d mac=%s", rssi, (mac:toHex())))
    -- 存下第一台, scan_done 后定点连接
    if not _G.byd_target then
        _G.byd_target = { name = name, mac = mac }
    end
end)

bydble.on("scan_done", function()
    log.info(TAG, "扫描结束")
    if _G.byd_target then
        log.info(TAG, "定点连接", _G.byd_target.name)
        bydble.connect(_G.byd_target.name, _G.byd_target.mac)
    end
end)

-- 自动发现命中(FD 前缀第一台)
bydble.on("found", function(name)
    log.info(TAG, "自动发现电池", name)
end)

bydble.on("connected", function(mtu)
    log.info(TAG, "已连接 MTU=" .. mtu)
    -- 轮询间隔: 默认 3000ms; 400 = 2.5Hz(电压/电流/温度/压差/SoC 跟手),
    -- 电芯/均衡/探针/循环由全量轮每 10 轮补齐一次
    -- bydble.interval(400)
end)

bydble.on("disconnected", function(reason)
    log.warn(TAG, string.format("断链 reason=0x%02X, 自动重连中", reason))
end)

-- 首次拿到有效快照
bydble.on("ready", function()
    log.info(TAG, "首轮数据到达")
end)

-- 每轮轮询完成
bydble.on("data", function()
    local info = bydble.info()
    if not info or not info.voltage then
        return
    end
    local st = ({ "静置", "充电中", "放电中" })[info.charge_state or 0]
    log.info(TAG, string.format(
        "电压 %.2fV | 电流 %.2fA %s | 功率 %dW | 电量 %.1f%% | 压差 %dmV | %d串 | 温度 %.1f~%.1f℃ | 循环 %d",
        info.voltage, info.current or 0, st or "?",
        info.power or 0,
        info.soc, info.delta or 0,
        info.cell_count or 0,
        info.temp_min or 0, info.temp_max or 0,
        info.cycles or 0))
    -- 电芯明细
    if info.cells then
        local t = {}
        for i, mv in ipairs(info.cells) do
            t[#t + 1] = string.format("#%d=%d", i, mv)
        end
        log.info(TAG, "电芯mV: " .. table.concat(t, " "))
    end
end)

-- 自定义寄存器读(逆向电流字段时用)
bydble.on("read", function(addr, payload)
    log.info(TAG, string.format("raw 0x%04X: %s", addr, (payload:toHex())))
end)

bydble.on("read_timeout", function(addr)
    log.warn(TAG, string.format("raw 0x%04X 超时", addr))
end)

----------------------------------------
-- 主流程
----------------------------------------

sys.taskInit(function()
    sys.wait(1000)

    -- 方式一(推荐先扫一遍确认设备在身边):
    bydble.scan(10000)

    -- 方式二(已知名字直接连):
    -- bydble.start()             -- 自动连接 FD 前缀的第一台
    -- bydble.start("FDA90705")   -- 定点连接

    while 1 do
        sys.wait(5000)
        if not bydble.connected() then
            -- 未连接时用广播快照兜底显示
            local info = bydble.info()
            if info and info.adv_voltage then
                log.info(TAG, string.format("未连接, 广播兜底: %.2fV %.1f%% (SN %s)",
                    info.adv_voltage, info.adv_soc, info.sn or "?"))
            end
        else
            -- 电流/功率字段已按 joytech 实测映射定位(off 26/24);
            -- raw 抓寄存器原始数据仍可用于逆向写命令、保护位等
            -- bydble.raw(0x1000, 60)
        end
    end
end)

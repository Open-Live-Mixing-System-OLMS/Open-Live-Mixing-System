-- Copyright (C) 2026 Francesco Nano
--
-- This file is part of the Open Live Mixing System (OLMS).
--
-- OLMS is free software: you can redistribute it and/or modify
-- it under the terms of the GNU General Public License as published by
-- the Free Software Foundation, either version 3 of the License, or
-- (at your option) any later version.
--
-- This program is distributed in the hope that it will be useful,
-- but WITHOUT ANY WARRANTY; without even the implied warranty of
-- MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
-- GNU General Public License for more details.
--
-- Created with AI collaboration. Visit: https://openlivemixingsystem.org/
--
-- Parameterized Ardour 9.x session generator for OLMS hardware-adaptive tiers
-- (8, 16, 24, 32, 40, or 48 mono AudioTrack inputs with proportional mix buses).
-- Implements ADR-007 (native OSC, Main Mix -> Matrix, active tier routes),
-- ADR-008 (Ardour 9.x RF64_WAV default), and ADR-009 (LSP + Dragonfly LV2 stack).
-- Run via: tools/build-session-template.sh (uses dynamically resolved ardour9-lua).

local TIERS = {
    [8]  = { inputs = 8,  aux = 4,  groups = 4,  fx = 2, matrix = 2, vcas = 8,  mgs = 8  },
    [16] = { inputs = 16, aux = 8,  groups = 8,  fx = 4, matrix = 4, vcas = 12, mgs = 12 },
    [24] = { inputs = 24, aux = 8,  groups = 8,  fx = 4, matrix = 4, vcas = 12, mgs = 12 },
    [32] = { inputs = 32, aux = 12, groups = 12, fx = 6, matrix = 6, vcas = 12, mgs = 12 },
    [40] = { inputs = 40, aux = 16, groups = 16, fx = 8, matrix = 8, vcas = 12, mgs = 12 },
    [48] = { inputs = 48, aux = 16, groups = 16, fx = 8, matrix = 8, vcas = 12, mgs = 12 },
}

-- Official v1.0 LV2 URIs (ADR-009: LGPL-3.0+ / GPL-3.0+, zero algorithmic latency, zero luaproc)
local LSP = "http://lsp-plug.in/plugins/lv2/"
local FX_HALL     = "https://github.com/michaelwillis/dragonfly-reverb"
local FX_PLATE    = "urn:dragonfly:plate"
local FX_ROOM     = "urn:dragonfly:room"
local FX_EARLY    = "urn:dragonfly:early"
local FX_SLAPBACK = LSP .. "slap_delay_stereo"
local FX_ARTISTIC = LSP .. "art_delay_stereo"
local FX_CHORUS   = LSP .. "chorus_stereo"

local FX_RACK = {
    [2] = { FX_HALL, FX_PLATE },
    [4] = { FX_HALL, FX_PLATE, FX_SLAPBACK, FX_CHORUS },
    [6] = { FX_HALL, FX_PLATE, FX_ROOM, FX_SLAPBACK, FX_ARTISTIC, FX_CHORUS },
    [8] = { FX_HALL, FX_PLATE, FX_ROOM, FX_EARLY, FX_SLAPBACK, FX_ARTISTIC, FX_CHORUS, nil },
}

local PLUGINS = {
    input_mono = {
        LSP .. "gate_mono",
        LSP .. "para_equalizer_x8_mono",
        LSP .. "compressor_mono",
    },
    bus_mono = {
        LSP .. "para_equalizer_x8_mono",
        LSP .. "compressor_mono",
    },
    bus_stereo = {
        LSP .. "para_equalizer_x8_stereo",
        LSP .. "compressor_stereo",
    },
    fx_eq_stereo = LSP .. "para_equalizer_x8_stereo",
}

-- Distinct bank colors for 6 x 8 input channel banks (0xRRGGBBFF)
local COLORS = {
    input_banks = {
        0xd9534fff, -- Bank 1 (Ch 01-08): Red
        0xf0ad4eff, -- Bank 2 (Ch 09-16): Amber
        0x5cb85cff, -- Bank 3 (Ch 17-24): Green
        0x5bc0deff, -- Bank 4 (Ch 25-32): Cyan
        0x428bcaff, -- Bank 5 (Ch 33-40): Blue
        0x9b59b6ff, -- Bank 6 (Ch 41-48): Violet
    },
    main_mix = 0x2c3e50ff,
    aux      = 0x1abc9cff,
    group    = 0xe67e22ff,
    fx       = 0x8e44adff,
    matrix   = 0x34495eff,
    talkback = 0xc0392bff,
}

local function insert_bypassed_plugins(session, route, uris)
    for idx, uri in ipairs(uris) do
        local proc = ARDOUR.LuaAPI.new_plugin(session, uri, ARDOUR.PluginType.LV2, "")
        assert(not proc:isnil(), string.format("Failed to instantiate plugin '%s' on route '%s'", uri, route:name()))
        local rc = route:add_processor_by_index(proc, idx - 1, nil, true)
        assert(rc == 0, string.format("add_processor_by_index failed (rc=%s) for '%s' on '%s'", tostring(rc), uri, route:name()))
        proc:deactivate()
    end
end

local function try_disconnect_outputs(route)
    local ok, err = pcall(function()
        route:output():disconnect_all(nil)
    end)
    if not ok then
        print(string.format("[WARN] Could not disconnect outputs on '%s' via Lua (%s); XML post-processor will enforce.", route:name(), tostring(err)))
    end
end

local function set_color(route, color)
    local pi = route:presentation_info_ptr()
    if pi then
        pi:set_color(color)
    end
end

local function zero_all_sends(route)
    local idx = 0
    local count = 0
    while true do
        local proc = route:nth_send(idx)
        if proc:isnil() then break end
        local snd = proc:to_send()
        if not snd:isnil() then
            local gc = snd:gain_control()
            if not gc:isnil() then
                gc:set_value(0.0, PBD.GroupControlDisposition.NoGroup)
                count = count + 1
            end
        end
        idx = idx + 1
    end
    return count
end

local function enable_native_osc()
    local cpm = ARDOUR.ControlProtocolManager:manager()
    local found = false
    for cpi in cpm:control_protocol_infos():iter() do
        if cpi.name == "Open Sound Control (OSC)" then
            local rc = cpm:activate(cpi, "")
            assert(rc == 0, "Failed to activate OSC control protocol, rc=" .. tostring(rc))
            found = true
            print("[OLMS] Native OSC control protocol activated (flat Ardour 9 XML)")
            break
        end
    end
    assert(found, "Control protocol 'Open Sound Control (OSC)' not found")
end

local function read_rss_kb()
    local f = io.open("/proc/self/status", "r")
    if not f then return "unknown" end
    local content = f:read("*a")
    f:close()
    return content:match("VmRSS:%s+(%d+%s+%w+)") or "unknown"
end

local function main()
    io.stdout:setvbuf("no")
    local t0 = os.time()
    local function lap() return os.time() - t0 end

    local tier_num = tonumber(os.getenv("OLMS_TIER")) or 48
    local T = assert(TIERS[tier_num], "Unsupported OLMS_TIER: " .. tostring(tier_num) .. " (expected 8/16/24/32/40/48)")
    local default_name = string.format("OLMS_%dch_%dbus", T.inputs, T.aux + T.groups + T.fx + T.matrix)
    local session_name = os.getenv("OLMS_SESSION_NAME") or default_name
    local target_dir = os.getenv("OLMS_TARGET_DIR")
        or (os.getenv("HOME") .. "/Progetti/OLMS-Core/engine/session-template/" .. session_name)
    local sample_rate = tonumber(os.getenv("OLMS_SAMPLE_RATE")) or 48000

    print(string.format("[OLMS] Generating tier=%d session '%s' at %s (%d Hz)", tier_num, session_name, target_dir, sample_rate))

    -- Configure dummy backend and strict manual input routing before session creation
    AudioEngine:set_backend("None (Dummy)", "", "")
    ARDOUR.config():set_use_monitor_bus(true)
    ARDOUR.config():set_input_auto_connect(0)   -- Never auto-wire inputs to system capture
    ARDOUR.config():set_output_auto_connect(2)  -- Auto-wire outputs to Master; post-processor enforces Main Mix & isolation

    local s = create_session(target_dir, session_name, sample_rate)
    assert(s, "create_session() returned nil")

    -- Ardour 9 Lua binding requires an explicit empty ARDOUR.RouteGroup() instead of nil
    local no_rg = ARDOUR.RouteGroup()
    local master = s:master_out()
    assert(not master:isnil(), "Master bus missing")
    local monitor = s:monitor_out()
    assert(not monitor:isnil(), "Monitor bus missing")

    insert_bypassed_plugins(s, master, PLUGINS.bus_stereo)

    -- System summing bus: Main Mix (receives Ch/Group/FX, outputs exclusively to Master, sends PostFader to Matrix)
    local main_mix_l = s:new_audio_route(2, 2, no_rg, 1, "Main Mix", ARDOUR.PresentationInfo.Flag.AudioBus, ARDOUR.PresentationInfo.max_order)
    assert(main_mix_l:size() == 1, "Failed creating Main Mix bus")
    local main_mix = main_mix_l:front()
    set_color(main_mix, COLORS.main_mix)
    insert_bypassed_plugins(s, main_mix, PLUGINS.bus_stereo)

    -- 1. Mono AudioTrack input channels (routed exclusively to Main Mix by XML post-processor)
    local input_routes = ARDOUR.RouteListPtr()
    local input_list = {}
    for i = 1, T.inputs do
        local name = string.format("Ch %02d", i)
        local tl = s:new_audio_track(1, 2, no_rg, 1, name, ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, true)
        assert(tl:size() == 1, "Failed creating track " .. name)
        local r = tl:front()
        local bank = math.floor((i - 1) / 8) + 1
        set_color(r, COLORS.input_banks[bank])
        insert_bypassed_plugins(s, r, PLUGINS.input_mono)
        input_routes:push_back(r)
        table.insert(input_list, r)
    end
    print(string.format("[OLMS] Created %d mono AudioTrack inputs (elapsed %ds)", #input_list, lap()))

    -- 2. Mono Aux Send buses (isolated from Main Mix & Master, PreFader sends from all inputs)
    local aux_list = {}
    for i = 1, T.aux do
        local name = string.format("Aux %02d", i)
        local bl = s:new_audio_route(1, 1, no_rg, 1, name, ARDOUR.PresentationInfo.Flag.AudioBus, ARDOUR.PresentationInfo.max_order)
        assert(bl:size() == 1, "Failed creating bus " .. name)
        local b = bl:front()
        set_color(b, COLORS.aux)
        try_disconnect_outputs(b)
        insert_bypassed_plugins(s, b, PLUGINS.bus_mono)
        s:add_internal_sends(b, ARDOUR.Placement.PreFader, input_routes)
        table.insert(aux_list, b)
    end
    print(string.format("[OLMS] Created %d mono Aux buses + pre-fader sends (elapsed %ds)", #aux_list, lap()))

    -- 3. Stereo Group buses (routed to Main Mix, PostFader sends to Matrix alongside Main Mix)
    local group_list = {}
    local matrix_sources = ARDOUR.RouteListPtr()
    matrix_sources:push_back(main_mix)
    for i = 1, T.groups do
        local name = string.format("Group %02d", i)
        local bl = s:new_audio_route(2, 2, no_rg, 1, name, ARDOUR.PresentationInfo.Flag.AudioBus, ARDOUR.PresentationInfo.max_order)
        assert(bl:size() == 1, "Failed creating bus " .. name)
        local b = bl:front()
        set_color(b, COLORS.group)
        insert_bypassed_plugins(s, b, PLUGINS.bus_stereo)
        matrix_sources:push_back(b)
        table.insert(group_list, b)
    end
    print(string.format("[OLMS] Created %d stereo Group buses (elapsed %ds)", #group_list, lap()))

    -- 4. Stereo FX Send/Return buses (routed exclusively to Main Mix, PostFader sends from all inputs)
    local fx_list = {}
    local rack = FX_RACK[T.fx]
    assert(rack, "Missing FX rack preset for fx count " .. tostring(T.fx))
    for i = 1, T.fx do
        local name = string.format("FX %02d", i)
        local bl = s:new_audio_route(2, 2, no_rg, 1, name, ARDOUR.PresentationInfo.Flag.AudioBus, ARDOUR.PresentationInfo.max_order)
        assert(bl:size() == 1, "Failed creating bus " .. name)
        local b = bl:front()
        set_color(b, COLORS.fx)
        if rack[i] then
            insert_bypassed_plugins(s, b, { rack[i], PLUGINS.fx_eq_stereo })
        end
        s:add_internal_sends(b, ARDOUR.Placement.PostFader, input_routes)
        table.insert(fx_list, b)
    end
    print(string.format("[OLMS] Created %d stereo FX buses + post-fader sends (elapsed %ds)", #fx_list, lap()))

    -- 5. Stereo Matrix buses (isolated from Main Mix & Master, PostFader sends from Main Mix + Groups)
    local matrix_list = {}
    for i = 1, T.matrix do
        local name = string.format("Matrix %02d", i)
        local bl = s:new_audio_route(2, 2, no_rg, 1, name, ARDOUR.PresentationInfo.Flag.AudioBus, ARDOUR.PresentationInfo.max_order)
        assert(bl:size() == 1, "Failed creating bus " .. name)
        local b = bl:front()
        set_color(b, COLORS.matrix)
        try_disconnect_outputs(b)
        insert_bypassed_plugins(s, b, PLUGINS.bus_stereo)
        s:add_internal_sends(b, ARDOUR.Placement.PostFader, matrix_sources)
        table.insert(matrix_list, b)
    end
    print(string.format("[OLMS] Created %d stereo Matrix buses + post-fader sends (elapsed %ds)", #matrix_list, lap()))

    -- 6. Mono TalkBack bus (isolated from Main Mix & Master, PreFader sends to Aux & Matrix)
    local tb_list = s:new_audio_route(1, 1, no_rg, 1, "TalkBack", ARDOUR.PresentationInfo.Flag.AudioBus, ARDOUR.PresentationInfo.max_order)
    assert(tb_list:size() == 1, "Failed creating TalkBack bus")
    local talkback = tb_list:front()
    set_color(talkback, COLORS.talkback)
    try_disconnect_outputs(talkback)
    insert_bypassed_plugins(s, talkback, PLUGINS.bus_mono)
    local tb_rl = ARDOUR.RouteListPtr()
    tb_rl:push_back(talkback)
    for _, b in ipairs(aux_list) do
        s:add_internal_sends(b, ARDOUR.Placement.PreFader, tb_rl)
    end
    for _, b in ipairs(matrix_list) do
        s:add_internal_sends(b, ARDOUR.Placement.PreFader, tb_rl)
    end
    print(string.format("[OLMS] Created TalkBack bus + pre-fader sends (elapsed %ds)", lap()))

    -- 7. Zero all internal send gains (0.0 = -inf dB) across all source routes
    local zeroed_sends = 0
    for _, r in ipairs(input_list) do zeroed_sends = zeroed_sends + zero_all_sends(r) end
    for _, b in ipairs(group_list) do zeroed_sends = zeroed_sends + zero_all_sends(b) end
    zeroed_sends = zeroed_sends + zero_all_sends(main_mix)
    zeroed_sends = zeroed_sends + zero_all_sends(talkback)
    print(string.format("[OLMS] Zeroed %d internal sends (elapsed %ds)", zeroed_sends, lap()))

    -- 8. Create VCAs
    local vcas = s:vca_manager():create_vca(T.vcas, "VCA")
    assert(vcas:size() == T.vcas, string.format("Expected %d VCAs, got %s", T.vcas, tostring(vcas:size())))
    local vidx = 1
    for v in vcas:iter() do
        pcall(function() v:set_name(string.format("VCA %02d", vidx)) end)
        vidx = vidx + 1
    end

    -- 9. Create Mute Groups (mute-only RouteGroups)
    for i = 1, T.mgs do
        local rg = s:new_route_group(string.format("MG %02d", i))
        s:add_route_group(rg)
        rg:set_mute(true)
        rg:set_gain(false)
        rg:set_solo(false)
        rg:set_recenable(false)
        rg:set_active(true, nil)
    end

    -- 10. Activate native Ardour 9 OSC control protocol so session XML uses flat <Protocol> attributes
    enable_native_osc()

    -- All routes in the hardware-profiled tier stay active=1 (ADR-007); plugins are bypassed and sends zeroed
    s:save_state("")
    print(string.format("[OLMS] Session saved cleanly in %ds | VmRSS=%s", lap(), read_rss_kb()))
    close_session()
end

local ok, err = pcall(main)
if not ok then
    io.stderr:write("[OLMS ERROR] " .. tostring(err) .. "\n")
    error(err, 0)
end

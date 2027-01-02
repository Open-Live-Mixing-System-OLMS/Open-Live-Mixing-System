// Copyright (C) 2026 Francesco Nano
//
// This file is part of the Open Live Mixing System (OLMS).
//
// OLMS is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// Created with AI collaboration. Visit: https://openlivemixingsystem.org/
//
// OLMS reusable Open Stage Control custom module (P2-01 foundation).
// Handles:
//   - /run/olms/status.json & /etc/olms/hardware-profile.json watch (zero idle OSC storms)
//   - Mandatory Ardour 9 /set_surface handshake & reconnect resync
//   - Dynamic 8..48 ch active-tier discovery via /set_surface + /strip/name/<ssid> (zero dead strips)
//   - Bidirectional strips, buses, sends, LV2 plugins (LSP + Dragonfly), VCAs
//   - Mute Groups (MG 01..12) batching & adjacent Mono->Stereo Ch/Aux linking

"use strict";

const fs = nativeRequire("fs");
const path = nativeRequire("path");
const dgram = nativeRequire("dgram");
const childProcess = nativeRequire("child_process");
const { createAuthManager } = require("./olms-auth.js");
const { createControllerHub } = require("./olms-controllers.js");
const { createSettingsBridge } = require("./olms-settings.js");
const { createSponsorBridge } = require("./olms-sponsors.js");

const STATUS_FILE = process.env.OLMS_STATUS_FILE || "/run/olms/status.json";
const NODES_FILE = process.env.OLMS_NODES_FILE || "/run/olms/nodes.json";
const HEALTH_FILE = process.env.OLMS_HEALTH_FILE || "/run/olms/health.json";
const LATENCY_FILE = process.env.OLMS_LATENCY_FILE || "/run/olms/latency-test.json";
const HW_PROFILE_FILE = process.env.OLMS_HW_PROFILE_FILE || "/etc/olms/hardware-profile.json";
const CALIBRATION_FILE = process.env.OLMS_CALIBRATION_FILE || "/var/lib/olms/profiles/calibration.json";
const CALIBRATION_RUN_FILE = process.env.OLMS_CALIBRATION_RUN_FILE || "/run/olms/calibration.json";
const SPONSOR_PACK_DIR = process.env.OLMS_SPONSOR_PACK_DIR || "/var/lib/olms/sponsor-pack";
const ARDOUR_HOST = "127.0.0.1";
const ARDOUR_PORT = Number(process.env.OLMS_OSC_PORT || "3819");
const REPLY_PORT = Number(process.env.OLMS_WEBUI_OSC_PORT || "8000");
const AUTH_FILE = process.env.OLMS_AUTH_FILE || "/etc/olms/auth.json";
const CTRL_DIR = process.env.OLMS_CONTROLLERS_DIR || "/etc/olms/controllers";
const CTRL_PORT = Number(process.env.OLMS_CTRL_OSC_PORT || "8001");
const BIND_HOST = process.env.OLMS_WEBUI_BIND_HOST || "127.0.0.1";

// Verified on Ardour 9.11.0 (Spike 2A):
//   bank_size=0 (all strips), strip_types=255 (AT, B, V, MA, MO), feedback=159 (path-suffixed)
const ARDOUR_STRIP_TYPES = 255;
const ARDOUR_FEEDBACK = 159;

// Canonical tier table (ADR-007 / jack-routing.md)
const TIERS = {
    8:  { inputs: 8,  aux: 4,  groups: 4,  fx: 2, matrix: 2, vcas: 8,  mgs: 8  },
    16: { inputs: 16, aux: 8,  groups: 8,  fx: 4, matrix: 4, vcas: 12, mgs: 12 },
    24: { inputs: 24, aux: 8,  groups: 8,  fx: 4, matrix: 4, vcas: 12, mgs: 12 },
    32: { inputs: 32, aux: 12, groups: 12, fx: 6, matrix: 6, vcas: 12, mgs: 12 },
    40: { inputs: 40, aux: 16, groups: 16, fx: 8, matrix: 8, vcas: 12, mgs: 12 },
    48: { inputs: 48, aux: 16, groups: 16, fx: 8, matrix: 8, vcas: 12, mgs: 12 },
};

// Verified Ardour 9.11.0 mono channel-strip LV2 parameter indices (Spike 2A)
const GATE_PARAMS = {
    thresh: 23,    // Curve threshold [0..1]
    attack: 27,    // Attack [0..2000 ms]
    release: 28,   // Release [0..5000 ms]
    reduction: 30, // Reduction [0.0003..3981]
    drywet: 34,    // Dry/Wet [0..100 %]
};
const COMP_PARAMS = {
    thresh: 23,    // Attack threshold [0.001..1]
    attack: 24,    // Attack time [0..2000 ms]
    release: 26,   // Release time [0..5000 ms]
    ratio: 28,     // Ratio [1..100]
    knee: 29,      // Knee [0.0631..1]
    makeup: 32,    // Makeup gain [0.001..1000]
    drywet: 35,    // Dry/Wet [0..100 %]
};
// LSP Para EQ x8 Mono: base = 19 + band*11 (0..7)
function eqBandBase(band) {
    return 19 + Math.max(0, Math.min(7, Math.trunc(band))) * 11;
}
const EQ_OFFSET = { type: 0, mode: 1, slope: 2, solo: 3, mute: 4, freq: 5, width: 6, gain: 7, q: 8 };

const FX_CORE_HINTS = [
    "decay", "size", "predelay", "delay", "wet", "dry", "width",
    "low cut", "high cut", "feedback", "rate", "depth", "mix",
    "diffuse", "damping", "tempo", "time", "algorithm", "program",
];

// Runtime state
let statusMtime = 0;
let profileMtime = 0;
let nodesMtime = 0;
let nodesState = { self_node_id: "", self_role: "master", aoip_active: false, nodes: [] };
let remoteNodesById = new Map();
let pollTimer = null;

let engineStatus = { mode: "idle", op_state: "show", phase: "idle", ready: false, message: "Engine idle." };
let engineConnected = false;
let activeTier = 8;
let tierSpec = Object.assign({}, TIERS[8]);
let sessionName = "";
let bufferCfg = "64:3";
let consoleMode = "single"; // ADR-014: "single" | "dual"

// Route maps
let nameToSsid = {};
let ssidToMeta = {};
let pendingStrips = {};
let stripRefreshTimer = null;
let allSendsTimers = [];
const authMgr = createAuthManager(fs, AUTH_FILE);
let ctrlHub = null;
let settingsBridge = null;
let sponsorBridge = null;
let stripCache = {}; // ssid -> { fader, gainDb, mute, solo, pan, trimDb, meter }
let masterState = { fader: 0.7817, gainDb: 0.0, mute: 0, meter: -193.0 };

// Send maps: sourceSsid -> { idx: { targetSsid, targetName, fader, enable } }
let sendsBySsid = {};
// Plugin maps: ssid -> { piid: { name, active, params: { id: { name, min, max, val } } } }
let pluginsBySsid = {};
// Dynamic FX slot 1 parameter bindings: slotKey (1..8) -> paramId
let fxParamSlots = [];

// View state (server-synchronized across clients)
let currentBank = 1;
let selectedCh = 1;
let selectedGroup = 1;
let selectedFx = 1;
let selectedEqBand = 0;
let matrixSource = "main"; // "main" | "group"

// Mute Groups (1..12) and Mono->Stereo Links
let mgActive = {};
let mgMembers = {}; // mgIdx -> Set of Ch numbers (1..48)
let chLinks = {};   // pairIdx (1..24) -> bool (Ch 2k-1 <-> 2k)
let auxLinks = {};  // pairIdx (1..8) -> bool (Aux 2k-1 <-> 2k)
let linkBusy = false;

for (let i = 1; i <= 12; i++) {
    mgActive[i] = 0;
    mgMembers[i] = new Set();
}

// --- Typed OSC helpers (Ardour 9 strictly requires i for ints!) ---
function iArg(v) { return { type: "i", value: Math.trunc(Number(v) || 0) }; }
function fArg(v) { return { type: "f", value: Number(v) || 0.0 }; }
function sArg(v) { return { type: "s", value: String(v == null ? "" : v) }; }

function sendArdour(address, args) {
    if (!engineConnected) return;
    sendOsc({
        host: ARDOUR_HOST,
        port: ARDOUR_PORT,
        address: address,
        args: args || [],
    });
}

function sendArdourRaw(address, args) {
    sendOsc({
        host: ARDOUR_HOST,
        port: ARDOUR_PORT,
        address: address,
        args: args || [],
    });
}

function emitClient(clientId, address, ...vals) {
    if (!clientId) return;
    receive(address, ...vals, { clientId: clientId });
}

function emitAll(address, ...vals) {
    receive(address, ...vals);
}

function emitMasters(address, ...vals) {
    const ids = authMgr.getMasterClientIds();
    for (const cid of ids) {
        emitClient(cid, address, ...vals);
    }
}

function emitUI(address, ...vals) {
    if (
        address.startsWith("/olms/engine/") ||
        address.startsWith("/olms/tier/") ||
        address.startsWith("/olms/meta/") ||
        address === "/olms/diag/banner"
    ) {
        emitAll(address, ...vals);
        return;
    }
    emitMasters(address, ...vals);
}

function getAuthContext() {
    return {
        maxInputs: tierSpec.inputs || 48,
        maxAux: tierSpec.aux || 16,
        opState: (engineStatus && engineStatus.op_state) || "show",
        consoleMode: consoleMode,
    };
}

function pushAuthStateToClient(clientId, session, extra) {
    const pub = Object.assign(authMgr.getPublicPayload(session), extra || {});
    emitClient(clientId, "/olms/auth/state", JSON.stringify(pub));
    emitClient(clientId, "/olms/auth/authenticated", pub.authenticated ? 1 : 0);
    emitClient(clientId, "/olms/auth/role", pub.role);
    emitClient(clientId, "/olms/auth/user", pub.label || pub.username || (pub.authenticated ? "ok" : "locked"));
    emitClient(clientId, "/olms/auth/label", pub.label || pub.username || "");
    emitClient(clientId, "/olms/auth/default_passcode_warn", pub.defaultMasterWarning ? 1 : 0);
    emitClient(clientId, "/olms/auth/active_aux", pub.activeAux || 0);
    emitClient(clientId, "/olms/auth/aux_sends", JSON.stringify(pub.aux_sends));
    emitClient(clientId, "/olms/auth/visible_channels", JSON.stringify(pub.visible_channels));
    emitClient(clientId, "/olms/auth/is_master", pub.authenticated && pub.role === "master" ? 1 : 0);
    emitClient(clientId, "/olms/auth/is_musician", pub.authenticated && pub.role === "musician" ? 1 : 0);
    emitClient(clientId, "/olms/auth/need_login", pub.authenticated ? 0 : 1);
    if (pub.authenticated && pub.role === "musician" && pub.activeAux > 0) {
        pushMusicianAuxState(clientId, session, pub.activeAux);
    }
}

function pushAuthAndCtrlDiag() {
    const a = authMgr.getStats();
    const c = ctrlHub ? ctrlHub.getStatus() : { port: CTRL_PORT, profileNames: "-", peerCount: 0, peersSummary: "none", receivedCount: 0, lastEvent: "-" };
    emitMasters("/olms/auth/diag_users", `${a.userCount} in auth.json | active: ${a.activeSummary}`);
    emitMasters("/olms/auth/diag_rejected", `${a.rejectedCount}`);
    emitMasters("/olms/auth/diag_last_rejected", a.lastRejected);
    emitMasters("/olms/auth/diag_error", a.authError || "OK");
    emitMasters("/olms/ctrl/diag_port", `UDP ${c.bindHost || BIND_HOST}:${c.port}`);
    emitMasters("/olms/ctrl/diag_profiles", c.profileNames);
    emitMasters("/olms/ctrl/diag_peers", `${c.peerCount} (${c.peersSummary})`);
    emitMasters("/olms/ctrl/diag_rx", `${c.receivedCount}`);
    emitMasters("/olms/ctrl/diag_last_event", c.lastEvent);
}

function pushMusicianAuxState(clientId, session, auxId) {
    if (!session || !session.authenticated) return;
    if (session.role === "musician" && !session.aux_sends.includes(auxId)) return;
    const auxSsid = ssidOf(auxName(auxId));
    const ast = auxSsid != null ? ensureStripState(auxSsid) : { fader: 0, mute: 0 };
    emitClient(clientId, `/olms/mon/aux/${auxId}/fader`, ast.fader);
    emitClient(clientId, `/olms/mon/aux/${auxId}/mute`, ast.mute);
    const vis = session.role === "musician" && session.visible_channels.length > 0
        ? session.visible_channels
        : null;
    for (let ch = 1; ch <= tierSpec.inputs; ch++) {
        if (vis && !vis.includes(ch)) continue;
        const chSsid = ssidOf(chName(ch));
        const sendIdx = chSsid != null ? findSendIdxByTarget(chSsid, auxName(auxId)) : null;
        const sObj = sendIdx != null ? sendsBySsid[chSsid][sendIdx] : null;
        emitClient(clientId, `/olms/mon/aux/${auxId}/ch/${ch}/fader`, sObj ? sObj.fader : 0);
        emitClient(clientId, `/olms/mon/aux/${auxId}/ch/${ch}/enable`, sObj ? sObj.enable : 0);
    }
}

function broadcastAuxUpdateToAuthorized(auxId, chId, field, value) {
    for (const s of authMgr.getAllSessions()) {
        if (!s.authenticated) continue;
        if (s.role === "musician") {
            if (!s.aux_sends.includes(auxId)) continue;
            if (chId != null && s.visible_channels.length > 0 && !s.visible_channels.includes(chId)) continue;
        }
        if (chId != null) {
            emitClient(s.clientId, `/olms/mon/aux/${auxId}/ch/${chId}/${field}`, value);
        } else {
            emitClient(s.clientId, `/olms/mon/aux/${auxId}/${field}`, value);
        }
    }
    if (ctrlHub) {
        const addr = chId != null
            ? `/olms/ext/aux/${auxId}/ch/${chId}/${field}`
            : `/olms/ext/aux/${auxId}/${field}`;
        const arg = field === "fader" ? fArg(value) : iArg(value ? 1 : 0);
        ctrlHub.broadcastFeedback(addr, [arg], { auxId, chId });
    }
}

function clearAllSendsTimers() {
    for (const t of allSendsTimers) clearTimeout(t);
    allSendsTimers = [];
}

function queryAllInputSendsStaggered() {
    clearAllSendsTimers();
    if (!engineConnected) return;
    let delay = 0;
    for (let ch = 1; ch <= tierSpec.inputs; ch++) {
        const ssid = ssidOf(chName(ch));
        if (ssid == null) continue;
        const t = setTimeout(() => {
            if (engineConnected) sendArdour("/strip/sends", [iArg(ssid)]);
        }, delay);
        allSendsTimers.push(t);
        delay += 15;
    }
}

// Ardour fader position (0..1) <-> dB approximation (matches Ardour gain curve closely)
function dbToFader(db) {
    if (db <= -190) return 0.0;
    if (db >= 6.0) return 1.0;
    // Matches Ardour 9 slider curve: 0.7817 @ 0 dB, 0.50 @ -10.47 dB, 1.0 @ +6 dB
    const g = Math.pow(10.0, db / 20.0);
    return Math.max(0.0, Math.min(1.0, Math.pow(g / 1.995262, 0.356)));
}

function getArgVal(args, idx, fallback) {
    if (!Array.isArray(args) || idx >= args.length || args[idx] == null) return fallback;
    const a = args[idx];
    return typeof a === "object" && "value" in a ? a.value : a;
}

function readJsonSafe(filePath) {
    try {
        return JSON.parse(fs.readFileSync(filePath, "utf8"));
    } catch (_) {
        return null;
    }
}

function getMtime(filePath) {
    try {
        return fs.statSync(filePath).mtimeMs;
    } catch (_) {
        return 0;
    }
}

function ensureStripState(ssid) {
    if (!stripCache[ssid]) {
        stripCache[ssid] = { fader: 0.7817, gainDb: 0.0, mute: 0, solo: 0, pan: 0.5, trimDb: 0.0, meter: -193.0 };
    }
    return stripCache[ssid];
}

function ssidOf(name) {
    return Object.prototype.hasOwnProperty.call(nameToSsid, name) ? nameToSsid[name] : null;
}

function pad2(n) {
    return n < 10 ? "0" + n : String(n);
}

function chName(n) { return "Ch " + pad2(n); }
function auxName(n) { return "Aux " + pad2(n); }
function grpName(n) { return "Group " + pad2(n); }
function fxName(n) { return "FX " + pad2(n); }
function mtxName(n) { return "Matrix " + pad2(n); }
function vcaName(n) { return "VCA " + pad2(n); }

// --- Tier & Banner Broadcast ---
function pushTierState() {
    const banks = Math.max(1, Math.floor(tierSpec.inputs / 8));
    if (currentBank > banks) currentBank = 1;
    if (selectedCh > tierSpec.inputs) selectedCh = 1;
    if (selectedGroup > tierSpec.groups) selectedGroup = 1;
    if (selectedFx > tierSpec.fx) selectedFx = 1;

    emitUI("/olms/tier/active", activeTier);
    emitUI("/olms/tier/inputs", tierSpec.inputs);
    emitUI("/olms/tier/banks", banks);
    emitUI("/olms/tier/aux", tierSpec.aux);
    emitUI("/olms/tier/groups", tierSpec.groups);
    emitUI("/olms/tier/fx", tierSpec.fx);
    emitUI("/olms/tier/matrix", tierSpec.matrix);
    emitUI("/olms/tier/vcas", tierSpec.vcas);
    emitUI("/olms/tier/mgs", tierSpec.mgs);
    emitUI("/olms/meta/session", sessionName || "-");
    emitUI("/olms/meta/buffer", bufferCfg || "-");
    emitUI("/olms/meta/summary", `Tier ${activeTier}ch | ${tierSpec.aux} Aux | ${tierSpec.groups} Grp | ${tierSpec.fx} FX | ${tierSpec.matrix} Mtx | ${tierSpec.vcas} VCA | ${tierSpec.mgs} MG`);
    emitUI("/olms/bank", currentBank);
    emitUI("/olms/select/ch", selectedCh);
    emitUI("/olms/select/group", selectedGroup);
    emitUI("/olms/select/fx", selectedFx);
    emitUI("/olms/select/eq_band", selectedEqBand);
    emitUI("/olms/select/matrix_src", matrixSource === "group" ? 1 : 0);
}

function pushEngineBanner() {
    const ready = Boolean(engineStatus && engineStatus.ready);
    const mode = (engineStatus && engineStatus.mode) || "idle";
    const op = (engineStatus && engineStatus.op_state) || "show";
    const msg = (engineStatus && engineStatus.message) || (ready ? "Engine READY" : "Engine idle");
    emitUI("/olms/engine/mode", mode.toUpperCase());
    emitUI("/olms/engine/op_state", op.toUpperCase());
    emitUI("/olms/engine/ready", ready ? 1 : 0);
    emitUI("/olms/engine/idle", ready ? 0 : 1);
    emitUI("/olms/engine/state_text", ready ? `READY [${mode}/${op}]` : `IDLE [${mode}]`);
    emitUI("/olms/diag/banner", ready ? "" : `ENGINE IDLE — ${msg} (zero OSC retries active)`);
}

function applyProfileFromDisk(force) {
    const mt = getMtime(HW_PROFILE_FILE);
    if (!force && mt === profileMtime) return;
    profileMtime = mt;
    const prof = readJsonSafe(HW_PROFILE_FILE);
    if (!prof || !prof.active_profile) return;
    const t = Number(prof.active_profile.tier || 8);
    if (TIERS[t]) {
        activeTier = t;
        tierSpec = Object.assign({}, TIERS[t]);
    }
    sessionName = String(prof.active_profile.session_name || sessionName || "");
    bufferCfg = String(prof.active_profile.buffer || bufferCfg || "");
    pushTierState();
}

function detectTierFromStrips() {
    let maxCh = 0, maxAux = 0, maxGrp = 0, maxFx = 0, maxMtx = 0, maxVca = 0;
    for (const name of Object.keys(nameToSsid)) {
        let m;
        if ((m = name.match(/^Ch (\d+)$/))) maxCh = Math.max(maxCh, Number(m[1]));
        else if ((m = name.match(/^Aux (\d+)$/))) maxAux = Math.max(maxAux, Number(m[1]));
        else if ((m = name.match(/^Group (\d+)$/))) maxGrp = Math.max(maxGrp, Number(m[1]));
        else if ((m = name.match(/^FX (\d+)$/))) maxFx = Math.max(maxFx, Number(m[1]));
        else if ((m = name.match(/^Matrix (\d+)$/))) maxMtx = Math.max(maxMtx, Number(m[1]));
        else if ((m = name.match(/^VCA (\d+)$/))) maxVca = Math.max(maxVca, Number(m[1]));
    }
    if (maxCh > 0) {
        const tierKey = TIERS[maxCh] ? maxCh : activeTier;
        activeTier = tierKey;
        tierSpec = {
            inputs: maxCh,
            aux: maxAux || (TIERS[tierKey] && TIERS[tierKey].aux) || 4,
            groups: maxGrp || (TIERS[tierKey] && TIERS[tierKey].groups) || 4,
            fx: maxFx || (TIERS[tierKey] && TIERS[tierKey].fx) || 2,
            matrix: maxMtx || (TIERS[tierKey] && TIERS[tierKey].matrix) || 2,
            vcas: maxVca || (TIERS[tierKey] && TIERS[tierKey].vcas) || 8,
            mgs: Math.max(tierSpec.mgs || 8, maxCh <= 8 ? 8 : 12),
        };
    }
}

// --- Ardour 9 /set_surface Handshake & Refresh ---
function scheduleStripDiscoveryFinalize() {
    if (stripRefreshTimer) clearTimeout(stripRefreshTimer);
    stripRefreshTimer = setTimeout(() => {
        stripRefreshTimer = null;
        detectTierFromStrips();
        pushTierState();
        pushActiveBank();
        pushAllCachedRoutes();
        querySelectedChannelDetails();
        queryAllInputSendsStaggered();
    }, 250);
}

function performHandshake() {
    if (!engineConnected) return;
    // Register reply port + feedback bitmask (Ardour 9 automatically pushes all
    // /strip/name/<ssid> and state via valid OSC paths — avoids /strip/list #reply
    // which osc.js misreads as a #bundle header).
    sendArdourRaw("/set_surface", [
        iArg(0),
        iArg(ARDOUR_STRIP_TYPES),
        iArg(ARDOUR_FEEDBACK),
        iArg(0),
        iArg(0),
        iArg(0),
        iArg(REPLY_PORT),
    ]);
    sendArdourRaw("/set_surface/feedback", [iArg(ARDOUR_FEEDBACK)]);
    scheduleStripDiscoveryFinalize();
}

function querySelectedChannelDetails() {
    if (!engineConnected) return;
    const chSsid = ssidOf(chName(selectedCh));
    if (chSsid != null) {
        sendArdour("/strip/sends", [iArg(chSsid)]);
        sendArdour("/strip/plugin/list", [iArg(chSsid)]);
        sendArdour("/strip/plugin/descriptor", [iArg(chSsid), iArg(1)]);
        sendArdour("/strip/plugin/descriptor", [iArg(chSsid), iArg(2)]);
        sendArdour("/strip/plugin/descriptor", [iArg(chSsid), iArg(3)]);
    }
    const matSsid = matrixSource === "group" ? ssidOf(grpName(selectedGroup)) : ssidOf("Main Mix");
    if (matSsid != null) {
        sendArdour("/strip/sends", [iArg(matSsid)]);
    }
    const tbSsid = ssidOf("TalkBack");
    if (tbSsid != null) {
        sendArdour("/strip/sends", [iArg(tbSsid)]);
    }
    const fxSsid = ssidOf(fxName(selectedFx));
    if (fxSsid != null) {
        sendArdour("/strip/plugin/list", [iArg(fxSsid)]);
        sendArdour("/strip/plugin/descriptor", [iArg(fxSsid), iArg(1)]);
    }
}


// --- P3-01 Step 5B: Dynamic Multi-Node Discovery & Master OSC Proxy ---
function defaultOscPortForRole(role) {
    if (role === "master" || role === "slave-stagebox") return 3819;
    if (role === "plugin-rack") return 8098;
    return 0;
}

function pushNodesTelemetry() {
    const list = Array.isArray(nodesState.nodes) ? nodesState.nodes : [];
    const online = list.filter((n) => n && (n.state === "online" || n.state === "discovered")).length;
    const summary = list.length > 0
        ? list.map((n) => `${n.node_id}:${n.role}(${n.state})`).join(" | ")
        : "single-node";
    emitMasters("/olms/nodes/count", online);
    emitMasters("/olms/nodes/summary", summary);
    emitMasters("/olms/nodes/json", JSON.stringify(nodesState));
}

function checkNodesFile(force) {
    const mt = getMtime(NODES_FILE);
    if (mt === 0) {
        if (force || nodesMtime !== 0) {
            nodesMtime = 0;
            nodesState = { self_node_id: "", self_role: "master", aoip_active: false, nodes: [] };
            remoteNodesById = new Map();
            pushNodesTelemetry();
        }
        return;
    }
    if (!force && mt === nodesMtime) return;
    const data = readJsonSafe(NODES_FILE);
    if (!data || typeof data !== "object") return;
    nodesMtime = mt;
    const list = Array.isArray(data.nodes) ? data.nodes : [];
    nodesState = {
        updated_at: Number(data.updated_at || 0),
        self_node_id: String(data.self_node_id || ""),
        self_role: String(data.self_role || "master"),
        aoip_active: Boolean(data.aoip_active),
        nodes: list,
    };
    const nextMap = new Map();
    for (const n of list) {
        if (!n || !n.node_id) continue;
        nextMap.set(String(n.node_id), n);
    }
    remoteNodesById = nextMap;
    pushNodesTelemetry();
}

function resolveRemoteNode(nodeId) {
    if (!nodeId || nodeId.includes("..") || !/^[A-Za-z0-9._-]+$/.test(nodeId)) {
        return { ok: false, reason: "invalid_node_id" };
    }
    checkNodesFile(false);
    if (nodesState.self_node_id && nodeId === nodesState.self_node_id) {
        return { ok: false, reason: "node_self_loop" };
    }
    const entry = remoteNodesById.get(nodeId);
    if (!entry) return { ok: false, reason: "node_not_found" };
    if (entry.state !== "online" && entry.state !== "discovered") {
        return { ok: false, reason: "node_offline" };
    }
    const ip = String(entry.ip || "").trim();
    if (!ip || ip === "0.0.0.0" || ip === "::") {
        return { ok: false, reason: "node_invalid_endpoint" };
    }
    const rawPort = entry.osc_port != null ? Number(entry.osc_port) : defaultOscPortForRole(entry.role);
    const oscPort = Number.isInteger(rawPort) && rawPort > 0 ? rawPort : 0;
    if (oscPort <= 0) {
        return { ok: false, reason: "node_invalid_endpoint" };
    }
    return { ok: true, ip, osc_port: oscPort, role: String(entry.role || "") };
}

function checkStatusFile(force) {
    const mt = getMtime(STATUS_FILE);
    if (!force && mt === statusMtime) return;
    statusMtime = mt;
    const data = readJsonSafe(STATUS_FILE);
    if (data && typeof data === "object") {
        engineStatus = data;
    } else {
        engineStatus = { mode: "idle", op_state: "show", phase: "idle", ready: false, message: "Waiting for OLMS engine..." };
    }

    const wasConnected = engineConnected;
    const nowReady = Boolean(engineStatus.ready);
    engineConnected = nowReady;
    pushEngineBanner();
    if (settingsBridge) settingsBridge.onStatusChanged();

    if (nowReady && !wasConnected) {
        console.log("(OLMS) Engine ready -> running Ardour 9 /set_surface handshake");
        performHandshake();
    } else if (!nowReady && wasConnected) {
        console.log("(OLMS) Engine idle -> clearing route map (zero OSC retry storms)");
        nameToSsid = {};
        ssidToMeta = {};
        sendsBySsid = {};
        pluginsBySsid = {};
        stripCache = {};
        clearAllSendsTimers();
    }
}

// --- View Push Helpers ---
function pushBankSlot(slot) {
    const chNum = (currentBank - 1) * 8 + slot;
    const valid = chNum <= tierSpec.inputs;
    const name = valid ? chName(chNum) : "---";
    const ssid = valid ? ssidOf(name) : null;
    const st = ssid != null ? ensureStripState(ssid) : null;
    emitUI(`/olms/ch/${slot}/name`, name);
    emitUI(`/olms/ch/${slot}/num`, valid ? chNum : 0);
    emitUI(`/olms/ch/${slot}/selected`, chNum === selectedCh ? 1 : 0);
    emitUI(`/olms/ch/${slot}/fader`, st ? st.fader : 0);
    emitUI(`/olms/ch/${slot}/db`, st ? `${st.gainDb.toFixed(1)} dB` : "-");
    emitUI(`/olms/ch/${slot}/mute`, st ? st.mute : 0);
    emitUI(`/olms/ch/${slot}/solo`, st ? st.solo : 0);
    emitUI(`/olms/ch/${slot}/pan`, st ? st.pan : 0.5);
    emitUI(`/olms/ch/${slot}/trim`, st ? st.trimDb : 0);
    emitUI(`/olms/ch/${slot}/meter`, st ? st.meter : -193);

    // Update MG membership readout for this bank slot
    for (let mg = 1; mg <= 12; mg++) {
        emitUI(`/olms/mg/${mg}/member/${slot}`, valid && mgMembers[mg].has(chNum) ? 1 : 0);
    }
}

function pushActiveBank() {
    for (let slot = 1; slot <= 8; slot++) pushBankSlot(slot);
    for (let pair = 1; pair <= 4; pair++) {
        const globalPair = (currentBank - 1) * 4 + pair;
        emitUI(`/olms/link/ch/${pair}`, chLinks[globalPair] ? 1 : 0);
        const a = (currentBank - 1) * 8 + (pair * 2 - 1);
        emitUI(`/olms/link/ch/${pair}/label`, `Ch${pad2(a)}-${pad2(a + 1)}`);
    }
}

function pushRouteToUI(name, st) {
    let m;
    if ((m = name.match(/^Ch (\d+)$/))) {
        const ch = Number(m[1]);
        const bankStart = (currentBank - 1) * 8 + 1;
        if (ch >= bankStart && ch < bankStart + 8) {
            const slot = ch - bankStart + 1;
            emitUI(`/olms/ch/${slot}/fader`, st.fader);
            emitUI(`/olms/ch/${slot}/db`, `${st.gainDb.toFixed(1)} dB`);
            emitUI(`/olms/ch/${slot}/mute`, st.mute);
            emitUI(`/olms/ch/${slot}/solo`, st.solo);
            emitUI(`/olms/ch/${slot}/pan`, st.pan);
            emitUI(`/olms/ch/${slot}/trim`, st.trimDb);
            emitUI(`/olms/ch/${slot}/meter`, st.meter);
            if (ctrlHub) {
                ctrlHub.broadcastFeedback(`/olms/ext/ch/${slot}/fader`, [fArg(st.fader)]);
                ctrlHub.broadcastFeedback(`/olms/ext/ch/${slot}/mute`, [iArg(st.mute)]);
                ctrlHub.broadcastFeedback(`/olms/ext/ch/${slot}/solo`, [iArg(st.solo)]);
            }
        }
    } else if ((m = name.match(/^Aux (\d+)$/))) {
        const idx = Number(m[1]);
        emitUI(`/olms/aux/${idx}/fader`, st.fader);
        emitUI(`/olms/aux/${idx}/mute`, st.mute);
        emitUI(`/olms/aux/${idx}/solo`, st.solo);
        emitUI(`/olms/aux/${idx}/meter`, st.meter);
        broadcastAuxUpdateToAuthorized(idx, null, "fader", st.fader);
        broadcastAuxUpdateToAuthorized(idx, null, "mute", st.mute);
    } else if ((m = name.match(/^Group (\d+)$/))) {
        const idx = Number(m[1]);
        emitUI(`/olms/group/${idx}/fader`, st.fader);
        emitUI(`/olms/group/${idx}/mute`, st.mute);
        emitUI(`/olms/group/${idx}/solo`, st.solo);
        emitUI(`/olms/group/${idx}/meter`, st.meter);
    } else if ((m = name.match(/^FX (\d+)$/))) {
        const idx = Number(m[1]);
        emitUI(`/olms/fx/${idx}/fader`, st.fader);
        emitUI(`/olms/fx/${idx}/mute`, st.mute);
        emitUI(`/olms/fx/${idx}/solo`, st.solo);
        emitUI(`/olms/fx/${idx}/meter`, st.meter);
    } else if ((m = name.match(/^Matrix (\d+)$/))) {
        const idx = Number(m[1]);
        emitUI(`/olms/matrix/${idx}/fader`, st.fader);
        emitUI(`/olms/matrix/${idx}/mute`, st.mute);
        emitUI(`/olms/matrix/${idx}/solo`, st.solo);
        emitUI(`/olms/matrix/${idx}/meter`, st.meter);
    } else if ((m = name.match(/^VCA (\d+)$/))) {
        const idx = Number(m[1]);
        emitUI(`/olms/vca/${idx}/fader`, st.fader);
        emitUI(`/olms/vca/${idx}/mute`, st.mute);
    } else if (name === "Main Mix") {
        emitUI("/olms/sys/main/fader", st.fader);
        emitUI("/olms/sys/main/mute", st.mute);
        emitUI("/olms/sys/main/meter", st.meter);
    } else if (name === "Master") {
        emitUI("/olms/sys/master/fader", st.fader);
        emitUI("/olms/sys/master/mute", st.mute);
        emitUI("/olms/sys/master/meter", st.meter);
        if (ctrlHub) {
            ctrlHub.broadcastFeedback("/olms/ext/master/fader", [fArg(st.fader)]);
            ctrlHub.broadcastFeedback("/olms/ext/master/mute", [iArg(st.mute)]);
        }
    } else if (name === "TalkBack") {
        emitUI("/olms/sys/talkback/fader", st.fader);
        emitUI("/olms/sys/talkback/mute", st.mute);
        emitUI("/olms/sys/talkback/meter", st.meter);
    } else if (name === "Monitor") {
        emitUI("/olms/sys/monitor/fader", st.fader);
        emitUI("/olms/sys/monitor/mute", st.mute);
        emitUI("/olms/sys/monitor/meter", st.meter);
    }
}

function pushAllCachedRoutes() {
    pushRouteToUI("Master", masterState);
    for (const [name, ssid] of Object.entries(nameToSsid)) {
        if (name === "Master") continue;
        if (stripCache[ssid]) pushRouteToUI(name, stripCache[ssid]);
    }
    for (let i = 1; i <= 8; i++) emitUI(`/olms/link/aux/${i}`, auxLinks[i] ? 1 : 0);
    for (let i = 1; i <= 12; i++) emitUI(`/olms/mg/${i}/active`, mgActive[i] ? 1 : 0);
}

function pushSendsToUI() {
    const chSsid = ssidOf(chName(selectedCh));
    if (chSsid != null && sendsBySsid[chSsid]) {
        const map = sendsBySsid[chSsid];
        for (const info of Object.values(map)) {
            let m;
            if ((m = info.targetName.match(/^Aux (\d+)$/))) {
                const i = Number(m[1]);
                emitUI(`/olms/send/ch_aux/${i}/fader`, info.fader);
                emitUI(`/olms/send/ch_aux/${i}/enable`, info.enable);
            } else if ((m = info.targetName.match(/^FX (\d+)$/))) {
                const i = Number(m[1]);
                emitUI(`/olms/send/ch_fx/${i}/fader`, info.fader);
                emitUI(`/olms/send/ch_fx/${i}/enable`, info.enable);
            }
        }
    }
    const matSsid = matrixSource === "group" ? ssidOf(grpName(selectedGroup)) : ssidOf("Main Mix");
    if (matSsid != null && sendsBySsid[matSsid]) {
        for (const info of Object.values(sendsBySsid[matSsid])) {
            const m = info.targetName.match(/^Matrix (\d+)$/);
            if (m) {
                const i = Number(m[1]);
                emitUI(`/olms/send/matrix/${i}/fader`, info.fader);
                emitUI(`/olms/send/matrix/${i}/enable`, info.enable);
            }
        }
    }

    const tbSsid = ssidOf("TalkBack");
    if (tbSsid != null && sendsBySsid[tbSsid]) {
        for (const info of Object.values(sendsBySsid[tbSsid])) {
            let m;
            if ((m = info.targetName.match(/^Aux (\d+)$/))) {
                emitUI(`/olms/tb/send/aux/${Number(m[1])}/enable`, info.enable ? 1 : 0);
            } else if ((m = info.targetName.match(/^Matrix (\d+)$/))) {
                emitUI(`/olms/tb/send/matrix/${Number(m[1])}/enable`, info.enable ? 1 : 0);
            }
        }
    }
}

function pushChPluginParams() {
    const chSsid = ssidOf(chName(selectedCh));
    const pl = chSsid != null ? pluginsBySsid[chSsid] : null;
    if (!pl) return;

    if (pl[1]) {
        emitUI("/olms/plugin/gate/active", pl[1].active ? 1 : 0);
        emitUI("/olms/plugin/gate/name", pl[1].name || "LSP Gate Mono");
        for (const [key, pid] of Object.entries(GATE_PARAMS)) {
            if (pl[1].params[pid]) emitUI(`/olms/plugin/gate/${key}`, pl[1].params[pid].val);
        }
    }
    if (pl[2]) {
        emitUI("/olms/plugin/eq/active", pl[2].active ? 1 : 0);
        emitUI("/olms/plugin/eq/name", pl[2].name || "LSP Para EQ x8 Mono");
        const base = eqBandBase(selectedEqBand);
        if (pl[2].params[base + EQ_OFFSET.type]) emitUI("/olms/plugin/eq/band_type", pl[2].params[base + EQ_OFFSET.type].val);
        if (pl[2].params[base + EQ_OFFSET.mute]) emitUI("/olms/plugin/eq/band_mute", pl[2].params[base + EQ_OFFSET.mute].val);
        if (pl[2].params[base + EQ_OFFSET.freq]) emitUI("/olms/plugin/eq/band_freq", pl[2].params[base + EQ_OFFSET.freq].val);
        if (pl[2].params[base + EQ_OFFSET.gain]) emitUI("/olms/plugin/eq/band_gain", pl[2].params[base + EQ_OFFSET.gain].val);
        if (pl[2].params[base + EQ_OFFSET.q]) emitUI("/olms/plugin/eq/band_q", pl[2].params[base + EQ_OFFSET.q].val);
    }
    if (pl[3]) {
        emitUI("/olms/plugin/comp/active", pl[3].active ? 1 : 0);
        emitUI("/olms/plugin/comp/name", pl[3].name || "LSP Compressor Mono");
        for (const [key, pid] of Object.entries(COMP_PARAMS)) {
            if (pl[3].params[pid]) emitUI(`/olms/plugin/comp/${key}`, pl[3].params[pid].val);
        }
    }
}

function pushFxPluginParams() {
    const fxSsid = ssidOf(fxName(selectedFx));
    const p = fxSsid != null && pluginsBySsid[fxSsid] ? pluginsBySsid[fxSsid][1] : null;
    if (!p) return;
    emitUI("/olms/plugin/fx/active", p.active ? 1 : 0);
    emitUI("/olms/plugin/fx/name", `${fxName(selectedFx)}: ${p.name || "Empty"}`);

    // Pick up to 8 meaningful writable parameters from real /strip/plugin/descriptor
    const entries = Object.entries(p.params)
        .map(([id, meta]) => Object.assign({ id: Number(id) }, meta))
        .filter((e) => e.flags & 128);
    const ranked = entries.filter((e) =>
        FX_CORE_HINTS.some((h) => String(e.name).toLowerCase().includes(h))
    );
    const chosen = (ranked.length >= 4 ? ranked : entries).slice(0, 8);
    fxParamSlots = chosen.map((c) => c.id);

    for (let i = 0; i < 8; i++) {
        const slot = i + 1;
        if (chosen[i]) {
            emitUI(`/olms/plugin/fx/p/${slot}/label`, `${chosen[i].name} [${chosen[i].min}..${chosen[i].max}]`);
            emitUI(`/olms/plugin/fx/p/${slot}/val`, chosen[i].val);
            emitUI(`/olms/plugin/fx/p/${slot}/min`, chosen[i].min);
            emitUI(`/olms/plugin/fx/p/${slot}/max`, chosen[i].max);
            emitUI(`/olms/plugin/fx/p/${slot}/vis`, 1);
        } else {
            emitUI(`/olms/plugin/fx/p/${slot}/label`, "-");
            emitUI(`/olms/plugin/fx/p/${slot}/vis`, 0);
        }
    }
}

function syncClientAll() {
    pushEngineBanner();
    pushTierState();
    pushActiveBank();
    pushAllCachedRoutes();
    pushSendsToUI();
    pushChPluginParams();
    pushFxPluginParams();
    if (settingsBridge) settingsBridge.pushAll();
    if (sponsorBridge) sponsorBridge.pushAll();
    pushNodesTelemetry();
}

// --- Paired Mono->Stereo Link Helpers ---
function getLinkedChPartner(chNum) {
    const pairIdx = Math.ceil(chNum / 2);
    if (!chLinks[pairIdx]) return null;
    const partner = chNum % 2 === 1 ? chNum + 1 : chNum - 1;
    return partner >= 1 && partner <= tierSpec.inputs ? partner : null;
}

function getLinkedAuxPartner(auxNum) {
    const pairIdx = Math.ceil(auxNum / 2);
    if (!auxLinks[pairIdx]) return null;
    const partner = auxNum % 2 === 1 ? auxNum + 1 : auxNum - 1;
    return partner >= 1 && partner <= tierSpec.aux ? partner : null;
}

function findSendIdxByTarget(srcSsid, targetName) {
    const map = sendsBySsid[srcSsid];
    if (!map) return null;
    for (const [idx, info] of Object.entries(map)) {
        if (info.targetName === targetName) return Number(idx);
    }
    return null;
}

function sendStripControl(routeName, control, value, allowLink) {
    if (routeName === "Master") {
        if (control === "fader") {
            const fv = Math.max(0.0, Math.min(1.0, Number(value) || 0.0));
            sendArdour("/master/fader", [fArg(fv)]);
            masterState.fader = fv;
        } else if (control === "mute") {
            const iv = value ? 1 : 0;
            sendArdour("/master/mute", [iArg(iv)]);
            masterState.mute = iv;
        }
        pushRouteToUI("Master", masterState);
        return;
    }
    const ssid = ssidOf(routeName);
    if (ssid == null) return;
    if (control === "fader") {
        sendArdour("/strip/fader", [iArg(ssid), fArg(value)]);
        ensureStripState(ssid).fader = Number(value);
    } else if (control === "mute") {
        const iv = value ? 1 : 0;
        sendArdour("/strip/mute", [iArg(ssid), iArg(iv)]);
        ensureStripState(ssid).mute = iv;
    } else if (control === "solo") {
        const iv = value ? 1 : 0;
        sendArdour("/strip/solo", [iArg(ssid), iArg(iv)]);
        ensureStripState(ssid).solo = iv;
    } else if (control === "pan") {
        sendArdour("/strip/pan_stereo_position", [iArg(ssid), fArg(value)]);
        ensureStripState(ssid).pan = Number(value);
    } else if (control === "trim") {
        sendArdour("/strip/trimdB", [iArg(ssid), fArg(value)]);
        ensureStripState(ssid).trimDb = Number(value);
    }
    pushRouteToUI(routeName, ensureStripState(ssid));

    if (allowLink && !linkBusy && (control === "fader" || control === "mute" || control === "solo")) {
        let m;
        let partnerName = null;
        if ((m = routeName.match(/^Ch (\d+)$/))) {
            const p = getLinkedChPartner(Number(m[1]));
            if (p != null) partnerName = chName(p);
        } else if ((m = routeName.match(/^Aux (\d+)$/))) {
            const p = getLinkedAuxPartner(Number(m[1]));
            if (p != null) partnerName = auxName(p);
        }
        if (partnerName) {
            linkBusy = true;
            try { sendStripControl(partnerName, control, value, false); }
            finally { linkBusy = false; }
        }
    }
}

function sendRouteSend(srcSsid, targetName, field, value) {
    const idx = findSendIdxByTarget(srcSsid, targetName);
    if (idx == null) return;
    if (field === "fader") {
        sendArdour("/strip/send/fader", [iArg(srcSsid), iArg(idx), fArg(value)]);
        sendsBySsid[srcSsid][idx].fader = Number(value);
    } else {
        const iv = value ? 1 : 0;
        sendArdour("/strip/send/enable", [iArg(srcSsid), iArg(idx), iArg(iv)]);
        sendsBySsid[srcSsid][idx].enable = iv;
    }

    // Propagate Aux sends across linked Aux pairs & linked Ch pairs
    const srcMeta = ssidToMeta[srcSsid];
    if (!linkBusy) {
        linkBusy = true;
        try {
            const am = targetName.match(/^Aux (\d+)$/);
            if (am) {
                const partnerAux = getLinkedAuxPartner(Number(am[1]));
                if (partnerAux != null) {
                    const pName = auxName(partnerAux);
                    const pIdx = findSendIdxByTarget(srcSsid, pName);
                    if (pIdx != null) {
                        if (field === "fader") {
                            sendArdour("/strip/send/fader", [iArg(srcSsid), iArg(pIdx), fArg(value)]);
                            sendsBySsid[srcSsid][pIdx].fader = Number(value);
                        } else {
                            const iv = value ? 1 : 0;
                            sendArdour("/strip/send/enable", [iArg(srcSsid), iArg(pIdx), iArg(iv)]);
                            sendsBySsid[srcSsid][pIdx].enable = iv;
                        }
                    }
                }
            }
            if (srcMeta && srcMeta.name) {
                const cm = srcMeta.name.match(/^Ch (\d+)$/);
                if (cm) {
                    const partnerCh = getLinkedChPartner(Number(cm[1]));
                    if (partnerCh != null) {
                        const pSsid = ssidOf(chName(partnerCh));
                        if (pSsid != null) {
                            sendArdour(field === "fader" ? "/strip/send/fader" : "/strip/send/enable",
                                field === "fader" ? [iArg(pSsid), iArg(idx), fArg(value)] : [iArg(pSsid), iArg(idx), iArg(value ? 1 : 0)]);
                        }
                    }
                }
            }
        } finally {
            linkBusy = false;
        }
    }
    if (srcMeta && srcMeta.name) {
        const cm2 = srcMeta.name.match(/^Ch (\d+)$/);
        const am2 = targetName.match(/^Aux (\d+)$/);
        if (cm2 && am2) {
            broadcastAuxUpdateToAuthorized(Number(am2[1]), Number(cm2[1]), field, field === "fader" ? Number(value) : (value ? 1 : 0));
        }
    }
    pushSendsToUI();
}

function setPluginActive(ssid, piid, active) {
    if (ssid == null) return;
    const iv = active ? 1 : 0;
    const addr = iv ? "/strip/plugin/activate" : "/strip/plugin/deactivate";
    sendArdour(addr, [iArg(ssid), iArg(piid)]);
    if (!pluginsBySsid[ssid]) pluginsBySsid[ssid] = {};
    if (!pluginsBySsid[ssid][piid]) pluginsBySsid[ssid][piid] = { name: "", active: 0, params: {} };
    pluginsBySsid[ssid][piid].active = iv;
    if (ssid === ssidOf(chName(selectedCh))) {
        const key = piid === 1 ? "gate" : piid === 2 ? "eq" : piid === 3 ? "comp" : null;
        if (key) emitUI(`/olms/plugin/${key}/active`, iv);
    }
    if (ssid === ssidOf(fxName(selectedFx)) && piid === 1) {
        emitUI("/olms/plugin/fx/active", iv);
    }
    sendArdour("/strip/plugin/list", [iArg(ssid)]);
}

function setPluginParam(ssid, piid, paramId, value) {
    if (ssid == null || paramId == null) return;
    sendArdour("/strip/plugin/parameter", [iArg(ssid), iArg(piid), iArg(paramId), fArg(value)]);
    if (pluginsBySsid[ssid] && pluginsBySsid[ssid][piid] && pluginsBySsid[ssid][piid].params[paramId]) {
        pluginsBySsid[ssid][piid].params[paramId].val = Number(value);
    }
}

function triggerMuteGroup(mgIdx, state) {
    const iv = state ? 1 : 0;
    mgActive[mgIdx] = iv;
    emitUI(`/olms/mg/${mgIdx}/active`, iv);
    const members = mgMembers[mgIdx];
    if (!members) return;
    for (const ch of members) {
        sendStripControl(chName(ch), "mute", iv, true);
    }
}

// --- Incoming Ardour OSC Processing ---
function handleStripField(field, ssid, val) {
    const st = ensureStripState(ssid);
    if (field === "name" && typeof val === "string") {
        const clean = val.trim();
        if (clean) {
            const old = ssidToMeta[ssid];
            if (old && old.name && old.name !== clean && nameToSsid[old.name] === ssid) {
                delete nameToSsid[old.name];
            }
            ssidToMeta[ssid] = Object.assign({}, old || { ssid: ssid }, { name: clean, ssid: ssid });
            nameToSsid[clean] = ssid;
            scheduleStripDiscoveryFinalize();
        }
        return;
    }
    const meta = ssidToMeta[ssid];
    if (field === "gain") {
        st.gainDb = Number(val);
        st.fader = dbToFader(st.gainDb);
    } else if (field === "fader") {
        st.fader = Number(val);
    } else if (field === "mute") {
        st.mute = Number(val) > 0.5 ? 1 : 0;
    } else if (field === "solo") {
        st.solo = Number(val) > 0.5 ? 1 : 0;
    } else if (field === "pan_stereo_position") {
        st.pan = Number(val);
    } else if (field === "trimdB") {
        st.trimDb = Number(val);
    } else if (field === "meter") {
        st.meter = Number(val);
    } else {
        return;
    }
    if (meta && meta.name) pushRouteToUI(meta.name, st);
}

module.exports = {
    init: function () {
        settingsBridge = createSettingsBridge({
            fs,
            childProcess,
            paths: {
                healthFile: HEALTH_FILE,
                latencyFile: LATENCY_FILE,
                hwProfileFile: HW_PROFILE_FILE,
                calibrationFile: CALIBRATION_FILE,
                calibrationRunFile: CALIBRATION_RUN_FILE,
            },
            emitMasters,
            getStatus: () => engineStatus,
            onStatusRefresh: () => checkStatusFile(true),
            onProfileRefresh: () => applyProfileFromDisk(true),
        });
        sponsorBridge = createSponsorBridge({
            fs,
            path,
            sponsorPackDir: SPONSOR_PACK_DIR,
            emitUI,
        });
        applyProfileFromDisk(true);
        checkStatusFile(true);
        checkNodesFile(true);
        settingsBridge.poll(true);
        sponsorBridge.poll(true);

        if (pollTimer) clearInterval(pollTimer);
        pollTimer = setInterval(() => {
            applyProfileFromDisk(false);
            checkStatusFile(false);
            checkNodesFile(false);
            authMgr.loadAuthIfChanged(false);
            if (ctrlHub) ctrlHub.loadProfilesIfChanged(false);
            if (settingsBridge) settingsBridge.poll(false);
            if (sponsorBridge) sponsorBridge.poll(false);
        }, 1000);

        ctrlHub = createControllerHub({
            fs,
            path,
            dgram,
            auth: authMgr,
            ctrlDir: CTRL_DIR,
            ctrlPort: CTRL_PORT,
            bindHost: BIND_HOST,
            callbacks: {
                getContext: getAuthContext,
                notifyStatus: pushAuthAndCtrlDiag,
                setBank: (b) => {
                    const maxBanks = Math.max(1, Math.floor(tierSpec.inputs / 8));
                    currentBank = Math.max(1, Math.min(maxBanks, b));
                    pushActiveBank();
                    emitMasters("/olms/bank", currentBank);
                },
                shiftBank: (delta) => {
                    const maxBanks = Math.max(1, Math.floor(tierSpec.inputs / 8));
                    currentBank = Math.max(1, Math.min(maxBanks, currentBank + delta));
                    pushActiveBank();
                    emitMasters("/olms/bank", currentBank);
                },
                setBankChannelControl: (slot, act, val) => {
                    const ch = (currentBank - 1) * 8 + slot;
                    if (ch >= 1 && ch <= tierSpec.inputs && engineConnected) {
                        sendStripControl(chName(ch), act, val, true);
                    }
                },
                setMasterControl: (act, val) => {
                    if (engineConnected) sendStripControl("Master", act, val, false);
                },
                setAuxControl: (auxId, act, val) => {
                    if (auxId >= 1 && auxId <= tierSpec.aux && engineConnected) {
                        sendStripControl(auxName(auxId), act, val, true);
                    }
                },
                setAuxSendControl: (auxId, chId, field, val) => {
                    if (!engineConnected) return;
                    const chSsid = ssidOf(chName(chId));
                    if (chSsid != null) {
                        sendRouteSend(chSsid, auxName(auxId), field, val);
                    }
                },
                setChannelGateActive: (chId, active) => {
                    if (!engineConnected) return;
                    setPluginActive(ssidOf(chName(chId)), 1, active);
                },
                syncExternalPeer: (sendFn, prof) => {
                    if (prof.role === "master") {
                        for (let slot = 1; slot <= 8; slot++) {
                            const ch = (currentBank - 1) * 8 + slot;
                            const st = ch <= tierSpec.inputs ? ensureStripState(ssidOf(chName(ch))) : null;
                            if (st) {
                                sendFn(`/olms/ext/ch/${slot}/fader`, [fArg(st.fader)]);
                                sendFn(`/olms/ext/ch/${slot}/mute`, [iArg(st.mute)]);
                                sendFn(`/olms/ext/ch/${slot}/solo`, [iArg(st.solo)]);
                            }
                        }
                        sendFn("/olms/ext/master/fader", [fArg(masterState.fader)]);
                        sendFn("/olms/ext/master/mute", [iArg(masterState.mute)]);
                    } else if (Array.isArray(prof.aux_sends)) {
                        const vis = Array.isArray(prof.visible_channels) && prof.visible_channels.length > 0
                            ? prof.visible_channels
                            : null;
                        for (const auxId of prof.aux_sends) {
                            const ast = ssidOf(auxName(auxId)) != null ? ensureStripState(ssidOf(auxName(auxId))) : null;
                            if (ast) sendFn(`/olms/ext/aux/${auxId}/fader`, [fArg(ast.fader)]);
                            for (let ch = 1; ch <= tierSpec.inputs; ch++) {
                                if (vis && !vis.includes(ch)) continue;
                                const chSsid = ssidOf(chName(ch));
                                const sendIdx = chSsid != null ? findSendIdxByTarget(chSsid, auxName(auxId)) : null;
                                const sObj = sendIdx != null ? sendsBySsid[chSsid][sendIdx] : null;
                                if (sObj) {
                                    sendFn(`/olms/ext/aux/${auxId}/ch/${ch}/fader`, [fArg(sObj.fader)]);
                                }
                            }
                        }
                    }
                },
            },
        });
        ctrlHub.start();

        if (typeof app !== "undefined" && app && typeof app.on === "function") {
            const onClient = (data, client) => {
                const cid = client && client.id;
                const ip = client && client.address;
                const mode = (engineStatus && engineStatus.mode) || "idle";
                if (cid) {
                    const sess = authMgr.handleClientOpen(cid, ip, mode);
                    pushEngineBanner();
                    pushTierState();
                    pushAuthStateToClient(cid, sess);
                    if (sess.authenticated && sess.role === "master") {
                        syncClientAll();
                        pushAuthAndCtrlDiag();
                    }
                } else {
                    syncClientAll();
                }
            };
            app.on("sessionOpened", (data, client) => {
                onClient(data, client);
                if (engineConnected) performHandshake();
            });
            app.on("open", onClient);
            app.on("close", (data, client) => {
                if (client && client.id) authMgr.handleClientClose(client.id);
            });
        }
        console.log(`(OLMS) custom-module initialized (ardour=${ARDOUR_HOST}:${ARDOUR_PORT}, reply=${REPLY_PORT}, ctrl=${BIND_HOST}:${CTRL_PORT})`);
    },

    unload: function () {
        if (pollTimer) {
            clearInterval(pollTimer);
            pollTimer = null;
        }
        if (stripRefreshTimer) {
            clearTimeout(stripRefreshTimer);
            stripRefreshTimer = null;
        }
        clearAllSendsTimers();
        if (ctrlHub) {
            ctrlHub.stop();
            ctrlHub = null;
        }
        if (settingsBridge) {
            settingsBridge.stop();
            settingsBridge = null;
        }
        sponsorBridge = null;
    },

    oscInFilter: function (data) {
        const { address, args } = data;
        if (!address) return data;

        // 1. /strip/list replies arrive as #reply [type, name, in, out, mute, solo, ssid, ...]
        if (address === "#reply" && Array.isArray(args) && args.length >= 1) {
            const first = getArgVal(args, 0, "");
            if (first === "end_route_list") {
                nameToSsid = {};
                ssidToMeta = {};
                for (const [ssidStr, meta] of Object.entries(pendingStrips)) {
                    const ssid = Number(ssidStr);
                    ssidToMeta[ssid] = meta;
                    nameToSsid[meta.name] = ssid;
                    const st = ensureStripState(ssid);
                    st.mute = meta.mute ? 1 : 0;
                    st.solo = meta.solo ? 1 : 0;
                }
                pendingStrips = {};
                detectTierFromStrips();
                pushTierState();
                pushActiveBank();
                pushAllCachedRoutes();
                querySelectedChannelDetails();
                return null;
            }
            if (args.length >= 7) {
                const name = String(getArgVal(args, 1, ""));
                const ssid = Number(getArgVal(args, 6, -1));
                if (name && ssid > 0) {
                    pendingStrips[ssid] = {
                        type: String(first),
                        name: name,
                        inputs: Number(getArgVal(args, 2, 0)),
                        outputs: Number(getArgVal(args, 3, 0)),
                        mute: Number(getArgVal(args, 4, 0)),
                        solo: Number(getArgVal(args, 5, 0)),
                        ssid: ssid,
                    };
                }
                return null;
            }
        }

        // 2. /strip/sends [ssid, target_ssid, target_name, idx, fader, enable, ...]
        if (address === "/strip/sends" && Array.isArray(args) && args.length >= 1) {
            const srcSsid = Number(getArgVal(args, 0, -1));
            if (srcSsid > 0) {
                const map = {};
                for (let i = 1; i + 4 < args.length; i += 5) {
                    const targetSsid = Number(getArgVal(args, i, 0));
                    const targetName = String(getArgVal(args, i + 1, ""));
                    const idx = Number(getArgVal(args, i + 2, 0));
                    const fader = Number(getArgVal(args, i + 3, 0));
                    const enable = Number(getArgVal(args, i + 4, 0));
                    map[idx] = { targetSsid, targetName, fader, enable };
                }
                sendsBySsid[srcSsid] = map;
                const smeta = ssidToMeta[srcSsid];
                if (smeta && smeta.name) {
                    const cm3 = smeta.name.match(/^Ch (\d+)$/);
                    if (cm3) {
                        const chId = Number(cm3[1]);
                        for (const sinfo of Object.values(map)) {
                            const am3 = sinfo.targetName.match(/^Aux (\d+)$/);
                            if (am3) {
                                const auxId = Number(am3[1]);
                                broadcastAuxUpdateToAuthorized(auxId, chId, "fader", sinfo.fader);
                                broadcastAuxUpdateToAuthorized(auxId, chId, "enable", sinfo.enable);
                            }
                        }
                    }
                }
                pushSendsToUI();
            }
            return null;
        }

        // 3. /strip/plugin/list [ssid, piid, name, active, ...]
        if (address === "/strip/plugin/list" && Array.isArray(args) && args.length >= 1) {
            const ssid = Number(getArgVal(args, 0, -1));
            if (ssid > 0) {
                if (!pluginsBySsid[ssid]) pluginsBySsid[ssid] = {};
                for (let i = 1; i + 2 < args.length; i += 3) {
                    const piid = Number(getArgVal(args, i, 0));
                    const pname = String(getArgVal(args, i + 1, ""));
                    const active = Number(getArgVal(args, i + 2, 0));
                    if (!pluginsBySsid[ssid][piid]) pluginsBySsid[ssid][piid] = { name: pname, active: active, params: {} };
                    else {
                        pluginsBySsid[ssid][piid].name = pname;
                        pluginsBySsid[ssid][piid].active = active;
                    }
                }
                if (ssid === ssidOf(chName(selectedCh))) pushChPluginParams();
                if (ssid === ssidOf(fxName(selectedFx))) pushFxPluginParams();
            }
            return null;
        }

        // 4. /strip/plugin/descriptor [ssid, piid, param_id, name, flags, dtype, min, max, ..., val]
        if (address === "/strip/plugin/descriptor" && Array.isArray(args) && args.length >= 8) {
            const ssid = Number(getArgVal(args, 0, -1));
            const piid = Number(getArgVal(args, 1, -1));
            const pid = Number(getArgVal(args, 2, -1));
            const pname = String(getArgVal(args, 3, ""));
            const flags = Number(getArgVal(args, 4, 0));
            const min = Number(getArgVal(args, 6, 0));
            const max = Number(getArgVal(args, 7, 1));
            const val = Number(getArgVal(args, args.length - 1, 0));
            if (ssid > 0 && piid > 0 && pid >= 0) {
                if (!pluginsBySsid[ssid]) pluginsBySsid[ssid] = {};
                if (!pluginsBySsid[ssid][piid]) pluginsBySsid[ssid][piid] = { name: "", active: 0, params: {} };
                pluginsBySsid[ssid][piid].params[pid] = { name: pname, flags, min, max, val };
            }
            return null;
        }

        if (address === "/strip/plugin/descriptor_end" && Array.isArray(args) && args.length >= 2) {
            const ssid = Number(getArgVal(args, 0, -1));
            if (ssid === ssidOf(chName(selectedCh))) pushChPluginParams();
            if (ssid === ssidOf(fxName(selectedFx))) pushFxPluginParams();
            return null;
        }

        // 4b. Ardour 9 dedicated Master feedback: /master/(fader|gain|mute|meter)
        const mpm = address.match(/^\/master\/(fader|gain|mute|meter)$/);
        if (mpm) {
            const field = mpm[1];
            const val = getArgVal(args, 0, 0);
            if (field === "gain") {
                masterState.gainDb = Number(val);
                masterState.fader = dbToFader(masterState.gainDb);
            } else if (field === "fader") {
                masterState.fader = Number(val);
            } else if (field === "mute") {
                masterState.mute = Number(val) > 0.5 ? 1 : 0;
            } else if (field === "meter") {
                masterState.meter = Number(val);
            }
            pushRouteToUI("Master", masterState);
            return null;
        }

        // 5. Path-suffixed feedback (feedback=159): /strip/<field>/<ssid> [val]
        const pm = address.match(/^\/strip\/(gain|fader|mute|solo|pan_stereo_position|trimdB|meter|name)\/(\d+)$/);
        if (pm) {
            handleStripField(pm[1], Number(pm[2]), getArgVal(args, 0, 0));
            return null;
        }

        // 6. Multi-arg feedback (fallback): /strip/<field> [ssid, val]
        const mm = address.match(/^\/strip\/(gain|fader|mute|solo|pan_stereo_position|trimdB|meter)$/);
        if (mm && Array.isArray(args) && args.length >= 2) {
            handleStripField(mm[1], Number(getArgVal(args, 0, -1)), getArgVal(args, 1, 0));
            return null;
        }

        if (address === "/session_name" && Array.isArray(args) && args.length >= 1) {
            sessionName = String(getArgVal(args, 0, ""));
            emitUI("/olms/meta/session", sessionName);
            return null;
        }

        return data;
    },

    oscOutFilter: function (data) {
        const { address, args, clientId } = data;
        if (!address) return null;

        // Dual Enforcement Layer 2: validate EVERY client-originated OSC message
        // (both /olms/* and raw Ardour paths) BEFORE it can reach Ardour UDP 3819.
        const authRes = authMgr.authorize(clientId, data, getAuthContext());
        if (!authRes.allowed) {
            pushAuthAndCtrlDiag();
            // Counter any rogue client sending noSync=false so master UI never shows spoofed values
            setTimeout(() => {
                pushAllCachedRoutes();
                pushActiveBank();
            }, 25);
            return null;
        }

        if (!address.startsWith("/olms/")) {
            if (!engineConnected && data.host === ARDOUR_HOST && data.port === ARDOUR_PORT) {
                return null;
            }
            return data;
        }

        const v0 = getArgVal(args, 0, 0);
        const mode = (engineStatus && engineStatus.mode) || "idle";

        // Auth endpoints (single-field passcode primary; 2-arg transitional alias)
        if (address === "/olms/auth/login") {
            const arg0 = String(getArgVal(args, 0, ""));
            const arg1 = getArgVal(args, 1, null);
            const res = (arg1 !== null && String(arg1).length > 0)
                ? authMgr.login(clientId, arg0, String(arg1), { consoleMode })
                : authMgr.login(clientId, arg0, { consoleMode });
            if (res.ok) {
                emitClient(clientId, "/olms/auth/error", "");
                pushAuthStateToClient(clientId, res.session);
                if (res.session.role === "master") syncClientAll();
            } else {
                emitClient(clientId, "/olms/auth/error", res.error || "Login failed.");
                pushAuthStateToClient(clientId, res.session);
            }
            pushAuthAndCtrlDiag();
            return null;
        }
        if (address === "/olms/auth/restore") {
            const tok = String(getArgVal(args, 0, ""));
            const res = authMgr.restoreByToken(clientId, tok, mode, { consoleMode });
            if (res.ok || res.fallbackLocalMaster) {
                emitClient(clientId, "/olms/auth/error", "");
                pushAuthStateToClient(clientId, res.session);
                if (res.session.role === "master") syncClientAll();
            } else {
                emitClient(clientId, "/olms/auth/error", res.error || "Login required.");
                pushAuthStateToClient(clientId, res.session, { invalidToken: true });
            }
            pushAuthAndCtrlDiag();
            return null;
        }
        if (address === "/olms/auth/lock" || address === "/olms/auth/logout") {
            const s = authMgr.lockOrLogout(clientId);
            emitClient(clientId, "/olms/auth/error", "Session locked — sign in.");
            pushAuthStateToClient(clientId, s);
            pushAuthAndCtrlDiag();
            return null;
        }
        if (address === "/olms/auth/whoami") {
            const s = authMgr.getSession(clientId) || authMgr.handleClientOpen(clientId, "", mode);
            pushAuthStateToClient(clientId, s);
            return null;
        }

        if (address === "/olms/console/mode") {
            consoleMode = Number(v0) >= 0.5 ? "dual" : "single";
            if (engineConnected) {
                sendArdour("/olms/console/mode", iArg(consoleMode === "dual" ? 1 : 0));
            }
            emitAll("/olms/console/mode_state", consoleMode);
            return null;
        }

        // Scoped Musician/Master Monitor Mix endpoints
        let monM;
        if (address === "/olms/mon/select_aux") {
            const auxId = Math.round(Number(v0) || 1);
            const s = authMgr.getSession(clientId);
            if (s) {
                s.activeAux = auxId;
                emitClient(clientId, "/olms/auth/active_aux", auxId);
                pushMusicianAuxState(clientId, s, auxId);
            }
            return null;
        }
        if ((monM = address.match(/^\/olms\/mon\/aux\/(\d+)\/(fader|mute)$/))) {
            if (!engineConnected) return null;
            const auxId = Number(monM[1]);
            sendStripControl(auxName(auxId), monM[2], v0, true);
            return null;
        }
        if ((monM = address.match(/^\/olms\/mon\/aux\/(\d+)\/ch\/(\d+)\/(fader|enable)$/))) {
            if (!engineConnected) return null;
            const auxId = Number(monM[1]);
            const chId = Number(monM[2]);
            const chSsid = ssidOf(chName(chId));
            if (chSsid != null) sendRouteSend(chSsid, auxName(auxId), monM[3], v0);
            return null;
        }

        // Diagnostic & selection controls
        // Stage-Safety, Health & Settings bridge (works even when engine is idle/waiting USB)
        if (settingsBridge && (address.startsWith("/olms/safety/") || address.startsWith("/olms/settings/"))) {
            if (settingsBridge.handleAddress(address, args)) return null;
        }

        if (address === "/olms/diag/resync") {
            applyProfileFromDisk(true);
            checkStatusFile(true);
            checkNodesFile(true);
            if (settingsBridge) settingsBridge.poll(true);
            if (sponsorBridge) sponsorBridge.poll(true);
            if (engineConnected) performHandshake();
            syncClientAll();
            pushAuthAndCtrlDiag();
            return null;
        }
        if (address === "/olms/bank") {
            const maxBanks = Math.max(1, Math.floor(tierSpec.inputs / 8));
            currentBank = Math.max(1, Math.min(maxBanks, Math.round(Number(v0) || 1)));
            pushActiveBank();
            emitUI("/olms/bank", currentBank);
            return null;
        }
        if (address === "/olms/select/ch") {
            selectedCh = Math.max(1, Math.min(tierSpec.inputs, Math.round(Number(v0) || 1)));
            pushActiveBank();
            emitUI("/olms/select/ch", selectedCh);
            querySelectedChannelDetails();
            return null;
        }
        if (address === "/olms/select/group") {
            selectedGroup = Math.max(1, Math.min(tierSpec.groups, Math.round(Number(v0) || 1)));
            emitUI("/olms/select/group", selectedGroup);
            querySelectedChannelDetails();
            return null;
        }
        if (address === "/olms/select/fx") {
            selectedFx = Math.max(1, Math.min(tierSpec.fx, Math.round(Number(v0) || 1)));
            emitUI("/olms/select/fx", selectedFx);
            querySelectedChannelDetails();
            return null;
        }
        if (address === "/olms/select/eq_band") {
            selectedEqBand = Math.max(0, Math.min(7, Math.round(Number(v0) || 0)));
            emitUI("/olms/select/eq_band", selectedEqBand);
            pushChPluginParams();
            return null;
        }
        if (address === "/olms/select/matrix_src") {
            matrixSource = Number(v0) >= 0.5 ? "group" : "main";
            emitUI("/olms/select/matrix_src", matrixSource === "group" ? 1 : 0);
            querySelectedChannelDetails();
            return null;
        }

        // Mute Groups & Stereo Links (work in memory even when previewing bank)
        let m;
        if ((m = address.match(/^\/olms\/mg\/(\d+)\/active$/))) {
            triggerMuteGroup(Number(m[1]), Number(v0) >= 0.5 ? 1 : 0);
            return null;
        }
        if ((m = address.match(/^\/olms\/mg\/(\d+)\/member\/(\d+)$/))) {
            const mg = Number(m[1]);
            const slot = Number(m[2]);
            const ch = (currentBank - 1) * 8 + slot;
            if (ch <= tierSpec.inputs && mgMembers[mg]) {
                if (Number(v0) >= 0.5) mgMembers[mg].add(ch);
                else mgMembers[mg].delete(ch);
                emitUI(address, Number(v0) >= 0.5 ? 1 : 0);
            }
            return null;
        }
        if ((m = address.match(/^\/olms\/link\/ch\/(\d+)$/))) {
            const globalPair = (currentBank - 1) * 4 + Number(m[1]);
            chLinks[globalPair] = Number(v0) >= 0.5;
            emitUI(address, chLinks[globalPair] ? 1 : 0);
            return null;
        }
        if ((m = address.match(/^\/olms\/link\/aux\/(\d+)$/))) {
            const pair = Number(m[1]);
            auxLinks[pair] = Number(v0) >= 0.5;
            emitUI(address, auxLinks[pair] ? 1 : 0);
            return null;
        }

        // Master OSC Proxy to remote Slave / Live Rack nodes (/olms/node/<node_id>/<path>)
        let nodeM;
        if ((nodeM = address.match(/^\/olms\/node\/([A-Za-z0-9._-]+)(\/.+)$/))) {
            const targetNodeId = nodeM[1];
            const subpath = nodeM[2];
            const resolved = resolveRemoteNode(targetNodeId);
            if (!resolved.ok) {
                emitMasters("/olms/nodes/last_proxy", `ERR ${targetNodeId} ${resolved.reason}`);
                return null;
            }
            sendOsc({
                host: resolved.ip,
                port: resolved.osc_port,
                address: subpath,
                args: args || [],
            });
            emitMasters("/olms/nodes/last_proxy", `OK ${targetNodeId} ${subpath}`);
            return null;
        }
        if (address.startsWith("/olms/node/")) {
            emitMasters("/olms/nodes/last_proxy", `ERR invalid_node_path ${address}`);
            return null;
        }

        // Ignore mixer mutations while engine is idle
        if (!engineConnected) return null;

        // Banked Channel Strips
        if ((m = address.match(/^\/olms\/ch\/(\d+)\/(select|fader|mute|solo|pan|trim)$/))) {
            const slot = Number(m[1]);
            const act = m[2];
            const ch = (currentBank - 1) * 8 + slot;
            if (ch > tierSpec.inputs) return null;
            if (act === "select") {
                selectedCh = ch;
                pushActiveBank();
                emitUI("/olms/select/ch", selectedCh);
                querySelectedChannelDetails();
            } else {
                sendStripControl(chName(ch), act, v0, true);
            }
            return null;
        }

        // Buses & VCAs
        if ((m = address.match(/^\/olms\/(aux|group|fx|matrix|vca)\/(\d+)\/(fader|mute|solo)$/))) {
            const kind = m[1];
            const idx = Number(m[2]);
            const act = m[3];
            const nameMap = { aux: auxName, group: grpName, fx: fxName, matrix: mtxName, vca: vcaName };
            sendStripControl(nameMap[kind](idx), act, v0, kind === "aux");
            return null;
        }

        // System buses
        if ((m = address.match(/^\/olms\/sys\/(main|master|talkback|monitor)\/(fader|mute)$/))) {
            const map = { main: "Main Mix", master: "Master", talkback: "TalkBack", monitor: "Monitor" };
            sendStripControl(map[m[1]], m[2], v0, false);
            return null;
        }

        // Sends
        if ((m = address.match(/^\/olms\/send\/ch_(aux|fx)\/(\d+)\/(fader|enable)$/))) {
            const chSsid = ssidOf(chName(selectedCh));
            if (chSsid != null) {
                const target = m[1] === "aux" ? auxName(Number(m[2])) : fxName(Number(m[2]));
                sendRouteSend(chSsid, target, m[3], v0);
            }
            return null;
        }
        if ((m = address.match(/^\/olms\/send\/matrix\/(\d+)\/(fader|enable)$/))) {
            const matSsid = matrixSource === "group" ? ssidOf(grpName(selectedGroup)) : ssidOf("Main Mix");
            if (matSsid != null) {
                sendRouteSend(matSsid, mtxName(Number(m[1])), m[2], v0);
            }
            return null;
        }

        // Channel LV2 Plugins (Slots 1=Gate, 2=EQ, 3=Comp)
        const chSsid = ssidOf(chName(selectedCh));
        if ((m = address.match(/^\/olms\/plugin\/gate\/(active|thresh|attack|release|drywet)$/))) {
            if (m[1] === "active") setPluginActive(chSsid, 1, Number(v0) >= 0.5);
            else setPluginParam(chSsid, 1, GATE_PARAMS[m[1]], v0);
            return null;
        }
        if ((m = address.match(/^\/olms\/plugin\/eq\/(active|band_type|band_mute|band_freq|band_gain|band_q)$/))) {
            if (m[1] === "active") setPluginActive(chSsid, 2, Number(v0) >= 0.5);
            else {
                const base = eqBandBase(selectedEqBand);
                const off = { band_type: EQ_OFFSET.type, band_mute: EQ_OFFSET.mute, band_freq: EQ_OFFSET.freq, band_gain: EQ_OFFSET.gain, band_q: EQ_OFFSET.q }[m[1]];
                setPluginParam(chSsid, 2, base + off, v0);
            }
            return null;
        }
        if ((m = address.match(/^\/olms\/plugin\/comp\/(active|thresh|attack|release|ratio|knee|makeup|drywet)$/))) {
            if (m[1] === "active") setPluginActive(chSsid, 3, Number(v0) >= 0.5);
            else setPluginParam(chSsid, 3, COMP_PARAMS[m[1]], v0);
            return null;
        }

        // FX Bus Slot 1 (dynamic descriptor bindings)
        const fxSsid = ssidOf(fxName(selectedFx));
        if (address === "/olms/plugin/fx/active") {
            setPluginActive(fxSsid, 1, Number(v0) >= 0.5);
            return null;
        }
        if ((m = address.match(/^\/olms\/plugin\/fx\/p\/(\d+)\/val$/))) {
            const pid = fxParamSlots[Number(m[1]) - 1];
            if (pid != null) setPluginParam(fxSsid, 1, pid, v0);
            return null;
        }

        return null;
    },
};

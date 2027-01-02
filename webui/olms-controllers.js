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
// OLMS Open External Control Surface hub (UDP OSC port 8001, Core 0, zero extra deps).
// Supports:
//   - Commercial MIDI/MCU wings & external mixers via lib/olms/controller-bridge.py
//   - Direct external OSC mixers, DIY Arduino/Teensy/ESP32/RPi panels & 3rd-party apps
//   - Bidirectional feedback (faders, mutes, solos, bank, Aux sends)
//   - Shared auth.json role/scope & SHOW MODE structural lock enforcement

"use strict";

const { Buffer } = typeof nativeRequire === "function" ? nativeRequire("buffer") : require("buffer");

const DEFAULT_CTRL_DIR = process.env.OLMS_CONTROLLERS_DIR || "/etc/olms/controllers";
const DEFAULT_CTRL_PORT = Number(process.env.OLMS_CTRL_OSC_PORT || "8001");

// Minimal pure-JS OSC packet encoder/decoder (i, f, s)
function pad4(buf) {
    const rem = buf.length % 4;
    if (rem === 0) return buf;
    return Buffer.concat([buf, Buffer.alloc(4 - rem)]);
}

function oscStr(str) {
    return pad4(Buffer.from(String(str) + "\0", "utf8"));
}

function encodeOscMessage(address, args) {
    const addrBuf = oscStr(address);
    let types = ",";
    const parts = [];
    for (const a of args || []) {
        if (typeof a === "object" && a !== null && a.type) {
            if (a.type === "i") {
                types += "i";
                const b = Buffer.alloc(4);
                b.writeInt32BE(Math.trunc(Number(a.value) || 0), 0);
                parts.push(b);
            } else if (a.type === "s") {
                types += "s";
                parts.push(oscStr(a.value));
            } else {
                types += "f";
                const b = Buffer.alloc(4);
                b.writeFloatBE(Number(a.value) || 0.0, 0);
                parts.push(b);
            }
        } else if (typeof a === "string") {
            types += "s";
            parts.push(oscStr(a));
        } else if (typeof a === "boolean") {
            types += "i";
            const b = Buffer.alloc(4);
            b.writeInt32BE(a ? 1 : 0, 0);
            parts.push(b);
        } else {
            types += "f";
            const b = Buffer.alloc(4);
            b.writeFloatBE(Number(a) || 0.0, 0);
            parts.push(b);
        }
    }
    return Buffer.concat([addrBuf, oscStr(types), ...parts]);
}

function readCString(buf, offset) {
    let end = offset;
    while (end < buf.length && buf[end] !== 0) end++;
    const str = buf.toString("utf8", offset, end);
    const next = end + 1;
    const padded = next + ((4 - (next % 4)) % 4);
    return { value: str, offset: padded };
}

function decodeOscMessage(buf) {
    if (!Buffer.isBuffer(buf) || buf.length < 4) return null;
    if (buf[0] === 0x23) return null; // ignore #bundle for simplicity
    const addr = readCString(buf, 0);
    if (!addr.value.startsWith("/")) return null;
    if (addr.offset >= buf.length) return { address: addr.value, args: [] };
    const tag = readCString(buf, addr.offset);
    if (!tag.value.startsWith(",")) return { address: addr.value, args: [] };
    const args = [];
    let off = tag.offset;
    for (let i = 1; i < tag.value.length; i++) {
        const t = tag.value[i];
        if (t === "i") {
            if (off + 4 > buf.length) break;
            args.push({ type: "i", value: buf.readInt32BE(off) });
            off += 4;
        } else if (t === "f") {
            if (off + 4 > buf.length) break;
            args.push({ type: "f", value: buf.readFloatBE(off) });
            off += 4;
        } else if (t === "s") {
            const s = readCString(buf, off);
            args.push({ type: "s", value: s.value });
            off = s.offset;
        } else if (t === "T") {
            args.push({ type: "i", value: 1 });
        } else if (t === "F") {
            args.push({ type: "i", value: 0 });
        }
    }
    return { address: addr.value, args: args };
}

function createControllerHub(deps) {
    const fs = deps.fs;
    const path = deps.path;
    const dgram = deps.dgram;
    const auth = deps.auth;
    const ctrlDir = deps.ctrlDir || DEFAULT_CTRL_DIR;
    const ctrlPort = Number(deps.ctrlPort || DEFAULT_CTRL_PORT);
    const bindHost = deps.bindHost || "127.0.0.1";
    const callbacks = deps.callbacks;

    let socket = null;
    let profiles = new Map(); // id -> profile
    let dirSig = "";
    let peers = new Map(); // "ip:port" -> { ip, port, profileId, lastSeen }
    let lastEvent = "-";
    let receivedCount = 0;

    function loadProfilesIfChanged(force) {
        let files = [];
        try {
            files = fs.readdirSync(ctrlDir).filter((f) => f.endsWith(".json")).sort();
        } catch (_) {
            if (force) profiles = new Map();
            return;
        }
        const sigParts = [];
        for (const f of files) {
            try {
                const st = fs.statSync(path.join(ctrlDir, f));
                sigParts.push(`${f}:${st.mtimeMs}`);
            } catch (_) {}
        }
        const sig = sigParts.join("|");
        if (!force && sig === dirSig) return;
        dirSig = sig;

        const next = new Map();
        for (const f of files) {
            try {
                const obj = JSON.parse(fs.readFileSync(path.join(ctrlDir, f), "utf8"));
                if (obj && obj.id && obj.enabled !== false) {
                    if (obj.protocol === "hid_more_me" && obj.enabled !== true) continue;
                    if (obj.protocol === "hid_more_me") {
                        if (!obj.role) obj.role = "musician";
                        if (obj.aux_id != null && (!Array.isArray(obj.aux_sends) || obj.aux_sends.length === 0)) {
                            const aid = Math.trunc(Number(obj.aux_id));
                            if (aid >= 1 && aid <= 16) obj.aux_sends = [aid];
                        }
                    }
                    next.set(String(obj.id), obj);
                }
            } catch (err) {
                console.error(`(OLMS CTRL) Failed to load ${f}: ${err.message}`);
            }
        }
        profiles = next;
    }

    function resolveProfile(ip, port, explicitId) {
        const key = `${ip}:${port}`;
        if (explicitId && profiles.has(explicitId)) return profiles.get(explicitId);
        const peer = peers.get(key);
        if (peer && peer.profileId && profiles.has(peer.profileId)) {
            return profiles.get(peer.profileId);
        }
        // Fallback: match peer_match substring/regex on OSC profiles
        for (const p of profiles.values()) {
            if (p.protocol === "osc" && p.peer_match) {
                try {
                    if (new RegExp(p.peer_match).test(ip)) return p;
                } catch (_) {}
            }
        }
        // Local loopback bridge defaults to master unless explicitly registered
        if (auth.isLoopback(ip)) {
            return { id: "local-bridge", role: "master", protocol: "osc", feedback: true };
        }
        // Unknown remote OSC peer defaults to read/rejected unless registered or master profile exists
        return { id: "unregistered-osc", role: "musician", aux_sends: [], feedback: false };
    }

    function sendPeer(peer, address, args) {
        if (!socket || !peer) return;
        try {
            const pkt = encodeOscMessage(address, args);
            socket.send(pkt, 0, pkt.length, peer.port, peer.ip);
        } catch (_) {}
    }

    function broadcastFeedback(address, args, opts) {
        if (!socket || peers.size === 0) return;
        const now = Date.now();
        const auxId = opts && opts.auxId;
        const chId = opts && opts.chId;
        const ctx = callbacks.getContext();
        for (const [key, peer] of peers.entries()) {
            if (now - peer.lastSeen > 120000) {
                peers.delete(key);
                continue;
            }
            const prof = resolveProfile(peer.ip, peer.port, peer.profileId);
            if (prof.feedback === false) continue;
            if (prof.role === "musician") {
                if (auxId != null) {
                    const auxList = Array.isArray(prof.aux_sends) ? prof.aux_sends : [];
                    if (!auxList.includes(auxId)) continue;
                } else {
                    continue; // musician profiles do not receive FOH/master feedback
                }
                if (chId != null) {
                    const vis = Array.isArray(prof.visible_channels) ? prof.visible_channels : [];
                    if (vis.length > 0 && !vis.includes(chId)) continue;
                }
            }
            if (opts && opts.excludePeerKey && key === opts.excludePeerKey) continue;
            sendPeer(peer, address, args);
        }
    }

    function registerPeer(ip, port, profileId) {
        const key = `${ip}:${port}`;
        const prev = peers.get(key);
        const resolvedId = profileId || (prev && prev.profileId) || "";
        peers.set(key, { ip, port, profileId: resolvedId, lastSeen: Date.now() });
        return key;
    }

    function getVal(args, idx, fallback) {
        if (!Array.isArray(args) || idx >= args.length) return fallback;
        return args[idx].value;
    }

    function handleIncoming(msg, rinfo) {
        const decoded = decodeOscMessage(msg);
        if (!decoded) return;
        loadProfilesIfChanged(false);

        const { address, args } = decoded;
        const peerKey = `${rinfo.address}:${rinfo.port}`;

        if (address === "/olms/ext/register") {
            const profId = String(getVal(args, 0, ""));
            registerPeer(rinfo.address, rinfo.port, profId);
            lastEvent = `register ${profId || "auto"} @ ${peerKey}`;
            const prof = resolveProfile(rinfo.address, rinfo.port, profId);
            sendPeer({ ip: rinfo.address, port: rinfo.port }, "/olms/ext/registered", [
                { type: "s", value: prof.id || "ok" },
                { type: "s", value: prof.role || "master" },
            ]);
            callbacks.syncExternalPeer(
                (a, v) => sendPeer({ ip: rinfo.address, port: rinfo.port }, a, v),
                prof
            );
            callbacks.notifyStatus();
            return;
        }

        if (address === "/olms/ext/unregister") {
            peers.delete(peerKey);
            lastEvent = `unregister @ ${peerKey}`;
            callbacks.notifyStatus();
            return;
        }

        registerPeer(rinfo.address, rinfo.port, null);
        const prof = resolveProfile(rinfo.address, rinfo.port, null);
        const ctx = callbacks.getContext();

        const authRes = auth.authorizeExternal(prof, address, ctx);
        if (!authRes.allowed) {
            lastEvent = `REJECT ${prof.id}: ${address} (${authRes.reason})`;
            callbacks.notifyStatus();
            return;
        }

        receivedCount += 1;
        const v0 = getVal(args, 0, 0);
        lastEvent = `${prof.id}: ${address} ${Number.isFinite(Number(v0)) ? Number(v0).toFixed(3) : v0}`;

        let m;
        if (address === "/olms/ext/bank") {
            callbacks.setBank(Math.round(Number(v0) || 1));
        } else if (address === "/olms/ext/bank/prev") {
            callbacks.shiftBank(-1);
        } else if (address === "/olms/ext/bank/next") {
            callbacks.shiftBank(1);
        } else if ((m = address.match(/^\/olms\/ext\/ch\/(\d+)\/(fader|mute|solo)$/))) {
            callbacks.setBankChannelControl(Number(m[1]), m[2], v0, peerKey);
        } else if ((m = address.match(/^\/olms\/ext\/master\/(fader|mute)$/))) {
            callbacks.setMasterControl(m[1], v0, peerKey);
        } else if ((m = address.match(/^\/olms\/ext\/aux\/(\d+)\/(fader|mute)$/))) {
            callbacks.setAuxControl(Number(m[1]), m[2], v0, peerKey);
        } else if ((m = address.match(/^\/olms\/ext\/aux\/(\d+)\/ch\/(\d+)\/(fader|enable)$/))) {
            callbacks.setAuxSendControl(Number(m[1]), Number(m[2]), m[3], v0, peerKey);
        } else if ((m = address.match(/^\/olms\/ext\/plugin\/(\d+)\/active$/))) {
            // Structural command (already blocked in SHOW MODE by auth.authorizeExternal)
            callbacks.setChannelGateActive(Number(m[1]), Number(v0) >= 0.5);
        } else if (address.startsWith("/olms/ext/routing/")) {
            // Structural placeholder (blocked in SHOW MODE)
            console.log(`(OLMS CTRL) CONFIG-MODE routing command accepted: ${address}`);
        }

        callbacks.notifyStatus();
    }

    function start() {
        loadProfilesIfChanged(true);
        if (socket) return;
        try {
            socket = dgram.createSocket("udp4");
            socket.on("message", handleIncoming);
            socket.on("error", (err) => {
                console.error(`(OLMS CTRL) UDP socket error: ${err.message}`);
            });
            socket.bind(ctrlPort, bindHost, () => {
                console.log(`(OLMS CTRL) External OSC hub listening on ${bindHost}:${ctrlPort} (${profiles.size} profiles)`);
            });
        } catch (err) {
            console.error(`(OLMS CTRL) Failed to bind UDP ${bindHost}:${ctrlPort}: ${err.message}`);
            socket = null;
        }
    }

    function stop() {
        if (socket) {
            try { socket.close(); } catch (_) {}
            socket = null;
        }
        peers.clear();
    }

    function getStatus() {
        return {
            port: ctrlPort,
            bindHost: bindHost,
            profileCount: profiles.size,
            profileNames: Array.from(profiles.keys()).join(", ") || "none",
            peerCount: peers.size,
            peersSummary: Array.from(peers.values()).map((p) => `${p.profileId || "auto"}@${p.ip}:${p.port}`).join(", ") || "none",
            receivedCount: receivedCount,
            lastEvent: lastEvent,
        };
    }

    return {
        start,
        stop,
        loadProfilesIfChanged,
        broadcastFeedback,
        getStatus,
    };
}

module.exports = { createControllerHub, encodeOscMessage, decodeOscMessage };

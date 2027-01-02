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
// OLMS role-based access control module (/etc/olms/auth.json) for Open Stage Control.
// Implements:
//   - Hot-reloaded auth.json (up to 20 users, forward-compatible extension fields preserved)
//   - Locked --local Option A UX: loopback auto-enters as master unless explicitly locked
//   - Remote clients always require login or valid localStorage token restore
//   - Server-side per-client oscOutFilter enforcement (Layer 2 of Dual Enforcement)
//   - Shared authorizeExternal() helper for MIDI/MCU/OSC external control surfaces

"use strict";

const DEFAULT_AUTH_FILE = process.env.OLMS_AUTH_FILE || "/etc/olms/auth.json";

const LOOPBACK_IPS = new Set(["127.0.0.1", "::1", "::ffff:127.0.0.1"]);

function isLoopback(ip) {
    if (!ip) return false;
    return LOOPBACK_IPS.has(String(ip).trim());
}

function normalizeIntArray(val, min, max) {
    if (!Array.isArray(val)) return [];
    const seen = new Set();
    const out = [];
    for (const item of val) {
        const n = Number(item);
        if (Number.isInteger(n) && n >= min && n <= max && !seen.has(n)) {
            seen.add(n);
            out.push(n);
        }
    }
    return out;
}

function createAuthManager(fs, authFilePath) {
    const filePath = authFilePath || DEFAULT_AUTH_FILE;
    let authMtime = 0;
    let authData = { users: {}, roles: {} };
    let authLoadError = "";

    // clientId -> session object
    const sessions = new Map();
    let rejectedCount = 0;
    let lastRejected = "";

    function loadAuthIfChanged(force) {
        let mt = 0;
        try {
            mt = fs.statSync(filePath).mtimeMs;
        } catch (_) {
            if (force || authMtime !== -1) {
                authMtime = -1;
                authData = { users: {}, roles: {} };
                authLoadError = `Missing auth file: ${filePath}`;
                console.warn(`(OLMS AUTH) ${authLoadError}`);
            }
            return;
        }
        if (!force && mt === authMtime) return;
        try {
            const parsed = JSON.parse(fs.readFileSync(filePath, "utf8"));
            if (!parsed || typeof parsed !== "object" || !parsed.users || typeof parsed.users !== "object") {
                throw new Error("auth.json must contain a 'users' object");
            }
            authData = parsed;
            authMtime = mt;
            authLoadError = "";
        } catch (err) {
            authLoadError = `Invalid auth.json: ${err.message}`;
            console.error(`(OLMS AUTH) ${authLoadError}`);
        }
    }

    function createEmptySession(clientId, ip) {
        return {
            clientId: clientId,
            ip: String(ip || ""),
            authenticated: false,
            role: "none",
            username: "",
            token: "",
            aux_sends: [],
            visible_channels: [],
            activeAux: 0,
            locked: false,
            autoLocal: false,
        };
    }

    function ensureSession(clientId, ip) {
        let s = sessions.get(clientId);
        if (!s) {
            s = createEmptySession(clientId, ip);
            sessions.set(clientId, s);
        } else if (ip && !s.ip) {
            s.ip = String(ip);
        }
        return s;
    }

    function applyUserToSession(session, username, uobj) {
        session.authenticated = true;
        session.locked = false;
        session.autoLocal = false;
        session.username = username;
        const rawRole = String(uobj.role || "");
        if (rawRole === "master" || rawRole === "foh" || rawRole === "monitor" || rawRole === "musician") {
            session.role = rawRole;
        } else {
            session.role = "musician";
        }
        session.token = String(uobj.token || "");
        if (session.role === "musician") {
            session.aux_sends = normalizeIntArray(uobj.aux_sends, 1, 16);
            session.visible_channels = normalizeIntArray(uobj.visible_channels, 1, 48);
            session.activeAux = session.aux_sends.length > 0 ? Math.min(...session.aux_sends) : 0;
        } else {
            session.aux_sends = [];
            session.visible_channels = [];
            session.activeAux = 1;
        }
        return session;
    }

    function applyLocalMaster(session) {
        session.authenticated = true;
        session.locked = false;
        session.autoLocal = true;
        session.username = "local-master";
        session.role = "master";
        session.token = "";
        session.aux_sends = [];
        session.visible_channels = [];
        session.activeAux = 1;
        return session;
    }

    function recordReject(actor, address, reason) {
        rejectedCount += 1;
        lastRejected = `${actor}: ${address} (${reason})`;
        console.warn(`(OLMS AUTH) REJECT ${lastRejected}`);
        return { allowed: false, reason: reason };
    }

    function handleClientOpen(clientId, ip, engineMode) {
        loadAuthIfChanged(false);
        const s = ensureSession(clientId, ip);
        // Option A (ADR-011 #1): --local / non-prod loopback auto-enters as master unless explicitly locked
        if (!s.authenticated && !s.locked && isLoopback(s.ip) && engineMode !== "prod") {
            applyLocalMaster(s);
        }
        return s;
    }

    function handleClientClose(clientId) {
        sessions.delete(clientId);
    }

    function login(clientId, username, password) {
        loadAuthIfChanged(false);
        const s = ensureSession(clientId, "");
        const uname = String(username || "").trim();
        const pw = String(password || "");
        const uobj = authData.users && Object.prototype.hasOwnProperty.call(authData.users, uname)
            ? authData.users[uname]
            : null;
        if (!uobj || typeof uobj !== "object" || String(uobj.password || "") !== pw) {
            return { ok: false, error: "Invalid username or password.", session: s };
        }
        if (uobj.role !== "master" && uobj.role !== "musician") {
            return { ok: false, error: "Account role is invalid.", session: s };
        }
        if (uobj.role === "musician" && normalizeIntArray(uobj.aux_sends, 1, 16).length === 0) {
            return { ok: false, error: "Musician account has no assigned aux_sends.", session: s };
        }
        applyUserToSession(s, uname, uobj);
        return { ok: true, session: s };
    }

    function restoreByToken(clientId, token, engineMode) {
        loadAuthIfChanged(false);
        const s = ensureSession(clientId, "");
        const tok = String(token || "").trim();
        if (!tok) {
            return { ok: false, session: s };
        }
        for (const [uname, uobj] of Object.entries(authData.users || {})) {
            if (uobj && typeof uobj === "object" && String(uobj.token || "") === tok) {
                if (uobj.role === "musician" && normalizeIntArray(uobj.aux_sends, 1, 16).length === 0) {
                    return { ok: false, error: "No aux_sends assigned.", session: s };
                }
                applyUserToSession(s, uname, uobj);
                return { ok: true, session: s };
            }
        }
        // Invalid token: do not elevate remotely; on unlocked loopback keep local-master
        if (!s.locked && isLoopback(s.ip) && engineMode !== "prod") {
            applyLocalMaster(s);
            return { ok: false, fallbackLocalMaster: true, session: s };
        }
        return { ok: false, error: "Session token expired or invalid.", session: s };
    }

    function lockOrLogout(clientId) {
        const prev = ensureSession(clientId, "");
        const s = createEmptySession(clientId, prev.ip);
        s.locked = true;
        sessions.set(clientId, s);
        return s;
    }

    function isMusicianAllowedMonitor(address, auxSends, visibleChannels, maxInputs, maxAux) {
        let m;
        if ((m = address.match(/^\/olms\/mon\/select_aux$/))) {
            return { kind: "select_aux" };
        }
        if ((m = address.match(/^\/olms\/mon\/aux\/(\d+)\/(fader|mute)$/))) {
            const auxId = Number(m[1]);
            if (auxId < 1 || auxId > maxAux || !auxSends.includes(auxId)) {
                return { ok: false, reason: `aux ${auxId} not assigned` };
            }
            return { ok: true };
        }
        if ((m = address.match(/^\/olms\/mon\/aux\/(\d+)\/ch\/(\d+)\/(fader|enable)$/))) {
            const auxId = Number(m[1]);
            const chId = Number(m[2]);
            if (auxId < 1 || auxId > maxAux || !auxSends.includes(auxId)) {
                return { ok: false, reason: `aux ${auxId} not assigned` };
            }
            if (chId < 1 || chId > maxInputs) {
                return { ok: false, reason: `ch ${chId} out of active tier` };
            }
            if (visibleChannels.length > 0 && !visibleChannels.includes(chId)) {
                return { ok: false, reason: `ch ${chId} not in visible_channels` };
            }
            return { ok: true };
        }
        return { ok: false, reason: "forbidden for musician role" };
    }

    function isStructuralAction(address) {
        // Explicit structural/routing/plugin-insert/settings triggers locked in SHOW MODE
        return (
            /^\/olms\/ext\/routing(\/|$)/.test(address) ||
            /^\/olms\/ext\/plugin\/\d+\/active$/.test(address) ||
            /^\/olms\/link\//.test(address) ||
            /^\/olms\/settings\/latency\/run/.test(address) ||
            /^\/olms\/settings\/profile\/(apply|probe_usb)$/.test(address) ||
            /^\/olms\/settings\/xolms\//.test(address) ||
            /^\/olms\/node\/[^/]+\/(strip\/plugin\/(activate|deactivate)|olms\/net_insert\/enable|olms\/ext\/routing)(\/|$)/.test(address)
        );
    }

    function authorize(clientId, data, ctx) {
        const address = (data && data.address) || "";
        const args = (data && data.args) || [];
        const maxInputs = (ctx && ctx.maxInputs) || 48;
        const maxAux = (ctx && ctx.maxAux) || 16;
        const opState = (ctx && ctx.opState) || "show";

        // Auth endpoints are always allowed
        if (address.startsWith("/olms/auth/")) {
            return { allowed: true };
        }

        const s = sessions.get(clientId);
        if (!s || !s.authenticated) {
            return recordReject(clientId || "unknown", address, "unauthenticated");
        }

        if (s.role === "master") {
            if (opState === "show" && isStructuralAction(address)) {
                return recordReject(s.username, address, "blocked in SHOW MODE");
            }
            return { allowed: true, session: s };
        }

        // ADR-014 Dual-Engineer roles: preserve role identity without elevating to master in OLMS-Core DIY UI.
        if (s.role === "foh" || s.role === "monitor") {
            return recordReject(s.username, address, `role '${s.role}' requires X-OLMS dual-desk UI / control-hub`);
        }

        // Musician role: STRICT allowlist (blocks ALL raw Ardour OSC & non-assigned controls)
        if (!address.startsWith("/olms/mon/")) {
            return recordReject(s.username, address, "forbidden for musician role");
        }

        const check = isMusicianAllowedMonitor(address, s.aux_sends, s.visible_channels, maxInputs, maxAux);
        if (check.kind === "select_aux") {
            const raw = Array.isArray(args) && args[0] != null
                ? (typeof args[0] === "object" && "value" in args[0] ? args[0].value : args[0])
                : 0;
            const auxId = Number(raw);
            if (!Number.isInteger(auxId) || !s.aux_sends.includes(auxId)) {
                return recordReject(s.username, `${address}(${raw})`, `aux ${auxId} not assigned`);
            }
            return { allowed: true, session: s };
        }
        if (!check.ok) {
            return recordReject(s.username, address, check.reason);
        }
        return { allowed: true, session: s };
    }

    function authorizeExternal(profile, address, ctx) {
        const opState = (ctx && ctx.opState) || "show";
        const maxInputs = (ctx && ctx.maxInputs) || 48;
        const maxAux = (ctx && ctx.maxAux) || 16;
        const pid = (profile && profile.id) || "external";
        const role = (profile && profile.role) || "master";

        if (opState === "show" && isStructuralAction(address)) {
            return recordReject(`ext:${pid}`, address, "blocked in SHOW MODE");
        }

        if (role === "master") {
            return { allowed: true };
        }

        const auxSends = normalizeIntArray(profile && profile.aux_sends, 1, 16);
        const visCh = normalizeIntArray(profile && profile.visible_channels, 1, 48);
        let m;
        if ((m = address.match(/^\/olms\/ext\/aux\/(\d+)\/(fader|mute)$/))) {
            const auxId = Number(m[1]);
            if (auxId < 1 || auxId > maxAux || !auxSends.includes(auxId)) {
                return recordReject(`ext:${pid}`, address, `aux ${auxId} not assigned`);
            }
            return { allowed: true };
        }
        if ((m = address.match(/^\/olms\/ext\/aux\/(\d+)\/ch\/(\d+)\/(fader|enable)$/))) {
            const auxId = Number(m[1]);
            const chId = Number(m[2]);
            if (auxId < 1 || auxId > maxAux || !auxSends.includes(auxId)) {
                return recordReject(`ext:${pid}`, address, `aux ${auxId} not assigned`);
            }
            if (chId < 1 || chId > maxInputs) {
                return recordReject(`ext:${pid}`, address, `ch ${chId} out of tier`);
            }
            if (visCh.length > 0 && !visCh.includes(chId)) {
                return recordReject(`ext:${pid}`, address, `ch ${chId} not in visible_channels`);
            }
            return { allowed: true };
        }
        return recordReject(`ext:${pid}`, address, "forbidden for musician external profile");
    }

    function getSession(clientId) {
        return sessions.get(clientId) || null;
    }

    function getMasterClientIds() {
        const ids = [];
        for (const [cid, s] of sessions.entries()) {
            if (s.authenticated && s.role === "master") ids.push(cid);
        }
        return ids;
    }

    function getAllSessions() {
        return Array.from(sessions.values());
    }

    function getPublicPayload(session) {
        return {
            authenticated: Boolean(session.authenticated),
            username: session.username || "",
            role: session.role || "none",
            token: session.autoLocal ? "" : (session.token || ""),
            aux_sends: session.aux_sends || [],
            visible_channels: session.visible_channels || [],
            activeAux: session.activeAux || 0,
            autoLocal: Boolean(session.autoLocal),
            locked: Boolean(session.locked),
        };
    }

    function getStats() {
        const users = Object.keys(authData.users || {}).length;
        const active = [];
        for (const s of sessions.values()) {
            if (s.authenticated) {
                active.push(`${s.username}(${s.role})`);
            }
        }
        return {
            authFile: filePath,
            userCount: users,
            authError: authLoadError,
            activeClients: active.length,
            activeSummary: active.length ? active.join(", ") : "none",
            rejectedCount: rejectedCount,
            lastRejected: lastRejected || "-",
        };
    }

    loadAuthIfChanged(true);

    return {
        loadAuthIfChanged,
        handleClientOpen,
        handleClientClose,
        login,
        restoreByToken,
        lockOrLogout,
        authorize,
        authorizeExternal,
        getSession,
        getMasterClientIds,
        getAllSessions,
        getPublicPayload,
        getStats,
        isLoopback,
    };
}

module.exports = { createAuthManager };

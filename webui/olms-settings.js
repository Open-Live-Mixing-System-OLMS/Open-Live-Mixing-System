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
// OLMS Stage-Safety (SHOW/CONFIG), Health Telemetry & Settings Bridge (P2-03).
// - Read-only mtime-polled watchers: health.json, status.json, latency-test.json,
//   hardware-profile.json, and progressive X-OLMS calibration.json files.
// - Strict allowlisted least-privilege command runner (sudo -n /usr/bin/olms ...).
// - Zero shell execution, zero proprietary X-OLMS coupling.

"use strict";

const VALID_TIERS = new Set([8, 16, 24, 32, 40, 48]);
const VALID_BUFFERS = new Set(["32:2", "32:3", "64:2", "64:3", "128:2", "128:3"]);
const VALID_CEILINGS = [60, 65, 70, 75, 80];
const VALID_LATENCY_MODES = new Set(["full", "software-only", "hardware-only"]);
const ALLOWED_SUBCOMMANDS = new Set(["show-mode", "config-mode", "latency-test", "probe-usb", "set-profile"]);
const CONFIRM_TIMEOUT_MS = 15000;

function snapCeiling(val) {
    const n = Number(val);
    if (!Number.isFinite(n)) return 70;
    const clamped = Math.max(60, Math.min(80, n));
    return Math.round(clamped / 5) * 5;
}

function createSettingsBridge(opts) {
    const fs = opts.fs;
    const childProcess = opts.childProcess;
    const paths = opts.paths || {};
    const emitMasters = opts.emitMasters || function () {};
    const getStatus = opts.getStatus || function () { return {}; };
    const onStatusRefresh = opts.onStatusRefresh || function () {};
    const onProfileRefresh = opts.onProfileRefresh || function () {};

    const healthFile = paths.healthFile || "/run/olms/health.json";
    const latencyFile = paths.latencyFile || "/run/olms/latency-test.json";
    const hwProfileFile = paths.hwProfileFile || "/etc/olms/hardware-profile.json";
    const calibrationFile = paths.calibrationFile || "/var/lib/olms/profiles/calibration.json";
    const calibrationRunFile = paths.calibrationRunFile || "/run/olms/calibration.json";
    const olmsBin = paths.olmsBin || "/usr/bin/olms";
    const sudoBin = paths.sudoBin || "sudo";

    let healthMtime = -1;
    let latencyMtime = -1;
    let hwProfileMtime = -1;
    let calibrationMtime = -1;
    let calibrationRunMtime = -1;

    let confirmPending = false;
    let confirmTimer = null;
    let cmdBusy = false;
    let lastCmdStatus = "Idle.";

    let selectedTier = 8;
    let selectedBuffer = "64:3";
    let lastUsbProbeSummary = "";

    let cachedHealth = null;
    let cachedLatency = null;
    let cachedProfile = null;
    let cachedCal = null;
    let cachedCalRun = null;
    let runtimeCeilingPct = 70;
    let xolmsAvailable = false;

    function getMtime(p) {
        try {
            return fs.statSync(p).mtimeMs;
        } catch (_) {
            return 0;
        }
    }

    function readJsonSafe(p) {
        try {
            return JSON.parse(fs.readFileSync(p, "utf8"));
        } catch (_) {
            return null;
        }
    }

    function clearConfirmTimer() {
        if (confirmTimer) {
            clearTimeout(confirmTimer);
            confirmTimer = null;
        }
    }

    function setCmdStatus(msg) {
        lastCmdStatus = String(msg || "");
        emitMasters("/olms/safety/cmd_status", lastCmdStatus);
    }

    function getOpState() {
        const st = getStatus() || {};
        return String(st.op_state || "show").toLowerCase() === "config" ? "config" : "show";
    }

    // --- Emitters ---
    function pushHealth() {
        const h = cachedHealth;
        if (!h || typeof h !== "object") {
            emitMasters("/olms/health/status", "UNKNOWN");
            emitMasters("/olms/health/badge", "HLTH: -");
            emitMasters("/olms/health/cpu_temp", "n/a");
            emitMasters("/olms/health/thermal_throttle", "n/a");
            emitMasters("/olms/health/root_free", "n/a");
            emitMasters("/olms/health/rec_free", "n/a");
            emitMasters("/olms/health/power_smart", "n/a");
            emitMasters("/olms/health/updated_at", "-");
            return;
        }
        const status = String(h.status || "unknown").toUpperCase();
        const tempStr = h.cpu_temp_c != null ? `${h.cpu_temp_c} C` : "n/a";
        const throttled = Boolean(h.thermal_throttle);
        const rootFree = h.root_free_pct != null ? `${Number(h.root_free_pct).toFixed(1)}%` : "n/a";
        const recMount = h.rec_mount || "/mnt/olms-rec";
        const recFree = h.rec_mounted && h.rec_free_pct != null
            ? `${Number(h.rec_free_pct).toFixed(1)}% (${recMount})`
            : `not mounted (${recMount})`;
        const acStr = h.ac_online === false ? "AC:BATTERY/OFF" : "AC:ON";
        const smartStr = h.smart_ok === false ? "SMART:WARN" : "SMART:OK";
        const badge = throttled
            ? `HLTH:${status} THROTTLE!`
            : `HLTH:${status} ${h.cpu_temp_c != null ? h.cpu_temp_c + "C" : "n/a"}`;

        emitMasters("/olms/health/status", status);
        emitMasters("/olms/health/badge", badge);
        emitMasters("/olms/health/cpu_temp", tempStr);
        emitMasters("/olms/health/thermal_throttle", throttled ? "ALERT: THROTTLING" : "OK");
        emitMasters("/olms/health/root_free", rootFree);
        emitMasters("/olms/health/rec_free", recFree);
        emitMasters("/olms/health/power_smart", `${acStr} | ${smartStr}`);
        emitMasters("/olms/health/updated_at", String(h.updated_at || "-"));
    }

    function pushSafetyAndUsb() {
        const st = getStatus() || {};
        const op = getOpState();
        const isCfg = op === "config" ? 1 : 0;
        const missingRaw = Array.isArray(st.missing_usb)
            ? st.missing_usb.filter(Boolean)
            : (typeof st.missing_usb === "string" && st.missing_usb ? st.missing_usb.split(",").filter(Boolean) : []);
        const hasMissing = missingRaw.length > 0;
        const missingText = missingRaw.join(", ");

        emitMasters("/olms/safety/is_config", isCfg);
        emitMasters("/olms/safety/mode_badge", isCfg ? "CONFIG (MUTED)" : "SHOW (LOCKED)");
        emitMasters(
            "/olms/safety/mode_text",
            isCfg
                ? "CONFIG MODE — Physical I/O muted; structural & profile edits unlocked."
                : "SHOW MODE — Live stage protection active; structural & profile edits locked."
        );
        emitMasters("/olms/safety/confirm_pending", confirmPending ? 1 : 0);
        emitMasters("/olms/safety/cmd_status", lastCmdStatus);
        emitMasters("/olms/health/usb_alert", hasMissing ? 1 : 0);
        emitMasters("/olms/health/usb_status", hasMissing ? `MISSING: ${missingText}` : "OK");
        emitMasters(
            "/olms/health/usb_action",
            hasMissing
                ? `Reconnect USB audio interface (${missingText}) to resume boot automatically.`
                : "All expected USB audio devices online."
        );
    }

    function pushLatency() {
        const l = cachedLatency;
        if (!l || typeof l !== "object") {
            emitMasters("/olms/settings/latency/sw_ms", "-");
            emitMasters("/olms/settings/latency/hw_ms", "-");
            emitMasters("/olms/settings/latency/meta", "-");
            emitMasters("/olms/settings/latency/measured_at", "-");
            emitMasters("/olms/settings/latency/status", "No measurement yet.");
            return;
        }
        const sw = l.software_rtl_ms != null ? `${l.software_rtl_ms} ms` : "n/a";
        const hw = l.hardware_rtl_ms != null ? `${l.hardware_rtl_ms} ms` : "n/a";
        const mode = l.mode || "full";
        const st = String(l.status || "ok").toUpperCase();
        const msg = l.message || "";
        emitMasters("/olms/settings/latency/sw_ms", sw);
        emitMasters("/olms/settings/latency/hw_ms", hw);
        emitMasters("/olms/settings/latency/meta", `buf=${l.buffer || "?"} @ ${l.sample_rate || "?"} Hz (${mode})`);
        emitMasters("/olms/settings/latency/measured_at", String(l.measured_at || "-"));
        emitMasters("/olms/settings/latency/status", msg ? `${st}: ${msg}` : st);
    }

    function formatExpectedUsb(list) {
        if (!Array.isArray(list) || list.length === 0) return "None recorded.";
        return list
            .map((c) => `${c.name || c.vid_pid || "USB"} (${c.vid_pid || "?"}) IN=${c.capture_ch || "?"} OUT=${c.playback_ch || "?"}`)
            .join(" | ");
    }

    function pushProfile() {
        const p = cachedProfile;
        if (p && typeof p === "object" && p.active_profile) {
            const ap = p.active_profile;
            const summary = `tier=${ap.tier || "?"}ch | buf=${ap.buffer || "?"} | ${ap.sample_rate || "?"} Hz | ${ap.bit_depth || "?"}-bit | role=${p.role || "console"} | session=${ap.session_name || "-"}`;
            emitMasters("/olms/settings/profile/current", summary);
            emitMasters("/olms/settings/profile/usb_summary", lastUsbProbeSummary || formatExpectedUsb(p.expected_usb));
        } else {
            emitMasters("/olms/settings/profile/current", "No hardware profile found.");
            emitMasters("/olms/settings/profile/usb_summary", lastUsbProbeSummary || "-");
        }
        emitMasters("/olms/settings/profile/sel_tier", String(selectedTier));
        emitMasters("/olms/settings/profile/sel_buffer", selectedBuffer);
    }

    function getRawAlternatives(cal) {
        if (!cal || typeof cal !== "object") return [];
        if (Array.isArray(cal.alternatives)) return cal.alternatives;
        if (Array.isArray(cal.profiles)) return cal.profiles;
        return [];
    }

    function filterAlternatives(cal, ceilingPct) {
        const raw = getRawAlternatives(cal);
        return raw.filter((item) => {
            if (!item || typeof item !== "object") return false;
            if (item.xruns != null && Number(item.xruns) > 0) return false;
            const cpu = item.peak_cpu_pct != null ? Number(item.peak_cpu_pct) : (item.cpu_pct != null ? Number(item.cpu_pct) : null);
            if (cpu != null && Number.isFinite(cpu) && cpu > ceilingPct) return false;
            return true;
        });
    }

    function pushXolms() {
        if (!xolmsAvailable || !cachedCal) {
            emitMasters("/olms/xolms/available", 0);
            emitMasters("/olms/xolms/cpu_ceiling_pct", 70);
            emitMasters("/olms/xolms/cpu_ceiling_text", "-");
            emitMasters("/olms/xolms/alternatives_text", "-");
            emitMasters("/olms/xolms/alternatives_json", "[]");
            emitMasters("/olms/xolms/run_status", "idle");
            return;
        }
        const filtered = filterAlternatives(cachedCal, runtimeCeilingPct);
        const altText = filtered.length > 0
            ? filtered
                .map((a) => {
                    const label = a.label || `${a.tier || "?"}ch @ ${a.buffer || "?"}`;
                    const cpu = a.peak_cpu_pct != null ? `${a.peak_cpu_pct}%` : (a.cpu_pct != null ? `${a.cpu_pct}%` : "n/a");
                    const xr = a.xruns != null ? a.xruns : 0;
                    return `${label} (CPU ${cpu}, ${xr} X-runs)`;
                })
                .join(" | ")
            : `No alternatives within ${runtimeCeilingPct}% ceiling.`;

        let runStatus = "idle";
        if (cachedCalRun && typeof cachedCalRun === "object") {
            const state = cachedCalRun.state || cachedCalRun.status || "running";
            const pct = cachedCalRun.progress_pct != null ? ` ${cachedCalRun.progress_pct}%` : "";
            const msg = cachedCalRun.message ? ` — ${cachedCalRun.message}` : "";
            runStatus = `${state}${pct}${msg}`;
        }

        emitMasters("/olms/xolms/available", 1);
        emitMasters("/olms/xolms/cpu_ceiling_pct", runtimeCeilingPct);
        emitMasters("/olms/xolms/cpu_ceiling_text", `${runtimeCeilingPct}% (60-80%, step 5%)`);
        emitMasters("/olms/xolms/alternatives_text", altText);
        emitMasters("/olms/xolms/alternatives_json", JSON.stringify(filtered));
        emitMasters("/olms/xolms/run_status", runStatus);
    }

    function pushAll() {
        pushHealth();
        pushSafetyAndUsb();
        pushLatency();
        pushProfile();
        pushXolms();
    }

    // --- Watchers ---
    function pollHealth(force) {
        const mt = getMtime(healthFile);
        if (!force && mt === healthMtime) return;
        healthMtime = mt;
        cachedHealth = mt > 0 ? readJsonSafe(healthFile) : null;
        pushHealth();
    }

    function pollLatency(force) {
        const mt = getMtime(latencyFile);
        if (!force && mt === latencyMtime) return;
        latencyMtime = mt;
        cachedLatency = mt > 0 ? readJsonSafe(latencyFile) : null;
        pushLatency();
    }

    function pollProfile(force) {
        const mt = getMtime(hwProfileFile);
        if (!force && mt === hwProfileMtime) return;
        hwProfileMtime = mt;
        cachedProfile = mt > 0 ? readJsonSafe(hwProfileFile) : null;
        if (cachedProfile && cachedProfile.active_profile) {
            const t = Number(cachedProfile.active_profile.tier);
            const b = String(cachedProfile.active_profile.buffer || "");
            if (VALID_TIERS.has(t)) selectedTier = t;
            if (VALID_BUFFERS.has(b)) selectedBuffer = b;
        }
        pushProfile();
    }

    function pollCalibration(force) {
        const mt = getMtime(calibrationFile);
        const rmt = getMtime(calibrationRunFile);
        if (!force && mt === calibrationMtime && rmt === calibrationRunMtime) return;

        if (force || mt !== calibrationMtime) {
            calibrationMtime = mt;
            if (mt > 0) {
                const parsed = readJsonSafe(calibrationFile);
                if (parsed && typeof parsed === "object") {
                    cachedCal = parsed;
                    xolmsAvailable = true;
                    const rawCeil = parsed.cpu_ceiling_pct != null ? parsed.cpu_ceiling_pct : parsed.cpu_safety_ceiling_pct;
                    runtimeCeilingPct = rawCeil != null ? snapCeiling(rawCeil) : 70;
                } else {
                    cachedCal = null;
                    xolmsAvailable = false;
                }
            } else {
                cachedCal = null;
                xolmsAvailable = false;
            }
        }
        if (force || rmt !== calibrationRunMtime) {
            calibrationRunMtime = rmt;
            cachedCalRun = rmt > 0 ? readJsonSafe(calibrationRunFile) : null;
        }
        pushXolms();
    }

    function poll(force) {
        pollHealth(force);
        pollLatency(force);
        pollProfile(force);
        pollCalibration(force);
    }

    function onStatusChanged() {
        if (getOpState() === "config" && confirmPending) {
            confirmPending = false;
            clearConfirmTimer();
        }
        pushSafetyAndUsb();
    }

    // --- Strict Allowlisted Least-Privilege Runner ---
    function runAllowedOlmsCommand(subcmd, args, timeoutMs, cb) {
        if (!ALLOWED_SUBCOMMANDS.has(subcmd)) {
            const errMsg = `Rejected disallowed subcommand: ${subcmd}`;
            setCmdStatus(errMsg);
            if (cb) cb(new Error(errMsg), "", "");
            return false;
        }
        if (cmdBusy) {
            setCmdStatus("Busy — wait for current operation to finish.");
            if (cb) cb(new Error("busy"), "", "");
            return false;
        }
        if (!childProcess || typeof childProcess.execFile !== "function") {
            const errMsg = "Command runner unavailable.";
            setCmdStatus(errMsg);
            if (cb) cb(new Error(errMsg), "", "");
            return false;
        }
        const argv = ["-n", olmsBin, subcmd].concat(args || []);
        cmdBusy = true;
        childProcess.execFile(
            sudoBin,
            argv,
            { shell: false, timeout: timeoutMs || 20000, maxBuffer: 256 * 1024 },
            (err, stdout, stderr) => {
                cmdBusy = false;
                if (cb) cb(err, String(stdout || ""), String(stderr || ""));
            }
        );
        return true;
    }

    // --- Stage-Safety Two-Step Gate ---
    function requestConfigMode() {
        if (getOpState() === "config") {
            setCmdStatus("Already in CONFIG MODE (physical I/O muted).");
            pushSafetyAndUsb();
            return;
        }
        confirmPending = true;
        clearConfirmTimer();
        confirmTimer = setTimeout(() => {
            confirmPending = false;
            confirmTimer = null;
            setCmdStatus("CONFIG confirmation timed out — remained in SHOW MODE.");
            pushSafetyAndUsb();
        }, CONFIRM_TIMEOUT_MS);
        setCmdStatus("Confirm CONFIG MODE within 15 s (will MUTE physical I/O).");
        pushSafetyAndUsb();
    }

    function cancelConfigMode() {
        confirmPending = false;
        clearConfirmTimer();
        setCmdStatus("CONFIG request cancelled — remained in SHOW MODE.");
        pushSafetyAndUsb();
    }

    function confirmConfigMode() {
        if (!confirmPending) {
            setCmdStatus("Rejected: click 'Request CONFIG MODE' first.");
            pushSafetyAndUsb();
            return false;
        }
        confirmPending = false;
        clearConfirmTimer();
        setCmdStatus("Entering CONFIG MODE (muting physical I/O)...");
        pushSafetyAndUsb();
        return runAllowedOlmsCommand("config-mode", [], 15000, (err, _out, errOut) => {
            if (err) {
                setCmdStatus(`CONFIG MODE failed: ${errOut.trim() || err.message}`);
            } else {
                setCmdStatus("CONFIG MODE active — physical I/O muted.");
            }
            onStatusRefresh();
            pushSafetyAndUsb();
        });
    }

    function enterShowMode() {
        confirmPending = false;
        clearConfirmTimer();
        setCmdStatus("Returning to SHOW MODE...");
        pushSafetyAndUsb();
        return runAllowedOlmsCommand("show-mode", [], 15000, (err, _out, errOut) => {
            if (err) {
                setCmdStatus(`SHOW MODE failed: ${errOut.trim() || err.message}`);
            } else {
                setCmdStatus("SHOW MODE active — live edits locked.");
            }
            onStatusRefresh();
            pushSafetyAndUsb();
        });
    }

    // --- CONFIG-only Settings Actions ---
    function requireConfig(actionName) {
        if (getOpState() !== "config") {
            setCmdStatus(`Blocked in SHOW MODE: enter CONFIG MODE before ${actionName}.`);
            return false;
        }
        return true;
    }

    function runLatencyTest(mode) {
        if (!requireConfig("latency-test")) return false;
        const m = String(mode || "full");
        if (!VALID_LATENCY_MODES.has(m)) {
            setCmdStatus(`Invalid latency test mode: ${m}`);
            return false;
        }
        const extra = m === "software-only" ? ["--software-only"] : (m === "hardware-only" ? ["--hardware-only"] : []);
        setCmdStatus(`Running RTL latency test (${m})...`);
        return runAllowedOlmsCommand("latency-test", extra, 30000, (err, _out, errOut) => {
            if (err) {
                setCmdStatus(`Latency test failed: ${errOut.trim() || err.message}`);
            } else {
                setCmdStatus(`Latency test (${m}) complete.`);
            }
            pollLatency(true);
        });
    }

    function probeUsb() {
        if (!requireConfig("probe-usb")) return false;
        setCmdStatus("Probing USB audio interfaces...");
        return runAllowedOlmsCommand("probe-usb", ["--json"], 15000, (err, stdout, errOut) => {
            if (err) {
                setCmdStatus(`USB probe failed: ${errOut.trim() || err.message}`);
                return;
            }
            try {
                const cards = JSON.parse(stdout || "[]");
                if (!Array.isArray(cards) || cards.length === 0) {
                    lastUsbProbeSummary = "No USB audio interfaces detected.";
                } else {
                    lastUsbProbeSummary = cards
                        .map((c) => `card ${c.card}: ${c.name} (${c.vid_pid}) IN=${c.capture_ch} OUT=${c.playback_ch} depth=${c.recommended_bit_depth}b`)
                        .join(" | ");
                }
                emitMasters("/olms/settings/profile/usb_summary", lastUsbProbeSummary);
                setCmdStatus(`USB probe complete (${Array.isArray(cards) ? cards.length : 0} device(s)).`);
            } catch (e) {
                setCmdStatus(`USB probe parse error: ${e.message}`);
            }
        });
    }

    function applyProfile(tierArg, bufferArg) {
        if (!requireConfig("set-profile")) return false;
        const tierNum = Number(tierArg != null ? tierArg : selectedTier);
        const bufStr = String(bufferArg != null ? bufferArg : selectedBuffer).trim();
        if (!Number.isInteger(tierNum) || !VALID_TIERS.has(tierNum)) {
            setCmdStatus(`Rejected invalid tier: ${tierArg}`);
            return false;
        }
        if (!VALID_BUFFERS.has(bufStr)) {
            setCmdStatus(`Rejected invalid buffer: ${bufStr}`);
            return false;
        }
        selectedTier = tierNum;
        selectedBuffer = bufStr;
        setCmdStatus(`Applying profile ${tierNum}ch @ ${bufStr} (rebuilding/restarting engine)...`);
        return runAllowedOlmsCommand("set-profile", ["--tier", String(tierNum), "--buffer", bufStr, "--apply"], 90000, (err, _out, errOut) => {
            if (err) {
                setCmdStatus(`Profile apply failed: ${errOut.trim() || err.message}`);
            } else {
                setCmdStatus(`Profile applied: ${tierNum}ch @ ${bufStr}.`);
            }
            pollProfile(true);
            onProfileRefresh();
            onStatusRefresh();
        });
    }

    function setXolmsCpuCeiling(val) {
        if (!xolmsAvailable || !cachedCal) {
            setCmdStatus("X-OLMS calibration.json not present.");
            return false;
        }
        if (!requireConfig("CPU safety ceiling change")) return false;
        const snapped = snapCeiling(val);
        if (!VALID_CEILINGS.includes(snapped)) {
            setCmdStatus(`Rejected invalid CPU ceiling: ${val}`);
            return false;
        }
        runtimeCeilingPct = snapped;
        cachedCal.cpu_ceiling_pct = snapped;
        try {
            const dir = calibrationFile.slice(0, calibrationFile.lastIndexOf("/")) || ".";
            const tmp = `${dir}/.calibration.tmp.${process.pid}.${Date.now()}`;
            fs.writeFileSync(tmp, JSON.stringify(cachedCal, null, 2) + "\n", "utf8");
            fs.chmodSync(tmp, 0o664);
            fs.renameSync(tmp, calibrationFile);
            calibrationMtime = getMtime(calibrationFile);
            setCmdStatus(`X-OLMS CPU safety ceiling saved: ${snapped}%.`);
        } catch (_) {
            setCmdStatus(`X-OLMS CPU safety ceiling updated (runtime only): ${snapped}%.`);
        }
        pushXolms();
        return true;
    }

    function handleAddress(address, args) {
        const v0 = Array.isArray(args) && args.length > 0
            ? (args[0] && typeof args[0] === "object" && "value" in args[0] ? args[0].value : args[0])
            : 0;

        if (address === "/olms/safety/request_config") {
            if (Number(v0) !== 0) requestConfigMode();
            return true;
        }
        if (address === "/olms/safety/cancel_config") {
            if (Number(v0) !== 0) cancelConfigMode();
            return true;
        }
        if (address === "/olms/safety/confirm_config") {
            if (Number(v0) !== 0) confirmConfigMode();
            return true;
        }
        if (address === "/olms/safety/enter_show") {
            if (Number(v0) !== 0) enterShowMode();
            return true;
        }
        if (address === "/olms/settings/latency/run") {
            if (Number(v0) !== 0) runLatencyTest("full");
            return true;
        }
        if (address === "/olms/settings/latency/run_sw") {
            if (Number(v0) !== 0) runLatencyTest("software-only");
            return true;
        }
        if (address === "/olms/settings/latency/run_hw") {
            if (Number(v0) !== 0) runLatencyTest("hardware-only");
            return true;
        }
        if (address === "/olms/settings/profile/probe_usb") {
            if (Number(v0) !== 0) probeUsb();
            return true;
        }
        if (address === "/olms/settings/profile/sel_tier") {
            const t = Number(v0);
            if (Number.isInteger(t) && VALID_TIERS.has(t)) {
                selectedTier = t;
                emitMasters("/olms/settings/profile/sel_tier", String(selectedTier));
            } else {
                setCmdStatus(`Invalid tier selection: ${v0}`);
            }
            return true;
        }
        if (address === "/olms/settings/profile/sel_buffer") {
            const b = String(v0 || "").trim();
            if (VALID_BUFFERS.has(b)) {
                selectedBuffer = b;
                emitMasters("/olms/settings/profile/sel_buffer", selectedBuffer);
            } else {
                setCmdStatus(`Invalid buffer selection: ${v0}`);
            }
            return true;
        }
        if (address === "/olms/settings/profile/apply") {
            if (Number(v0) !== 0) applyProfile(selectedTier, selectedBuffer);
            return true;
        }
        if (address === "/olms/settings/xolms/cpu_ceiling") {
            setXolmsCpuCeiling(v0);
            return true;
        }
        return false;
    }

    function stop() {
        clearConfirmTimer();
        confirmPending = false;
    }

    return {
        poll,
        pushAll,
        onStatusChanged,
        handleAddress,
        stop,
        requestConfigMode,
        cancelConfigMode,
        confirmConfigMode,
        enterShowMode,
        runLatencyTest,
        probeUsb,
        applyProfile,
        setXolmsCpuCeiling,
        getState: () => ({
            confirmPending,
            cmdBusy,
            selectedTier,
            selectedBuffer,
            xolmsAvailable,
            runtimeCeilingPct,
            lastCmdStatus,
        }),
    };
}

module.exports = { createSettingsBridge, VALID_TIERS, VALID_BUFFERS, VALID_CEILINGS };

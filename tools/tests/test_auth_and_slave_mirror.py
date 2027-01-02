#!/usr/bin/env python3
# Copyright (C) 2026 Francesco Nano
#
# This file is part of the Open Live Mixing System (OLMS).
#
# OLMS is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# Created with AI collaboration. Visit: https://openlivemixingsystem.org/

"""Isolated /tmp tests for Part 1 (single-field passcode auth & 4 roles)
and Part 2 (aoip-bridge.py Slave Pre-DSP / PostInstrumentFx tap patching)."""

import importlib.util
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
VALIDATOR = REPO / "tools" / "olms-auth-validate.py"
AUTH_EXAMPLE = REPO / "config" / "auth.json.example"
AUTH_JS = REPO / "webui" / "olms-auth.js"
DIAG_JSON = REPO / "webui" / "olms-diag.json"
AOIP_BRIDGE = REPO / "lib" / "olms" / "aoip-bridge.py"


def assert_true(cond, msg):
    if not cond:
        raise AssertionError(msg)


def test_validator_and_reset():
    # 1. Canonical auth.json.example passes with default_master_passcode=True
    r = subprocess.run(
        [sys.executable, str(VALIDATOR), "--file", str(AUTH_EXAMPLE), "--json"],
        capture_output=True, text=True, check=False,
    )
    assert_true(r.returncode == 0, f"auth.json.example failed: {r.stderr} {r.stdout}")
    out = json.loads(r.stdout)
    assert_true(out["ok"] is True, f"expected ok=True: {out}")
    assert_true(out["default_master_passcode"] is True, f"expected default warn: {out}")

    with tempfile.TemporaryDirectory(prefix="olms_auth_test_") as td:
        tf = Path(td) / "auth.json"
        # 2. Duplicate active passcode rejected
        dup = json.loads(AUTH_EXAMPLE.read_text(encoding="utf-8"))
        dup["users"]["foh"]["passcode"] = "0000"
        tf.write_text(json.dumps(dup), encoding="utf-8")
        r = subprocess.run([sys.executable, str(VALIDATOR), "--file", str(tf)], capture_output=True, text=True)
        assert_true(r.returncode == 1 and "duplicate passcode" in r.stderr.lower(), f"dup not caught: {r.stderr}")

        # 3. Legacy password alias accepted & non-default master clears warning
        legacy = {
            "users": {
                "admin": {"password": "custom-master-pin", "role": "master", "token": "t1"},
                "m1": {"password": "m1pin", "role": "musician", "aux_sends": [1], "token": "t2"},
            },
            "roles": {"master": [], "musician": []},
        }
        tf.write_text(json.dumps(legacy), encoding="utf-8")
        r = subprocess.run([sys.executable, str(VALIDATOR), "--file", str(tf), "--json"], capture_output=True, text=True)
        assert_true(r.returncode == 0, f"legacy failed: {r.stderr}")
        out2 = json.loads(r.stdout)
        assert_true(out2["default_master_passcode"] is False, f"expected warn False: {out2}")

        # 4. --reset backs up old file & restores canonical defaults
        r = subprocess.run([sys.executable, str(VALIDATOR), "--file", str(tf), "--reset", "--json"], capture_output=True, text=True)
        assert_true(r.returncode == 0, f"reset failed: {r.stderr} {r.stdout}")
        res = json.loads(r.stdout)
        assert_true(res["reset"] is True and res["backup"] and Path(res["backup"]).is_file(), f"bad reset: {res}")
        reset_data = json.loads(tf.read_text(encoding="utf-8"))
        assert_true(reset_data["users"]["admin"]["passcode"] == "0000", "reset admin passcode")
        assert_true(reset_data["users"]["foh"]["passcode"] == "1000", "reset foh passcode")
        assert_true(reset_data["users"]["monitor"]["passcode"] == "2000", "reset monitor passcode")
        active_mus = [u for u in reset_data["users"].values() if u.get("role") == "musician" and u.get("enabled", True)]
        assert_true(len(active_mus) == 0, f"expected 0 active musicians by default, got {active_mus}")

        # 5. olms auth-reset CLI wrapper works on /tmp target
        r = subprocess.run([str(REPO / "bin" / "olms"), "auth-reset", "--file", str(tf)], capture_output=True, text=True)
        assert_true(r.returncode == 0, f"olms auth-reset failed: {r.stderr} {r.stdout}")

    print("[PASS] validator + unique passcode + legacy password + olms auth-reset")


def test_webui_auth_js_and_diag_mask():
    # Verify diagnostic login mask has NO username field and single passcode input
    diag = json.loads(DIAG_JSON.read_text(encoding="utf-8"))
    ids = set()
    def walk(node):
        if isinstance(node, dict):
            if "id" in node:
                ids.add(node["id"])
            for w in node.get("widgets", []) or []:
                walk(w)
    walk(diag["content"])
    assert_true("login_passcode" in ids, "missing login_passcode in olms-diag.json")
    assert_true("login_username" not in ids, "login_username must be removed from olms-diag.json")
    assert_true("login_user_lbl" not in ids, "login_user_lbl must be removed from olms-diag.json")
    assert_true("tb_auth_default_warn" in ids, "missing tb_auth_default_warn badge")

    with tempfile.TemporaryDirectory(prefix="olms_auth_js_") as td:
        tf = Path(td) / "auth.json"
        data = json.loads(AUTH_EXAMPLE.read_text(encoding="utf-8"))
        data["users"]["drums"] = {
            "label": "Drums",
            "passcode": "3333",
            "role": "musician",
            "enabled": True,
            "aux_sends": [2],
            "visible_channels": [1, 2],
            "token": "tok_drums",
        }
        tf.write_text(json.dumps(data), encoding="utf-8")

        js = f"""
const fs = require("fs");
const assert = require("assert");
const {{ createAuthManager }} = require({json.dumps(str(AUTH_JS))});
const mgr = createAuthManager(fs, {json.dumps(str(tf))});

// Loopback auto-login in --local mode + Lock/Switch
const loc = mgr.handleClientOpen("c_local", "127.0.0.1", "local");
assert.strictEqual(loc.authenticated, true);
assert.strictEqual(loc.role, "master");
assert.strictEqual(mgr.isMasterUsingDefaultPasscode(), true);
const locked = mgr.lockOrLogout("c_local");
assert.strictEqual(locked.authenticated, false);
assert.strictEqual(locked.locked, true);

// Single-field login: master OK in Single Engineer
const rm = mgr.login("c1", "0000", {{ consoleMode: "single" }});
assert.strictEqual(rm.ok, true);
assert.strictEqual(rm.session.role, "master");
assert.strictEqual(rm.session.label, "Master");

// Single-field login: foh/monitor BLOCKED in Single Engineer
assert.strictEqual(mgr.login("c2", "1000", {{ consoleMode: "single" }}).ok, false);
assert.strictEqual(mgr.login("c3", "2000", {{ consoleMode: "single" }}).ok, false);

// Single-field login: foh/monitor ACTIVE in Dual Engineer
const rf = mgr.login("c2", "1000", {{ consoleMode: "dual" }});
const rmon = mgr.login("c3", "2000", {{ consoleMode: "dual" }});
assert.strictEqual(rf.ok, true);
assert.strictEqual(rmon.ok, true);
assert.strictEqual(rf.session.role, "foh");
assert.strictEqual(rmon.session.role, "monitor");

// Blind desk isolation in Dual Engineer
assert.strictEqual(mgr.authorize("c2", {{ address: "/strip/fader", args: [1, 0.5] }}, {{ consoleMode: "dual" }}).allowed, true);
assert.strictEqual(mgr.authorize("c2", {{ address: "/olms/mon_ch/trim", args: [1, 1.0] }}, {{ consoleMode: "dual" }}).allowed, false);
assert.strictEqual(mgr.authorize("c3", {{ address: "/olms/mon_ch/trim", args: [1, 1.0] }}, {{ consoleMode: "dual" }}).allowed, true);
assert.strictEqual(mgr.authorize("c3", {{ address: "/master/fader", args: [0.5] }}, {{ consoleMode: "dual" }}).allowed, false);
// Revoked immediately if switched back to Single Engineer
assert.strictEqual(mgr.authorize("c2", {{ address: "/strip/fader", args: [1, 0.5] }}, {{ consoleMode: "single" }}).allowed, false);

// Musician aux_sends + visible_channels
const rmus = mgr.login("c4", "3333", {{ consoleMode: "single" }});
assert.strictEqual(rmus.ok, true);
assert.strictEqual(rmus.session.label, "Drums");
assert.strictEqual(mgr.authorize("c4", {{ address: "/olms/mon/aux/2/ch/1/fader", args: [0.5] }}, {{ consoleMode: "single" }}).allowed, true);
assert.strictEqual(mgr.authorize("c4", {{ address: "/olms/mon/aux/2/ch/5/fader", args: [0.5] }}, {{ consoleMode: "single" }}).allowed, false);
assert.strictEqual(mgr.authorize("c4", {{ address: "/olms/mon/aux/1/fader", args: [0.5] }}, {{ consoleMode: "single" }}).allowed, false);

// Disabled example musician cannot restore
assert.strictEqual(mgr.restoreByToken("c5", "tok_olms_musician_1", "prod", {{ consoleMode: "dual" }}).ok, false);
console.log("[PASS] webui/olms-auth.js single-field + 4-role + Dual gate + local auto-master");
"""
        r = subprocess.run(["node", "-e", js], capture_output=True, text=True, check=False)
        assert_true(r.returncode == 0, f"node auth test failed: {r.stdout}\n{r.stderr}")
        print(r.stdout.strip())


def test_aoip_bridge_slave_pre_dsp_tap():
    spec = importlib.util.spec_from_file_location("aoip_bridge", str(AOIP_BRIDGE))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)

    connected = []
    osc_sent = []

    class DummyProc:
        def __init__(self, key, cmd, cpu_affinity=None):
            self.key = key
            self.cmd = cmd
            self.asrc_ratio = None
        def ensure_running(self):
            return True
        def stop(self):
            pass

    orig_conn = mod.jack_ensure_connected
    orig_osc = mod.send_osc
    orig_proc = mod.ManagedProc
    try:
        mod.jack_ensure_connected = lambda src, dst, _p, _c: (connected.append((src, dst)) or True)
        mod.send_osc = lambda path, types, *args: (osc_sent.append((path, types, args)) or True)
        mod.ManagedProc = DummyProc

        cfg = mod.load_shell_conf(Path("/nonexistent"))
        cfg["OLMS_NET_NODE_ROLE"] = "slave-stagebox"
        cfg["OLMS_NET_MASTER_IP"] = "192.168.10.2"
        cfg["OLMS_NET_ZITA_CHANNELS_UP"] = "2"
        cfg["OLMS_NET_ZITA_CHANNELS_DOWN"] = "2"
        cfg["OLMS_NET_SLAVE_POST_INST_FX_CHANNELS"] = "2"

        d = mod.AoipBridgeDaemon(cfg)
        ports = {
            "system:capture_1", "system:capture_2",
            "olms-engine:ch_01", "olms-engine:ch_02",
            "olms-engine:ch_01_tap", "olms-engine:ch_02_tap",
            "olms-tx-master:in_1", "olms-tx-master:in_2",
            "olms-rx-master:out_1", "olms-rx-master:out_2",
            "olms-engine:media_b_in_L", "olms-engine:media_b_in_R",
        }
        d._reconcile_slave_stagebox(ports, {})
        assert_true(("system:capture_1", "olms-engine:ch_01") in connected, f"missing capture->ch1: {connected}")
        assert_true(("olms-engine:ch_01_tap", "olms-tx-master:in_1") in connected, f"missing ch1_tap->tx: {connected}")
        assert_true(("olms-engine:ch_02_tap", "olms-tx-master:in_2") in connected, f"missing ch2_tap->tx: {connected}")
        assert_true(("system:capture_1", "olms-tx-master:in_1") not in connected, "must use tap port, not raw capture")
        assert_true(("/olms/ch/slave_tap", "ii", (2, 1)) in osc_sent, f"missing post-inst-fx OSC: {osc_sent}")
        assert_true(not any(x[2][0] == 1 for x in osc_sent if x[0] == "/olms/ch/slave_tap"), "ch1 should stay Pre-DSP")
    finally:
        mod.jack_ensure_connected = orig_conn
        mod.send_osc = orig_osc
        mod.ManagedProc = orig_proc
        d.telem_sock.close()

    print("[PASS] aoip-bridge.py Slave Pre-DSP tap + Post-Instrument-FX OSC config")


if __name__ == "__main__":
    test_validator_and_reset()
    test_webui_auth_js_and_diag_mask()
    test_aoip_bridge_slave_pre_dsp_tap()
    print("[PASS] test_auth_and_slave_mirror: ALL CHECKS PASSED")

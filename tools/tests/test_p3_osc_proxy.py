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

"""Isolated P3-01 Step 5B test suite (Master OSC Proxy & multi-node discovery).

Runs strictly in /tmp/ without touching /etc/olms, /run/olms, or live services.
"""

import importlib.util
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
AOIP_BRIDGE = REPO_ROOT / "lib" / "olms" / "aoip-bridge.py"
HUB_BIN = REPO_ROOT / "src" / "olms-control-hub" / "target" / "release" / "olms-control-hub"
WEBUI_DIR = REPO_ROOT / "webui"


def _osc_pad(data: bytes) -> bytes:
    rem = len(data) % 4
    return data + (b"\x00" * (4 - rem if rem else 4))


def _osc_str(s: str) -> bytes:
    return _osc_pad(s.encode("utf-8"))


def encode_osc(address: str, args: list) -> bytes:
    types = ","
    payload = b""
    for a in args:
        if isinstance(a, bool):
            types += "i"
            payload += struct.pack(">i", 1 if a else 0)
        elif isinstance(a, int):
            types += "i"
            payload += struct.pack(">i", a)
        elif isinstance(a, float):
            types += "f"
            payload += struct.pack(">f", a)
        elif isinstance(a, str):
            types += "s"
            payload += _osc_str(a)
        else:
            raise TypeError(f"Unsupported OSC arg type: {type(a)}")
    return _osc_str(address) + _osc_str(types) + payload


def _read_cstr(buf: bytes, off: int):
    end = buf.index(b"\x00", off)
    s = buf[off:end].decode("utf-8", errors="replace")
    nxt = (end + 4) & ~3
    return s, nxt


def decode_osc(buf: bytes):
    addr, off = _read_cstr(buf, 0)
    if off >= len(buf) or buf[off:off + 1] != b",":
        return addr, []
    tags, off = _read_cstr(buf, off)
    args = []
    for ch in tags[1:]:
        if ch == "i":
            args.append(struct.unpack(">i", buf[off:off + 4])[0])
            off += 4
        elif ch == "f":
            args.append(round(struct.unpack(">f", buf[off:off + 4])[0], 5))
            off += 4
        elif ch == "s":
            s, off = _read_cstr(buf, off)
            args.append(s)
        elif ch == "T":
            args.append(True)
        elif ch == "F":
            args.append(False)
    return addr, args


def pick_free_udp_port() -> int:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def pick_free_tcp_port() -> int:
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def test_1_aoip_bridge_helpers():
    spec = importlib.util.spec_from_file_location("aoip_bridge", str(AOIP_BRIDGE))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)

    assert mod.default_osc_port("master") == 3819
    assert mod.default_osc_port("slave-stagebox") == 3819
    assert mod.default_osc_port("plugin-rack") == 8098
    assert mod.default_osc_port("dsp-node") == 0
    assert mod.default_osc_port("master", {"OLMS_OSC_PORT": "4819"}) == 4819
    assert mod.default_osc_port("plugin-rack", {"OLMS_RACK_OSC_PORT": "9098"}) == 9098

    src = AOIP_BRIDGE.read_text(encoding="utf-8")
    for field in ('"osc_port":', '"local_channels":', '"return_aux":'):
        assert field in src, f"Missing {field} in aoip-bridge.py"
    print("PASS test_1_aoip_bridge_helpers")


def test_2_rust_control_hub_osc_proxy():
    assert HUB_BIN.is_file(), f"Compiled hub binary missing: {HUB_BIN}"
    tmp = Path(tempfile.mkdtemp(prefix="olms_5b_hub_"))
    rx_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx_sock.bind(("127.0.0.1", 0))
    rx_sock.settimeout(1.5)
    slave_port = rx_sock.getsockname()[1]

    rx_sock2 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx_sock2.bind(("127.0.0.1", 0))
    rx_sock2.settimeout(1.5)
    slave_port2 = rx_sock2.getsockname()[1]

    http_port = pick_free_tcp_port()
    osc_port = pick_free_udp_port()
    nodes_file = tmp / "nodes.json"
    auth_file = tmp / "auth.json"
    scenes_dir = tmp / "scenes"
    scenes_dir.mkdir()
    status_file = tmp / "hub.json"

    auth_file.write_text(
        json.dumps(
            {
                "users": {
                    "admin": {"password": "pw", "role": "master", "token": "tok-master"},
                    "mus": {"password": "pw", "role": "musician", "aux_sends": [1], "token": "tok-mus"},
                },
                "roles": {"master": ["full_ui_access"], "musician": ["monitor_mix_only"]},
            }
        ),
        encoding="utf-8",
    )

    def write_nodes(port_val: int):
        nodes_file.write_text(
            json.dumps(
                {
                    "updated_at": time.time(),
                    "self_node_id": "master-local",
                    "self_role": "master",
                    "aoip_active": True,
                    "nodes": [
                        {"node_id": "master-local", "role": "master", "ip": "127.0.0.1", "osc_port": 3819, "state": "online"},
                        {"node_id": "stage-1", "role": "slave-stagebox", "ip": "127.0.0.1", "osc_port": port_val, "local_channels": [1, 2], "return_aux": 1, "state": "online"},
                        {"node_id": "stage-off", "role": "slave-stagebox", "ip": "127.0.0.1", "osc_port": port_val, "state": "offline"},
                        {"node_id": "dsp-no-osc", "role": "dsp-node", "ip": "127.0.0.1", "osc_port": 0, "state": "online"},
                    ],
                }
            ),
            encoding="utf-8",
        )

    write_nodes(slave_port)

    proc = subprocess.Popen(
        [
            str(HUB_BIN),
            "--bind", "127.0.0.1",
            "--port", str(http_port),
            "--osc-port", str(osc_port),
            "--control-sock", str(tmp / "missing.sock"),
            "--meter-shm", "/olms-nonexistent-test",
            "--auth-file", str(auth_file),
            "--nodes-file", str(nodes_file),
            "--scenes-dir", str(scenes_dir),
            "--status-file", str(status_file),
            "--core", "0",
            "--local-mode",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    cli = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    cli.bind(("127.0.0.1", 0))
    cli.settimeout(1.5)
    try:
        # Wait for HTTP /health
        deadline = time.time() + 5.0
        while time.time() < deadline:
            try:
                with urllib.request.urlopen(f"http://127.0.0.1:{http_port}/health", timeout=0.5) as r:
                    if r.status == 200:
                        break
            except Exception:
                time.sleep(0.1)
        else:
            raise AssertionError("olms-control-hub did not become ready")

        def recv_expected(sock, expected_addr):
            end = time.time() + 2.0
            while time.time() < end:
                sock.settimeout(max(0.05, end - time.time()))
                data, _ = sock.recvfrom(1024)
                a, args = decode_osc(data)
                if a == expected_addr:
                    return a, args
                if a.startswith("/olms/ch/"):
                    # Background SlaveMirror initial DSP sync on stagebox discovery
                    continue
                raise AssertionError(f"unexpected OSC {a} {args} (wanted {expected_addr})")
            raise AssertionError(f"timed out waiting for {expected_addr}")

        # Valid proxy forward over UDP
        cli.sendto(encode_osc("/olms/node/stage-1/strip/fader", [1, 0.75]), ("127.0.0.1", osc_port))
        addr, args = recv_expected(rx_sock, "/strip/fader")
        assert addr == "/strip/fader" and args == [1, 0.75], (addr, args)
        ack, _ = cli.recvfrom(1024)
        a_addr, a_args = decode_osc(ack)
        assert a_addr == "/olms/osc/proxy_ack" and a_args == ["stage-1", "/strip/fader"], (a_addr, a_args)

        # Dynamic nodes.json reload without restart
        time.sleep(0.05)
        write_nodes(slave_port2)
        cli.sendto(encode_osc("/olms/node/stage-1/strip/mute", [2, 1]), ("127.0.0.1", osc_port))
        addr2, args2 = recv_expected(rx_sock2, "/strip/mute")
        assert addr2 == "/strip/mute" and args2 == [2, 1], (addr2, args2)
        ack2, _ = cli.recvfrom(1024)
        assert decode_osc(ack2)[0] == "/olms/osc/proxy_ack"

        # Error guards: offline, self-loop, unknown, dsp-node osc_port=0
        for nid, expected_err in [
            ("stage-off", "node_offline"),
            ("master-local", "node_self_loop"),
            ("ghost-node", "node_not_found"),
            ("dsp-no-osc", "node_invalid_endpoint"),
        ]:
            cli.sendto(encode_osc(f"/olms/node/{nid}/strip/fader", [1, 0.5]), ("127.0.0.1", osc_port))
            epkt, _ = cli.recvfrom(1024)
            eaddr, eargs = decode_osc(epkt)
            assert eaddr == "/olms/osc/proxy_err" and eargs == [nid, expected_err], (nid, eaddr, eargs)

        # SHOW mode blocks structural plugin activate (default engine mode when disconnected is Show=0)
        cli.sendto(encode_osc("/olms/node/stage-1/strip/plugin/activate", [1, 1]), ("127.0.0.1", osc_port))
        spkt, _ = cli.recvfrom(1024)
        saddr, sargs = decode_osc(spkt)
        assert saddr == "/olms/osc/proxy_err" and sargs == ["stage-1", "locked_in_show_mode"], (saddr, sargs)

        # HTTP GET /api/v1/nodes
        req = urllib.request.Request(
            f"http://127.0.0.1:{http_port}/api/v1/nodes",
            headers={"Authorization": "Bearer tok-master"},
        )
        with urllib.request.urlopen(req, timeout=1.0) as r:
            body = json.loads(r.read().decode("utf-8"))
        assert body["self_node_id"] == "master-local"
        assert any(n["node_id"] == "stage-1" and n["osc_port"] == slave_port2 for n in body["nodes"])

        # HTTP POST /api/v1/nodes/{id}/osc (master OK, musician 403)
        post_data = json.dumps({"address": "/strip/send/fader", "args": [2, 1, 0.5]}).encode("utf-8")
        req_ok = urllib.request.Request(
            f"http://127.0.0.1:{http_port}/api/v1/nodes/stage-1/osc",
            data=post_data,
            method="POST",
            headers={"Authorization": "Bearer tok-master", "Content-Type": "application/json"},
        )
        with urllib.request.urlopen(req_ok, timeout=1.0) as r:
            res_ok = json.loads(r.read().decode("utf-8"))
        assert res_ok["ok"] is True
        assert recv_expected(rx_sock2, "/strip/send/fader") == ("/strip/send/fader", [2, 1, 0.5])

        req_forb = urllib.request.Request(
            f"http://127.0.0.1:{http_port}/api/v1/nodes/stage-1/osc",
            data=post_data,
            method="POST",
            headers={"Authorization": "Bearer tok-mus", "Content-Type": "application/json"},
        )
        try:
            urllib.request.urlopen(req_forb, timeout=1.0)
            raise AssertionError("musician must be rejected on POST /api/v1/nodes/{id}/osc")
        except urllib.error.HTTPError as e:
            assert e.code == 403, e.code

        print("PASS test_2_rust_control_hub_osc_proxy")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
        cli.close()
        rx_sock.close()
        rx_sock2.close()
        shutil.rmtree(tmp, ignore_errors=True)


def test_3_webui_custom_module_proxy():
    tmp = Path(tempfile.mkdtemp(prefix="olms_5b_webui_"))
    try:
        harness = r"""
const fs = require("fs");
const path = require("path");
const assert = require("assert");

const tmpDir = process.env.TEST_TMP_DIR;
const webuiDir = process.env.TEST_WEBUI_DIR;
const nodesFile = path.join(tmpDir, "nodes.json");
const statusFile = path.join(tmpDir, "status.json");
const authFile = path.join(tmpDir, "auth.json");
const profileFile = path.join(tmpDir, "hw.json");

fs.writeFileSync(statusFile, JSON.stringify({ mode: "prod", op_state: "show", phase: "06", ready: true, message: "OK" }));
fs.writeFileSync(profileFile, JSON.stringify({ active_tier_ch: 16 }));
fs.writeFileSync(authFile, JSON.stringify({
    users: {
        admin: { password: "pw", role: "master", token: "tok-m" },
        mus: { password: "pw", role: "musician", aux_sends: [1], token: "tok-u" },
    },
    roles: { master: ["full_ui_access"], musician: ["monitor_mix_only"] },
}));
fs.writeFileSync(nodesFile, JSON.stringify({
    updated_at: 1,
    self_node_id: "master-pc",
    self_role: "master",
    aoip_active: true,
    nodes: [
        { node_id: "master-pc", role: "master", ip: "192.168.10.2", osc_port: 3819, state: "online" },
        { node_id: "slave-a", role: "slave-stagebox", ip: "192.168.10.42", osc_port: 4999, state: "online" },
        { node_id: "slave-off", role: "slave-stagebox", ip: "192.168.10.43", osc_port: 3819, state: "offline" },
    ],
}));

process.env.OLMS_NODES_FILE = nodesFile;
process.env.OLMS_STATUS_FILE = statusFile;
process.env.OLMS_AUTH_FILE = authFile;
process.env.OLMS_HW_PROFILE_FILE = profileFile;
process.env.OLMS_CONTROLLERS_DIR = path.join(tmpDir, "ctrl");
process.env.OLMS_SPONSOR_PACK_DIR = path.join(tmpDir, "sponsors");
process.env.OLMS_CTRL_OSC_PORT = "0";

const sentOsc = [];
const emitted = [];
global.nativeRequire = require;
global.sendOsc = (msg) => sentOsc.push(msg);
global.receive = (...args) => emitted.push(args);
global.app = { on: () => {} };

const cm = require(path.join(webuiDir, "custom-module.js"));
cm.init();

// Authenticate master and musician sessions
cm.oscOutFilter({ clientId: "c-master", address: "/olms/auth/login", args: [{ type: "s", value: "admin" }, { type: "s", value: "pw" }] });
cm.oscOutFilter({ clientId: "c-mus", address: "/olms/auth/login", args: [{ type: "s", value: "mus" }, { type: "s", value: "pw" }] });

// Check /olms/nodes/* telemetry emitted
assert(emitted.some((e) => e[0] === "/olms/nodes/count" && e[1] === 2));
assert(emitted.some((e) => e[0] === "/olms/nodes/summary" && String(e[1]).includes("slave-a:slave-stagebox(online)")));

sentOsc.length = 0;
// Master forwards normal fader control dynamically to 192.168.10.42:4999
const ret1 = cm.oscOutFilter({ clientId: "c-master", address: "/olms/node/slave-a/strip/fader", args: [{ type: "i", value: 1 }, { type: "f", value: 0.7 }] });
assert.strictEqual(ret1, null);
assert.strictEqual(sentOsc.length, 1);
assert.strictEqual(sentOsc[0].host, "192.168.10.42");
assert.strictEqual(sentOsc[0].port, 4999);
assert.strictEqual(sentOsc[0].address, "/strip/fader");

// Musician blocked from /olms/node/*
sentOsc.length = 0;
cm.oscOutFilter({ clientId: "c-mus", address: "/olms/node/slave-a/strip/fader", args: [{ type: "i", value: 1 }, { type: "f", value: 0.7 }] });
assert.strictEqual(sentOsc.length, 0);

// SHOW MODE blocks structural plugin activate on remote node
cm.oscOutFilter({ clientId: "c-master", address: "/olms/node/slave-a/strip/plugin/activate", args: [{ type: "i", value: 1 }, { type: "i", value: 1 }] });
assert.strictEqual(sentOsc.length, 0);

// Offline and self-loop blocked
cm.oscOutFilter({ clientId: "c-master", address: "/olms/node/slave-off/strip/fader", args: [{ type: "i", value: 1 }, { type: "f", value: 0.5 }] });
cm.oscOutFilter({ clientId: "c-master", address: "/olms/node/master-pc/strip/fader", args: [{ type: "i", value: 1 }, { type: "f", value: 0.5 }] });
assert.strictEqual(sentOsc.length, 0);

// Dynamic update in nodes.json picked up without restart
const nowSec = (Date.now() / 1000) + 5;
fs.writeFileSync(nodesFile, JSON.stringify({
    updated_at: 2,
    self_node_id: "master-pc",
    self_role: "master",
    aoip_active: true,
    nodes: [
        { node_id: "slave-a", role: "slave-stagebox", ip: "192.168.10.99", osc_port: 5005, state: "online" },
    ],
}));
fs.utimesSync(nodesFile, nowSec, nowSec);
cm.oscOutFilter({ clientId: "c-master", address: "/olms/node/slave-a/strip/mute", args: [{ type: "i", value: 3 }, { type: "i", value: 1 }] });
assert.strictEqual(sentOsc.length, 1);
assert.strictEqual(sentOsc[0].host, "192.168.10.99");
assert.strictEqual(sentOsc[0].port, 5005);
assert.strictEqual(sentOsc[0].address, "/strip/mute");

process.exit(0);
"""
        env = dict(os.environ)
        env["TEST_TMP_DIR"] = str(tmp)
        env["TEST_WEBUI_DIR"] = str(WEBUI_DIR)
        res = subprocess.run(["node", "-e", harness], env=env, capture_output=True, text=True, timeout=15)
        if res.returncode != 0:
            raise AssertionError(f"Node harness failed ({res.returncode}):\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}")
        print("PASS test_3_webui_custom_module_proxy")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    test_1_aoip_bridge_helpers()
    test_2_rust_control_hub_osc_proxy()
    test_3_webui_custom_module_proxy()
    print("ALL Step 5B OSC Proxy tests PASSED (3/3).")


if __name__ == "__main__":
    main()

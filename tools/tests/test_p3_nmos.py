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

"""Isolated /tmp/ integration tests for OLMS Step 5E native NMOS IS-04 v1.3 / IS-05 v1.1.

IMPORTANT:
  - These tests validate OLMS software behavior in isolation ONLY.
  - Real AES67/NMOS hardware interoperability is NOT lab-certified yet.
"""

from __future__ import annotations

import importlib.util
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
HUB_BIN = REPO_ROOT / "src" / "olms-control-hub" / "target" / "release" / "olms-control-hub"
MIRROR_PY = REPO_ROOT / "lib" / "olms" / "aoip-mirror.py"


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def http_req(url: str, method: str = "GET", body: dict | None = None, headers: dict | None = None):
    data = None
    hdrs = dict(headers or {})
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        hdrs.setdefault("Content-Type", "application/json")
    req = urllib.request.Request(url, data=data, headers=hdrs, method=method)
    try:
        with urllib.request.urlopen(req, timeout=3.0) as resp:
            raw = resp.read().decode("utf-8", errors="replace")
            return resp.status, dict(resp.headers), raw
    except urllib.error.HTTPError as e:
        raw = e.read().decode("utf-8", errors="replace")
        return e.code, dict(e.headers), raw


def wait_health(port: int, timeout_s: float = 5.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            code, _, _ = http_req(f"http://127.0.0.1:{port}/health")
            if code == 200:
                return
        except Exception:
            pass
        time.sleep(0.05)
    raise RuntimeError(f"olms-control-hub did not become healthy on port {port}")


def start_hub(tmp: Path, port: int, extra_args: list[str], op_state: str = "config") -> subprocess.Popen:
    status_dir = tmp / "run"
    status_dir.mkdir(parents=True, exist_ok=True)
    (status_dir / "status.json").write_text(json.dumps({"op_state": op_state}), encoding="utf-8")
    auth_file = tmp / "auth.json"
    if not auth_file.exists():
        auth_file.write_text(json.dumps({"users": {}, "roles": {}}), encoding="utf-8")
    env = dict(os.environ)
    env["OLMS_STATUS_FILE"] = str(status_dir / "status.json")
    args = [
        str(HUB_BIN),
        "--bind", "127.0.0.1",
        "--port", str(port),
        "--osc-port", "0",
        "--control-sock", str(tmp / "no-engine.sock"),
        "--meter-shm", f"/olms-nmos-test-{port}",
        "--auth-file", str(auth_file),
        "--nodes-file", str(tmp / "nodes.json"),
        "--scenes-dir", str(tmp / "scenes"),
        "--status-file", str(status_dir / "control-hub.json"),
        "--local-mode",
        *extra_args,
    ]
    return subprocess.Popen(args, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def stop_proc(p: subprocess.Popen) -> None:
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(timeout=2.0)


def load_mirror_module():
    spec = importlib.util.spec_from_file_location("aoip_mirror", MIRROR_PY)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


def test_disabled_by_default() -> None:
    tmp = Path(tempfile.mkdtemp(prefix="olms_nmos_off_"))
    port = free_port()
    proc = start_hub(tmp, port, [])
    try:
        wait_health(port)
        code, _, _ = http_req(f"http://127.0.0.1:{port}/x-nmos/")
        assert code == 404, f"expected 404 when NMOS disabled, got {code}"
        code_s, _, body_s = http_req(f"http://127.0.0.1:{port}/api/v1/nmos/status")
        assert code_s == 200, f"expected 200 on status endpoint, got {code_s}"
        st = json.loads(body_s)
        assert st["enabled"] is False
        assert st["lab_certified"] is False
        print("PASS: test_disabled_by_default")
    finally:
        stop_proc(proc)
        shutil.rmtree(tmp, ignore_errors=True)


def test_enabled_is04_is05_and_determinism() -> None:
    tmp = Path(tempfile.mkdtemp(prefix="olms_nmos_on_"))
    nmos_status = tmp / "nmos.json"
    port = free_port()
    extra = [
        "--nmos-enabled",
        "--nmos-role", "master",
        "--nmos-senders", "2",
        "--nmos-receivers", "2",
        "--nmos-status-file", str(nmos_status),
    ]
    proc = start_hub(tmp, port, extra, op_state="config")
    first_node_id = ""
    first_rcv_id = ""
    try:
        wait_health(port)
        base = f"http://127.0.0.1:{port}"
        for ep in (
            "/x-nmos", "/x-nmos/",
            "/x-nmos/node/v1.3", "/x-nmos/node/v1.3/",
            "/x-nmos/node/v1.3/self", "/x-nmos/node/v1.3/self/",
            "/x-nmos/node/v1.3/devices", "/x-nmos/node/v1.3/devices/",
            "/x-nmos/node/v1.3/sources/", "/x-nmos/node/v1.3/flows/",
            "/x-nmos/node/v1.3/senders/", "/x-nmos/node/v1.3/receivers/",
            "/x-nmos/connection/v1.1/single/senders/", "/x-nmos/connection/v1.1/single/receivers/",
        ):
            code, hdrs, _ = http_req(base + ep)
            assert code == 200, f"{ep} returned {code}"
            assert hdrs.get("access-control-allow-origin") == "*" or hdrs.get("Access-Control-Allow-Origin") == "*"

        _, _, self_raw = http_req(f"{base}/x-nmos/node/v1.3/self")
        node_self = json.loads(self_raw)
        first_node_id = node_self["id"]
        assert node_self["tags"]["olms_lab_certified"] == ["false"]

        _, _, snd_raw = http_req(f"{base}/x-nmos/node/v1.3/senders")
        senders = json.loads(snd_raw)
        assert len(senders) == 2
        sid = senders[0]["id"]

        code_sdp, hdrs_sdp, sdp = http_req(f"{base}/x-nmos/connection/v1.1/single/senders/{sid}/transportfile")
        assert code_sdp == 200
        ct = hdrs_sdp.get("content-type", hdrs_sdp.get("Content-Type", ""))
        assert "application/sdp" in ct
        assert "v=0" in sdp and "L24/48000/8" in sdp and "PTPv2 0" in sdp and "a=ptime:1" in sdp

        _, _, rcv_raw = http_req(f"{base}/x-nmos/node/v1.3/receivers")
        receivers = json.loads(rcv_raw)
        first_rcv_id = receivers[0]["id"]
        before_ver = receivers[0]["version"]

        # Stage only (mode: null)
        code_st, _, _ = http_req(
            f"{base}/x-nmos/connection/v1.1/single/receivers/{first_rcv_id}/staged",
            method="PATCH",
            body={
                "master_enable": True,
                "sender_id": sid,
                "activation": {"mode": None},
            },
        )
        assert code_st == 200
        _, _, act_raw = http_req(f"{base}/x-nmos/connection/v1.1/single/receivers/{first_rcv_id}/active")
        assert json.loads(act_raw)["master_enable"] is False

        # Activate immediate
        code_ac, _, _ = http_req(
            f"{base}/x-nmos/connection/v1.1/single/receivers/{first_rcv_id}/staged",
            method="PATCH",
            body={"activation": {"mode": "activate_immediate"}},
        )
        assert code_ac == 200
        _, _, act_raw2 = http_req(f"{base}/x-nmos/connection/v1.1/single/receivers/{first_rcv_id}/active")
        act2 = json.loads(act_raw2)
        assert act2["master_enable"] is True and act2["sender_id"] == sid

        _, _, rcv_after_raw = http_req(f"{base}/x-nmos/node/v1.3/receivers/{first_rcv_id}")
        rcv_after = json.loads(rcv_after_raw)
        assert rcv_after["subscription"]["active"] is True
        assert rcv_after["version"] != before_ver

        disk = json.loads(nmos_status.read_text(encoding="utf-8"))
        assert disk["lab_certified"] is False
        assert disk["receivers_active"] == 1
        assert disk["activations_count"] == 1

        # 404 on unknown sender
        code_404, _, body_404 = http_req(f"{base}/x-nmos/node/v1.3/senders/00000000-0000-5000-8000-000000000000")
        assert code_404 == 404 and json.loads(body_404)["code"] == 404
    finally:
        stop_proc(proc)

    # Restart to verify deterministic UUIDv5 + SHOW MODE 423 lock on master
    port2 = free_port()
    proc2 = start_hub(tmp, port2, extra, op_state="show")
    try:
        wait_health(port2)
        _, _, self2 = http_req(f"http://127.0.0.1:{port2}/x-nmos/node/v1.3/self")
        assert json.loads(self2)["id"] == first_node_id
        code_lock, _, body_lock = http_req(
            f"http://127.0.0.1:{port2}/x-nmos/connection/v1.1/single/receivers/{first_rcv_id}/staged",
            method="PATCH",
            body={"master_enable": True, "activation": {"mode": "activate_immediate"}},
        )
        assert code_lock == 423, f"expected 423 in SHOW MODE on master, got {code_lock}: {body_lock}"
        print("PASS: test_enabled_is04_is05_and_determinism")
    finally:
        stop_proc(proc2)
        shutil.rmtree(tmp, ignore_errors=True)


def test_aoip_mirror_is05_takeover_plugin_rack() -> None:
    tmp = Path(tempfile.mkdtemp(prefix="olms_nmos_takeover_"))
    port = free_port()
    nmos_status = tmp / "nmos.json"
    proc = start_hub(
        tmp, port,
        [
            "--nmos-enabled",
            "--nmos-role", "plugin-rack",
            "--nmos-senders", "1",
            "--nmos-receivers", "1",
            "--nmos-status-file", str(nmos_status),
        ],
        op_state="show",
    )
    try:
        wait_health(port)
        base = f"http://127.0.0.1:{port}"
        _, _, snd_raw = http_req(f"{base}/x-nmos/node/v1.3/senders")
        sid = json.loads(snd_raw)[0]["id"]
        _, _, sdp_text = http_req(f"{base}/x-nmos/connection/v1.1/single/senders/{sid}/transportfile")
        _, _, rcv_raw = http_req(f"{base}/x-nmos/node/v1.3/receivers")
        rid = json.loads(rcv_raw)[0]["id"]

        mod = load_mirror_module()
        url = f"{base}/x-nmos/connection/v1.1/single/receivers/{rid}/staged"
        ok, detail = mod.send_nmos_is05_takeover(url, sid, sdp_text, timeout_s=2.0)
        assert ok is True, f"IS-05 takeover failed: {detail}"

        _, _, act_raw = http_req(f"{base}/x-nmos/connection/v1.1/single/receivers/{rid}/active")
        act = json.loads(act_raw)
        assert act["master_enable"] is True
        assert act["sender_id"] == sid
        assert act["transport_file"]["type"] == "application/sdp"
        print("PASS: test_aoip_mirror_is05_takeover_plugin_rack")
    finally:
        stop_proc(proc)
        shutil.rmtree(tmp, ignore_errors=True)


def main() -> int:
    if not HUB_BIN.exists():
        print(f"ERROR: missing {HUB_BIN}. Build with: make -C src/olms-control-hub release", file=sys.stderr)
        return 1
    test_disabled_by_default()
    test_enabled_is04_is05_and_determinism()
    test_aoip_mirror_is05_takeover_plugin_rack()
    print("ALL P3 NMOS TESTS PASSED (software/simulation only — NOT LAB-CERTIFIED)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

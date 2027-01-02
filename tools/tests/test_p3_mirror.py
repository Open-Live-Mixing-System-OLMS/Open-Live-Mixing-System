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

"""Isolated /tmp test suite for lib/olms/aoip-mirror.py (Hot & Warm-Standby)."""

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

MIRROR_SCRIPT = Path(__file__).resolve().parents[2] / "lib/olms/aoip-mirror.py"
BASE_PORT = 28096


def wait_for_json(path: Path, pred, timeout_s: float = 5.0):
    deadline = time.monotonic() + timeout_s
    last = None
    while time.monotonic() < deadline:
        if path.is_file():
            try:
                last = json.loads(path.read_text(encoding="utf-8"))
                if pred(last):
                    return last
            except Exception:
                pass
        time.sleep(0.02)
    raise AssertionError(f"Timed out waiting on {path}; last={last}")


def test_role_rejection(tmp: Path) -> None:
    for bad_role, bad_mode in (("master", "primary"), ("slave-stagebox", "primary"), ("slave-stagebox", "state-primary")):
        status = tmp / f"reject_{bad_role}_{bad_mode}.json"
        env = dict(os.environ)
        env.update({
            "OLMS_NETWORK_CONF": str(tmp / "missing.conf"),
            "OLMS_NET_NODE_ROLE": bad_role,
            "OLMS_NET_REDUNDANCY_MODE": bad_mode,
            "OLMS_MIRROR_STATUS_FILE": str(status),
            "OLMS_RACK_STATE_DIR": str(tmp / "r_bad"),
            "OLMS_SCENES_DIR": str(tmp / "s_bad"),
        })
        rc = subprocess.call([sys.executable, str(MIRROR_SCRIPT)], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        assert rc == 2, f"Expected rc=2 for role={bad_role} mode={bad_mode}, got {rc}"
        data = json.loads(status.read_text(encoding="utf-8"))
        assert data["state"] == "rejected" and data["standby_ready"] is False and data["audio_failover"] is False
    print("[PASS] Role guard rejects master+primary & slave-stagebox (rc=2, state=rejected)")


def test_hot_standby_aoip(tmp: Path) -> None:
    p_rack, p_scenes = tmp / "p_rack", tmp / "p_scenes"
    s_rack, s_scenes = tmp / "s_rack", tmp / "s_scenes"
    (p_rack / "states").mkdir(parents=True)
    p_scenes.mkdir(parents=True)
    s_rack.mkdir(parents=True)
    s_scenes.mkdir(parents=True)

    (p_rack / "manifest.json").write_text(json.dumps({"slots": [{"slot": 1, "kind": "clap", "target": "olms_test_gain.clap"}]}), encoding="utf-8")
    (p_rack / "params.json").write_text(json.dumps({"1": {"0": 0.75}}), encoding="utf-8")
    (p_rack / "states" / "slot1.bin").write_bytes(b"\x01\x02\x03OLMS\xff\x00" * 64)
    (p_scenes / "s1.json").write_text(json.dumps({"program": 1, "name": "Verse", "params": {"1": {"0": 0.5}}}), encoding="utf-8")

    p_status = tmp / "primary.json"
    s_status = tmp / "standby.json"

    osc_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    osc_sock.bind(("127.0.0.1", 0))
    osc_port = osc_sock.getsockname()[1]
    osc_sock.settimeout(2.0)

    p_env = dict(os.environ)
    p_env.update({
        "OLMS_NETWORK_CONF": str(tmp / "missing.conf"),
        "OLMS_NODE_ID": "test-primary",
        "OLMS_NET_NODE_ROLE": "plugin-rack",
        "OLMS_NET_REDUNDANCY_MODE": "primary",
        "OLMS_NET_MIRROR_PORT": str(BASE_PORT),
        "OLMS_RACK_STATE_DIR": str(p_rack),
        "OLMS_SCENES_DIR": str(p_scenes),
        "OLMS_MIRROR_STATUS_FILE": str(p_status),
    })
    s_env = dict(os.environ)
    s_env.update({
        "OLMS_NETWORK_CONF": str(tmp / "missing.conf"),
        "OLMS_NODE_ID": "test-standby",
        "OLMS_NET_NODE_ROLE": "plugin-rack",
        "OLMS_NET_REDUNDANCY_MODE": "standby",
        "OLMS_NET_MIRROR_TARGET": "test-primary",
        "OLMS_NET_MIRROR_TARGET_IP": "127.0.0.1",
        "OLMS_NET_MIRROR_PORT": str(BASE_PORT),
        "OLMS_NET_FAILOVER_OSC_TARGET": f"127.0.0.1:{osc_port}",
        "OLMS_RACK_STATE_DIR": str(s_rack),
        "OLMS_SCENES_DIR": str(s_scenes),
        "OLMS_MIRROR_STATUS_FILE": str(s_status),
    })

    pri = subprocess.Popen([sys.executable, str(MIRROR_SCRIPT)], env=p_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    stb = subprocess.Popen([sys.executable, str(MIRROR_SCRIPT)], env=s_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        st1 = wait_for_json(s_status, lambda d: d.get("state") == "synced" and d.get("standby_ready") is True)
        pr1 = wait_for_json(p_status, lambda d: d.get("state") == "synced" and d.get("standby_ready") is True)
        assert st1["audio_failover"] is True and st1["mode_kind"] == "hot-standby-aoip"
        assert st1["bundle_sha256"] == pr1["bundle_sha256"], "SHA mismatch on initial sync"
        assert (s_rack / "states" / "slot1.bin").read_bytes() == (p_rack / "states" / "slot1.bin").read_bytes()
        assert (s_scenes / "s1.json").read_text(encoding="utf-8") == (p_scenes / "s1.json").read_text(encoding="utf-8")
        print(f"[PASS] Hot-Standby initial sync rev={st1['revision']} sha={st1['bundle_sha256'][:12]}")

        (p_rack / "params.json").write_text(json.dumps({"1": {"0": 0.25}}), encoding="utf-8")
        st2 = wait_for_json(s_status, lambda d: d.get("revision", 0) > st1["revision"])
        assert json.loads((s_rack / "params.json").read_text(encoding="utf-8"))["1"]["0"] == 0.25
        print(f"[PASS] Hot-Standby incremental update rev={st2['revision']} sha={st2['bundle_sha256'][:12]}")

        t0 = time.monotonic()
        pri.kill()
        pri.wait(timeout=2.0)
        st3 = wait_for_json(s_status, lambda d: d.get("takeover_triggered") is True and d.get("primary_alive") is False, timeout_s=2.0)
        det_ms = (time.monotonic() - t0) * 1000.0
        pkt, _ = osc_sock.recvfrom(1024)
        assert pkt.startswith(b"/olms/rack/failover\x00"), f"Unexpected OSC failover packet: {pkt!r}"
        print(f"[PASS] Hot-Standby takeover detected in {det_ms:.1f} ms (OSC /olms/rack/failover received)")
        assert det_ms < 250.0
    finally:
        for proc in (pri, stb):
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    proc.kill()
        osc_sock.close()


def test_warm_standby_master(tmp: Path) -> None:
    p_rack, p_scenes, p_etc = tmp / "mp_rack", tmp / "mp_scenes", tmp / "mp_etc"
    s_rack, s_scenes = tmp / "ms_rack", tmp / "ms_scenes"
    for d in (p_rack, p_scenes, p_etc, s_rack, s_scenes):
        d.mkdir(parents=True)

    (p_scenes / "show1.json").write_text(json.dumps({"scene": "Main", "master_db": 0.0}), encoding="utf-8")
    (p_etc / "auth.json").write_text(json.dumps({"roles": ["master"]}), encoding="utf-8")
    (p_etc / "hardware-profile.json").write_text(json.dumps({"tier": 48, "buffer": "64:3"}), encoding="utf-8")

    p_status = tmp / "m_primary.json"
    s_status = tmp / "m_standby.json"

    osc_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    osc_sock.bind(("127.0.0.1", 0))
    osc_port = osc_sock.getsockname()[1]
    osc_sock.settimeout(0.3)

    wport = BASE_PORT + 20
    p_env = dict(os.environ)
    p_env.update({
        "OLMS_NETWORK_CONF": str(tmp / "missing.conf"),
        "OLMS_NODE_ID": "master-a",
        "OLMS_NET_NODE_ROLE": "master",
        "OLMS_NET_REDUNDANCY_MODE": "state-primary",
        "OLMS_NET_MIRROR_PORT": str(wport),
        "OLMS_RACK_STATE_DIR": str(p_rack),
        "OLMS_SCENES_DIR": str(p_scenes),
        "OLMS_ETC_DIR": str(p_etc),
        "OLMS_MIRROR_STATUS_FILE": str(p_status),
    })
    s_env = dict(os.environ)
    s_env.update({
        "OLMS_NETWORK_CONF": str(tmp / "missing.conf"),
        "OLMS_NODE_ID": "master-b",
        "OLMS_NET_NODE_ROLE": "master",
        "OLMS_NET_REDUNDANCY_MODE": "state-standby",
        "OLMS_NET_MIRROR_TARGET": "master-a",
        "OLMS_NET_MIRROR_TARGET_IP": "127.0.0.1",
        "OLMS_NET_MIRROR_PORT": str(wport),
        "OLMS_NET_FAILOVER_OSC_TARGET": f"127.0.0.1:{osc_port}",
        "OLMS_RACK_STATE_DIR": str(s_rack),
        "OLMS_SCENES_DIR": str(s_scenes),
        "OLMS_MIRROR_STATUS_FILE": str(s_status),
    })

    pri = subprocess.Popen([sys.executable, str(MIRROR_SCRIPT)], env=p_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    stb = subprocess.Popen([sys.executable, str(MIRROR_SCRIPT)], env=s_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        st1 = wait_for_json(s_status, lambda d: d.get("state") == "synced" and d.get("standby_ready") is True)
        assert st1["audio_failover"] is False
        assert st1["mode_kind"] == "warm-standby-state-only"
        assert st1["ready_for_usb_swap"] is True
        assert st1["ready_for_external_aoip_hw"] is True
        assert json.loads((s_scenes / "show1.json").read_text(encoding="utf-8"))["scene"] == "Main"
        assert json.loads((s_rack / "master-state" / "auth.json").read_text(encoding="utf-8"))["roles"] == ["master"]
        assert json.loads((s_rack / "master-state" / "hardware-profile.json").read_text(encoding="utf-8"))["tier"] == 48
        print(f"[PASS] Warm-Standby Master sync rev={st1['revision']} (audio_failover=false, ready_for_usb_swap=true)")

        pri.kill()
        pri.wait(timeout=2.0)
        st2 = wait_for_json(s_status, lambda d: d.get("state") == "standby-disconnected" and d.get("primary_alive") is False, timeout_s=2.0)
        assert st2["takeover_triggered"] is False and st2["audio_failover"] is False
        assert st2["standby_ready"] is True and st2["ready_for_usb_swap"] is True
        got_osc = False
        try:
            osc_sock.recvfrom(1024)
            got_osc = True
        except socket.timeout:
            pass
        assert not got_osc, "Warm-Standby Master must NEVER emit OSC failover trigger"
        assert (s_scenes / "show1.json").is_file()
        print("[PASS] Warm-Standby Master disconnect preserves state with ZERO takeover/OSC failover")
    finally:
        for proc in (pri, stb):
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    proc.kill()
        osc_sock.close()


def main() -> int:
    tmp = Path(tempfile.mkdtemp(prefix="olms-mirror-test-"))
    try:
        test_role_rejection(tmp)
        test_hot_standby_aoip(tmp)
        test_warm_standby_master(tmp)
        print("[PASS] ALL P3-01 aoip-mirror tests PASSED (Hot-Standby + Warm-Standby)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())

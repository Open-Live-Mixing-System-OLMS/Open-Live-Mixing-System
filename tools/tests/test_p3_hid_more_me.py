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

"""Isolated /tmp/ test suite for P3-01 Step 5C USB HID "More Me" support."""

import json
import math
import os
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "lib" / "olms"))

from hid_more_me import (
    BTN_LEFT,
    BTN_MIDDLE,
    BTN_RIGHT,
    EV_KEY,
    EV_REL,
    EV_SYN,
    INPUT_EVENT_FMT,
    REL_WHEEL,
    REL_WHEEL_HI_RES,
    REL_X,
    REL_Y,
    SYN_REPORT,
    HidMoreMeManager,
    MoreMeCrossfade,
    osc_decode,
    osc_encode,
    resolve_by_path,
)


def ev(ev_type: int, ev_code: int, ev_value: int) -> bytes:
    return struct.pack(INPUT_EVENT_FMT, 0, 0, ev_type, ev_code, ev_value)


def syn() -> bytes:
    return ev(EV_SYN, SYN_REPORT, 0)


def recv_osc_packets(sock: socket.socket, timeout: float = 0.25):
    packets = []
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        wait = max(0.01, min(0.05, deadline - time.monotonic()))
        rlist, _, _ = select.select([sock], [], [], wait)
        if not rlist:
            if packets:
                break
            continue
        while True:
            try:
                data, addr = sock.recvfrom(4096)
                decoded = osc_decode(data)
                if decoded:
                    packets.append((decoded[0], decoded[1], addr))
            except BlockingIOError:
                break
    return packets


def test_crossfade_curve():
    prof = {
        "id": "mm1",
        "enabled": True,
        "aux_id": 1,
        "device_by_path": "pci-0000:00:14.0-usb-0:1:1.0-event-mouse",
        "me_channels": [1],
        "band_channels": [2, 3, 4],
        "baseline": {"1": 0.60, "2": 0.80, "3": 0.40, "4": 0.20},
        "step": 0.25,
        "me_max_fader": 0.90,
        "band_max_fader": 0.85,
        "min_fader": 0.0,
    }
    cf = MoreMeCrossfade(prof)
    base = cf.compute_levels()
    assert math.isclose(base[1], 0.60, abs_tol=1e-6)
    assert math.isclose(base[2], 0.80, abs_tol=1e-6)
    assert math.isclose(base[3], 0.40, abs_tol=1e-6)
    assert math.isclose(base[4], 0.20, abs_tol=1e-6)

    # More Me (+2 detents -> balance=+0.5)
    lv = cf.apply_wheel_detents(2)
    assert math.isclose(cf.balance, 0.50, abs_tol=1e-6)
    assert 0.60 < lv[1] <= 0.90
    assert lv[2] < 0.80 and lv[3] < 0.40 and lv[4] < 0.20
    # Exact relative band balance preservation
    assert math.isclose(lv[2] / lv[3], 2.0, abs_tol=1e-6)
    assert math.isclose(lv[3] / lv[4], 2.0, abs_tol=1e-6)

    # Ceiling check at balance=+1.0
    lv_max = cf.apply_wheel_detents(10)
    assert math.isclose(cf.balance, 1.0, abs_tol=1e-6)
    assert math.isclose(lv_max[1], 0.90, abs_tol=1e-6)
    assert math.isclose(lv_max[2], 0.0, abs_tol=1e-5)

    # Reset to exact soundcheck baseline
    lv_rst = cf.reset_balance()
    assert math.isclose(cf.balance, 0.0, abs_tol=1e-9)
    assert math.isclose(lv_rst[1], 0.60, abs_tol=1e-6)
    assert math.isclose(lv_rst[2], 0.80, abs_tol=1e-6)

    # More Band (-2 detents -> balance=-0.5)
    lv_band = cf.apply_wheel_detents(-2)
    assert lv_band[1] < 0.60
    assert lv_band[2] <= 0.85
    assert math.isclose(lv_band[2] / lv_band[3], 2.0, abs_tol=1e-6)
    assert math.isclose(lv_band[3] / lv_band[4], 2.0, abs_tol=1e-6)
    print("PASS: test_crossfade_curve")


def test_evdev_decoding_and_safety():
    prof = {
        "id": "mm2",
        "enabled": True,
        "aux_id": 1,
        "device_by_path": "pci-0000:00:14.0-usb-0:2:1.0-event-mouse",
        "me_channels": [1],
        "band_channels": [2],
        "step": 0.10,
    }
    cf = MoreMeCrossfade(prof)

    # Same-frame REL_WHEEL + REL_WHEEL_HI_RES must emit exactly 1 detent (no double step)
    frame = ev(EV_REL, REL_WHEEL_HI_RES, 120) + ev(EV_REL, REL_WHEEL, 1) + syn()
    # Test partial read buffering too
    c1, l1, _ = cf.feed_bytes(frame[:10])
    assert not c1 and l1 is None
    c2, l2, lbl2 = cf.feed_bytes(frame[10:])
    assert c2 and l2 is not None
    assert math.isclose(cf.balance, 0.10, abs_tol=1e-6), f"double step detected: {cf.balance}"
    assert "wheel(+1)" in lbl2

    # HI_RES-only fractional accumulation (60 + 60 = 1 detent)
    c_a, _, _ = cf.feed_bytes(ev(EV_REL, REL_WHEEL_HI_RES, 60) + syn())
    assert not c_a
    assert math.isclose(cf.balance, 0.10, abs_tol=1e-6)
    c_b, _, _ = cf.feed_bytes(ev(EV_REL, REL_WHEEL_HI_RES, 60) + syn())
    assert c_b
    assert math.isclose(cf.balance, 0.20, abs_tol=1e-6)

    # L/R buttons and REL_X/REL_Y ignored by default
    c_btn, _, _ = cf.feed_bytes(
        ev(EV_KEY, BTN_LEFT, 1) + syn()
        + ev(EV_KEY, BTN_RIGHT, 1) + syn()
        + ev(EV_REL, REL_X, 50) + ev(EV_REL, REL_Y, -30) + syn()
    )
    assert not c_btn
    assert cf.ignored_buttons == 2
    assert math.isclose(cf.balance, 0.20, abs_tol=1e-6)

    # Middle click resets balance
    c_mid, lv_mid, lbl_mid = cf.feed_bytes(ev(EV_KEY, BTN_MIDDLE, 1) + syn())
    assert c_mid and lbl_mid == "middle_click_reset"
    assert math.isclose(cf.balance, 0.0, abs_tol=1e-9)
    assert math.isclose(lv_mid[1], 0.75, abs_tol=1e-6)
    print("PASS: test_evdev_decoding_and_safety")


def test_opt_in_and_path_validation():
    with tempfile.TemporaryDirectory(prefix="olms-hid-optin-") as td:
        root = Path(td)
        ctrl = root / "controllers"
        bypath = root / "by-path"
        ctrl.mkdir()
        bypath.mkdir()
        target = bypath / "pci-0000:00:14.0-usb-0:9:1.0-event-mouse"
        target.write_bytes(b"")

        # Traversal & escape attempts rejected
        assert resolve_by_path("../event0", bypath) is None
        assert resolve_by_path("/etc/passwd", bypath) is None
        assert resolve_by_path("sub/event0", bypath) is None
        assert resolve_by_path("", bypath) is None
        assert resolve_by_path(target.name, bypath) == target

        # Disabled profile & omitted enabled must NOT be loaded
        (ctrl / "disabled.json").write_text(json.dumps({
            "id": "hid-off", "protocol": "hid_more_me", "enabled": False,
            "aux_id": 1, "device_by_path": target.name, "me_channels": [1], "band_channels": [2],
        }))
        (ctrl / "omitted.json").write_text(json.dumps({
            "id": "hid-omit", "protocol": "hid_more_me",
            "aux_id": 1, "device_by_path": target.name, "me_channels": [1], "band_channels": [2],
        }))
        (ctrl / "traversal.json").write_text(json.dumps({
            "id": "hid-bad", "protocol": "hid_more_me", "enabled": True,
            "aux_id": 1, "device_by_path": "../../etc/passwd", "me_channels": [1], "band_channels": [2],
        }))
        mgr = HidMoreMeManager(ctrl, by_path_dir=bypath, sys_root=root / "sys", use_grab=False)
        mgr.load_profiles(force=True)
        mgr.scan_hotplug()
        assert mgr.profiles == {}
        assert mgr.devices == {}
    print("PASS: test_opt_in_and_path_validation")


def test_manager_e2e_webui_engine_and_hotplug():
    with tempfile.TemporaryDirectory(prefix="olms-hid-e2e-") as td:
        root = Path(td)
        ctrl = root / "controllers"
        bypath = root / "by-path"
        sys_root = root / "sys"
        ctrl.mkdir()
        bypath.mkdir()
        # Simulate USB audio card on PCI 0000:00:14.0 to test collision warning
        usb_card_real = sys_root / "devices" / "pci0000:00" / "0000:00:14.0" / "usb1" / "1-1" / "1-1:1.0"
        usb_card_real.mkdir(parents=True)
        snd_card = sys_root / "class" / "sound" / "card1"
        snd_card.mkdir(parents=True)
        (snd_card / "device").symlink_to(usb_card_real)

        hub_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        hub_sock.bind(("127.0.0.1", 0))
        hub_sock.setblocking(False)
        hub_port = hub_sock.getsockname()[1]

        eng_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        eng_sock.bind(("127.0.0.1", 0))
        eng_sock.setblocking(False)
        eng_port = eng_sock.getsockname()[1]

        fifo_webui = bypath / "pci-0000:00:14.0-usb-0:8:1.0-event-mouse"
        fifo_eng = bypath / "pci-0000:00:1a.0-usb-0:1:1.0-event-mouse"
        os.mkfifo(fifo_webui)
        os.mkfifo(fifo_eng)

        (ctrl / "mm-webui.json").write_text(json.dumps({
            "id": "mm-webui",
            "protocol": "hid_more_me",
            "enabled": True,
            "role": "musician",
            "aux_id": 2,
            "device_by_path": fifo_webui.name,
            "me_channels": [1],
            "band_channels": [2, 3],
            "baseline": {"1": 0.50, "2": 0.60, "3": 0.30},
            "step": 0.20,
            "osc_target": "webui",
            "osc_host": "127.0.0.1",
            "osc_port": hub_port,
        }))
        (ctrl / "mm-engine.json").write_text(json.dumps({
            "id": "mm-engine",
            "protocol": "hid_more_me",
            "enabled": True,
            "aux_id": 4,
            "device_by_path": fifo_eng.name,
            "me_channels": [5],
            "band_channels": [6],
            "baseline": {"5": 0.40, "6": 0.70},
            "step": 0.25,
            "osc_target": "engine",
            "osc_host": "127.0.0.1",
            "osc_port": eng_port,
        }))

        mgr = HidMoreMeManager(ctrl, by_path_dir=bypath, sys_root=sys_root, use_grab=False)
        mgr.load_profiles(force=True)
        mgr.scan_hotplug()
        assert len(mgr.devices) == 2

        # Collision warning emitted for pci 0000:00:14.0 only
        st = mgr.get_status()
        assert len(st["usb_warnings"]) == 1
        assert st["usb_warnings"][0]["profile"] == "mm-webui"

        # Registration received on mock webui hub
        reg_pkts = recv_osc_packets(hub_sock)
        assert any(a == "/olms/ext/register" and args == ["mm-webui"] for a, args, _ in reg_pkts), reg_pkts
        peer_addr = reg_pkts[0][2]

        # Open write ends (non-blocking) for both FIFOs
        w_webui = os.open(str(fifo_webui), os.O_WRONLY | os.O_NONBLOCK)
        w_eng = os.open(str(fifo_eng), os.O_WRONLY | os.O_NONBLOCK)

        # Send wheel +1 on webui FIFO (with HI_RES + REL_WHEEL dedup)
        os.write(w_webui, ev(EV_REL, REL_WHEEL_HI_RES, 120) + ev(EV_REL, REL_WHEEL, 1) + syn())
        for fd in mgr.select_fds():
            if fd in mgr.fd_to_id:
                mgr.handle_readable(fd)
        pkts = recv_osc_packets(hub_sock)
        got = {a: args[0] for a, args, _ in pkts if a.startswith("/olms/ext/aux/2/ch/")}
        assert set(got.keys()) == {
            "/olms/ext/aux/2/ch/1/fader",
            "/olms/ext/aux/2/ch/2/fader",
            "/olms/ext/aux/2/ch/3/fader",
        }, got
        assert got["/olms/ext/aux/2/ch/1/fader"] > 0.50
        assert got["/olms/ext/aux/2/ch/2/fader"] < 0.60

        # Bidirectional feedback echo suppression vs real tablet update
        # 1) Echo of value just sent -> ignored
        hub_sock.sendto(osc_encode("/olms/ext/aux/2/ch/1/fader", float(got["/olms/ext/aux/2/ch/1/fader"])), peer_addr)
        # 2) External tablet move on ch 2 while balance=0 -> re-anchors baseline
        old_b1 = mgr.devices["mm-webui"]["state"].baseline[1]
        for fd in list(mgr.sock_to_id.keys()):
            mgr.handle_readable(fd)
        assert math.isclose(mgr.devices["mm-webui"]["state"].baseline[1], old_b1, abs_tol=1e-6)

        # Reset via middle click, then send tablet update on ch 1 to 0.22
        os.write(w_webui, ev(EV_KEY, BTN_MIDDLE, 1) + syn())
        for fd in list(mgr.fd_to_id.keys()):
            if mgr.fd_to_id[fd] == "mm-webui":
                mgr.handle_readable(fd)
        _ = recv_osc_packets(hub_sock)
        hub_sock.sendto(osc_encode("/olms/ext/aux/2/ch/1/fader", 0.22), peer_addr)
        time.sleep(0.02)
        for fd in list(mgr.sock_to_id.keys()):
            if mgr.sock_to_id[fd] == "mm-webui":
                mgr.handle_readable(fd)
        assert math.isclose(mgr.devices["mm-webui"]["state"].baseline[1], 0.22, abs_tol=1e-4)

        # Direct Slave engine mode (/strip/send/fader)
        os.write(w_eng, ev(EV_REL, REL_WHEEL, 1) + syn())
        for fd in list(mgr.fd_to_id.keys()):
            if mgr.fd_to_id[fd] == "mm-engine":
                mgr.handle_readable(fd)
        epkts = recv_osc_packets(eng_sock)
        send_msgs = {(args[0], args[1]): args[2] for a, args, _ in epkts if a == "/strip/send/fader"}
        assert set(send_msgs.keys()) == {(5, 4), (6, 4)}, epkts
        assert send_msgs[(5, 4)] > 0.40
        assert send_msgs[(6, 4)] < 0.70

        # Hot-plug disconnect (EOF on write close) & clean reconnect
        os.close(w_webui)
        for fd in list(mgr.fd_to_id.keys()):
            if mgr.fd_to_id[fd] == "mm-webui":
                mgr.handle_readable(fd)
        assert "mm-webui" not in mgr.devices
        assert "mm-engine" in mgr.devices

        # Reconnect
        mgr.scan_hotplug()
        assert "mm-webui" in mgr.devices

        # Cleanup
        os.close(w_eng)
        mgr.close_all()
        hub_sock.close()
        eng_sock.close()
    print("PASS: test_manager_e2e_webui_engine_and_hotplug")


def test_webui_rbac_node():
    with tempfile.TemporaryDirectory(prefix="olms-hid-node-") as td:
        ctrl = Path(td)
        (ctrl / "hid-off.json").write_text(json.dumps({
            "id": "hid-off", "protocol": "hid_more_me", "enabled": False,
            "aux_id": 2, "device_by_path": "pci-test",
        }))
        (ctrl / "hid-on.json").write_text(json.dumps({
            "id": "hid-on", "protocol": "hid_more_me", "enabled": True,
            "aux_id": 2, "device_by_path": "pci-test",
        }))
        js = f"""
const fs = require("fs");
const path = require("path");
const dgram = require("dgram");
const {{ createAuthManager }} = require({json.dumps(str(REPO_ROOT / "webui" / "olms-auth.js"))});
const {{ createControllerHub }} = require({json.dumps(str(REPO_ROOT / "webui" / "olms-controllers.js"))});
const auth = createAuthManager({{ fs, path, filePath: {json.dumps(str(ctrl / "no-auth.json"))} }});
const hub = createControllerHub({{ fs, path, dgram, auth, ctrlDir: {json.dumps(str(ctrl))}, ctrlPort: 0, callbacks: {{ getContext: () => ({{ opState: "show", maxInputs: 48, maxAux: 16 }}), notifyStatus: () => {{}} }} }});
hub.loadProfilesIfChanged(true);
const st = hub.getStatus();
if (st.profileCount !== 1 || st.profileNames !== "hid-on") {{
  throw new Error("Expected only hid-on enabled, got: " + JSON.stringify(st));
}}
const prof = {{ id: "hid-on", protocol: "hid_more_me", role: "musician", aux_sends: [2] }};
const ctx = {{ opState: "show", maxInputs: 48, maxAux: 16 }};
if (!auth.authorizeExternal(prof, "/olms/ext/aux/2/ch/1/fader", ctx).allowed) throw new Error("aux 2 ch 1 denied");
if (auth.authorizeExternal(prof, "/olms/ext/aux/1/ch/1/fader", ctx).allowed) throw new Error("aux 1 wrongly allowed");
if (auth.authorizeExternal(prof, "/olms/ext/master/fader", ctx).allowed) throw new Error("master wrongly allowed");
console.log("NODE_RBAC_OK");
"""
        proc = subprocess.run(["node", "-e", js], capture_output=True, text=True, check=True)
        assert "NODE_RBAC_OK" in proc.stdout
    print("PASS: test_webui_rbac_node")


def main():
    test_crossfade_curve()
    test_evdev_decoding_and_safety()
    test_opt_in_and_path_validation()
    test_manager_e2e_webui_engine_and_hotplug()
    test_webui_rbac_node()
    print("ALL 5/5 P3-01 STEP 5C HID TESTS PASSED")


if __name__ == "__main__":
    main()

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

"""Isolated /tmp tests for Core 0 MIDI Clock, HID Footswitch Tap, and Ableton Link."""

import importlib.util
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
LIB_DIR = REPO / "lib" / "olms"
sys.path.insert(0, str(LIB_DIR))

from hid_more_me import EV_KEY, INPUT_EVENT_FMT, HidMoreMeManager, HidTapTempo, osc_decode

spec = importlib.util.spec_from_file_location("controller_bridge", str(LIB_DIR / "controller-bridge.py"))
cb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cb)


def test_midi_clock_tracker():
    trk = cb.MidiClockTracker()
    target_bpm = 128.0
    pulse_ns = int((60.0 / (target_bpm * 24.0)) * 1e9)
    now = 1_000_000_000
    last_bpm = None
    # Feed 48 jittered pulses (+/- 1.5 ms) + 1 huge outlier spike
    for i in range(48):
        jitter = ((i % 5) - 2) * 500_000
        if i == 20:
            jitter = 55_000_000  # outlier rejected
        now += pulse_ns + jitter
        res = trk.on_clock(now)
        if res is not None:
            last_bpm = res
    assert last_bpm is not None, "MidiClockTracker produced no BPM"
    assert abs(last_bpm - target_bpm) <= 0.35, f"BPM off: {last_bpm} vs {target_bpm}"

    # STOP resets active flag and halts heartbeat
    trk.on_stop()
    assert not trk.active
    print(f"PASS: MidiClockTracker (128 BPM jittered -> {last_bpm:.2f} BPM, outlier rejected, STOP resets)")


def test_hid_tap_tempo_debounce_and_unplug():
    prof = {
        "id": "pedal-test",
        "name": "Test Pedal",
        "protocol": "hid_tap_tempo",
        "enabled": True,
        "device_by_path": "pci-test-usb-event-kbd",
        "key_codes": [28],
        "debounce_ms": 150,
    }
    st = HidTapTempo(prof)
    ev_down = struct.pack(INPUT_EVENT_FMT, 0, 0, EV_KEY, 28, 1)
    ev_up = struct.pack(INPUT_EVENT_FMT, 0, 0, EV_KEY, 28, 0)
    ev_other = struct.pack(INPUT_EVENT_FMT, 0, 0, EV_KEY, 57, 1)

    # First press triggers
    ok, _, lbl = st.feed_bytes(ev_down, now_ns=1_000_000_000)
    assert ok and lbl == "tap(key=28)"
    # Release ignored
    ok, _, _ = st.feed_bytes(ev_up, now_ns=1_050_000_000)
    assert not ok
    # Bounce within 150 ms rejected
    ok, _, _ = st.feed_bytes(ev_down, now_ns=1_080_000_000)
    assert not ok
    # Wrong key code rejected
    ok, _, _ = st.feed_bytes(ev_other, now_ns=1_500_000_000)
    assert not ok
    # Valid second press after >= 150 ms accepted
    ok, _, _ = st.feed_bytes(ev_down, now_ns=1_500_000_000)
    assert ok and st.taps_sent == 2

    # Manager hot-plug isolation in /tmp (no real /dev/input touched)
    with tempfile.TemporaryDirectory(prefix="olms_hid_tap_") as td:
        tmp = Path(td)
        cdir = tmp / "ctrl"
        bdir = tmp / "by-path"
        cdir.mkdir()
        bdir.mkdir()
        ev_file = tmp / "event99"
        ev_file.write_bytes(b"")
        link = bdir / "pci-test-usb-event-kbd"
        link.symlink_to(ev_file)
        (cdir / "pedal.json").write_text(json.dumps(prof), encoding="utf-8")

        mgr = HidMoreMeManager(cdir, by_path_dir=bdir, sys_root=tmp, use_grab=False)
        mgr.load_profiles(force=True)
        mgr.scan_hotplug()
        assert len(mgr.devices) == 1
        # Simulate unplug
        link.unlink()
        mgr.scan_hotplug()
        assert len(mgr.devices) == 0
        mgr.close_all()
    print("PASS: HidTapTempo (EV_KEY filter, 150 ms debounce, hot-unplug safe)")


def test_ableton_link_bridge_graceful_and_mock():
    script = LIB_DIR / "ableton-link-bridge.py"
    # 1. No backend running -> clean exit 0
    r = subprocess.run(
        [sys.executable, str(script), "--carabiner-port", "19999"],
        capture_output=True, text=True, timeout=5,
    )
    assert r.returncode == 0, f"expected exit 0, got {r.returncode}: {r.stderr}"

    # 2. Mock Carabiner TCP server -> forwards /olms/tempo/link_bpm over UDP
    udp_rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp_rx.bind(("127.0.0.1", 0))
    udp_port = udp_rx.getsockname()[1]
    udp_rx.settimeout(3.0)

    tcp_srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    tcp_srv.bind(("127.0.0.1", 0))
    tcp_srv.listen(1)
    tcp_port = tcp_srv.getsockname()[1]

    def serve_once():
        conn, _ = tcp_srv.accept()
        try:
            _ = conn.recv(1024)
            conn.sendall(b"table-status { :peers 1 :bpm 132.500000 :start 0.0 :beat 1.0 }\n")
            time.sleep(0.3)
        finally:
            conn.close()
            tcp_srv.close()

    t = threading.Thread(target=serve_once, daemon=True)
    t.start()
    proc = subprocess.Popen(
        [sys.executable, str(script), "--carabiner-port", str(tcp_port), "--tempo-osc-port", str(udp_port)],
    )
    try:
        pkt, _ = udp_rx.recvfrom(1024)
        addr, args = osc_decode(pkt)
        assert addr == "/olms/tempo/link_bpm" and abs(args[0] - 132.5) < 0.05
    finally:
        proc.terminate()
        proc.wait(timeout=3)
        udp_rx.close()
    print("PASS: ableton-link-bridge.py (graceful no-backend exit 0 + mock Carabiner -> OSC)")


if __name__ == "__main__":
    test_midi_clock_tracker()
    test_hid_tap_tempo_debounce_and_unplug()
    test_ableton_link_bridge_graceful_and_mock()
    print("ALL PYTHON TEMPO CONTROLLER TESTS PASSED")

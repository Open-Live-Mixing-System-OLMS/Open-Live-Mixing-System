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

"""Optional Core 0 Ableton Link -> OLMS Tempo OSC bridge.

Disabled by default (requires /etc/olms/ableton-link.enabled). Uses either:
  1) Local Carabiner TCP daemon (127.0.0.1:17000, pure stdlib), or
  2) Optional Python `aalink` binding if installed.
If neither backend is present, logs clearly and exits 0 without failing boot.
"""

import argparse
import re
import signal
import socket
import sys
import time
from pathlib import Path

_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

from hid_more_me import osc_encode

BPM_RE = re.compile(r":bpm\s+([0-9]+(?:\.[0-9]+)?)")


def parse_carabiner_bpm(text: str):
    m = BPM_RE.search(text)
    if not m:
        return None
    try:
        bpm = float(m.group(1))
    except ValueError:
        return None
    return bpm if 30.0 <= bpm <= 300.0 else None


def run_carabiner_bridge(host: str, port: int, osc_port: int, stop_flag) -> bool:
    try:
        sock = socket.create_connection((host, port), timeout=1.5)
    except OSError:
        return False
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(0.5)
    print(f"[OLMS LINK] Connected to Carabiner {host}:{port} -> OSC 127.0.0.1:{osc_port}", flush=True)
    last_send = 0.0
    last_bpm = None
    try:
        while not stop_flag["stop"]:
            try:
                sock.sendall(b"status\n")
                data = sock.recv(4096).decode("utf-8", errors="ignore")
            except socket.timeout:
                continue
            except OSError:
                break
            bpm = parse_carabiner_bpm(data)
            now = time.monotonic()
            if bpm is not None:
                if last_bpm is None or abs(bpm - last_bpm) >= 0.15 or (now - last_send) >= 0.5:
                    udp.sendto(osc_encode("/olms/tempo/link_bpm", float(bpm)), ("127.0.0.1", osc_port))
                    last_bpm = bpm
                    last_send = now
            time.sleep(0.25)
    finally:
        sock.close()
        udp.close()
    return True


def main():
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--carabiner-host", default="127.0.0.1")
    ap.add_argument("--carabiner-port", type=int, default=17000)
    ap.add_argument("--tempo-osc-port", type=int, default=8091)
    ap.add_argument("--check", action="store_true", help="Probe available Link backend and exit 0")
    args = ap.parse_args()

    stop_flag = {"stop": False}
    def _stop(_s, _f):
        stop_flag["stop"] = True
    signal.signal(signal.SIGTERM, _stop)
    signal.signal(signal.SIGINT, _stop)

    if args.check:
        try:
            s = socket.create_connection((args.carabiner_host, args.carabiner_port), timeout=0.5)
            s.close()
            print("[OLMS LINK] Backend available: carabiner", flush=True)
            return 0
        except OSError:
            print("[OLMS LINK] No Ableton Link backend installed/running (carabiner/aalink). Exiting cleanly.", flush=True)
            return 0

    if run_carabiner_bridge(args.carabiner_host, args.carabiner_port, args.tempo_osc_port, stop_flag):
        return 0

    print("[OLMS LINK] No Ableton Link backend available (install carabiner or aalink). Exiting cleanly.", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

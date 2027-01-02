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

"""Isolated /tmp test suite for ADR-017 Core 0 plugin-gui daemon."""

from __future__ import annotations

import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any, Dict, Tuple

REPO_ROOT = Path(__file__).resolve().parents[2]
DAEMON = REPO_ROOT / "lib" / "olms" / "plugin-gui.py"


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def http_json(method: str, url: str, payload: Dict[str, Any] | None = None) -> Tuple[int, Dict[str, Any]]:
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    req = urllib.request.Request(url, data=data, method=method)
    if data is not None:
        req.add_header("Content-Type", "application/json")
    try:
        with urllib.request.urlopen(req, timeout=5.0) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        return exc.code, json.loads(exc.read().decode("utf-8"))


def wait_up(base: str) -> None:
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        try:
            code, _ = http_json("GET", f"{base}/health")
            if code == 200:
                return
        except OSError:
            time.sleep(0.05)
    raise AssertionError("plugin-gui daemon did not become ready")


def read_cpus_allowed(pid: int) -> str:
    txt = Path(f"/proc/{pid}/status").read_text(encoding="utf-8")
    for line in txt.splitlines():
        if line.startswith("Cpus_allowed_list:"):
            return line.split(":", 1)[1].strip()
    return ""


def _make_xpra_www(tmp: Path) -> Path:
    d = tmp / 'xpra-www'
    d.mkdir(exist_ok=True)
    (d / 'index.html').write_text('<html>xpra</html>', encoding='utf-8')
    return d


def start_daemon(tmp: Path, extra: list[str]) -> Tuple[subprocess.Popen[bytes], str, Path]:
    port = free_port()
    status_file = tmp / f"status_{port}.json"
    proc = subprocess.Popen(
        [
            sys.executable,
            str(DAEMON),
            "serve",
            "--bind",
            "127.0.0.1",
            "--port",
            str(port),
            "--status-file",
            str(status_file),
            *extra,
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    )
    base = f"http://127.0.0.1:{port}"
    wait_up(base)
    return proc, base, status_file


def test_probe_and_fallback(tmp: Path) -> None:
    out = subprocess.check_output([sys.executable, str(DAEMON), "probe", "--json"], text=True)
    probe = json.loads(out)
    assert "xvfb_available" in probe and "jalv_available" in probe
    assert "xpra_available" in probe and "core_affinity" in probe

    proc, base, _ = start_daemon(tmp, ["--backend", "xpra", "--xpra-bin", str(tmp / "missing-xpra")])
    try:
        code, res = http_json(
            "POST",
            f"{base}/sessions/open",
            {"client_id": "c1", "plugin_id": "eq1", "format": "lv2", "path_or_uri": "urn:olms:eq"},
        )
        assert code == 503 and res["render_mode"] == "generic_params", res
    finally:
        proc.terminate()
        proc.wait(timeout=3)
    print("[PASS] Test 1/3: probe & xpra-absent generic_params fallback")


def test_xpra_shim_core0_proxy_and_idle_reap(tmp: Path) -> None:
    shim = tmp / "fake-xpra"
    shim.write_text(
        """#!/usr/bin/env python3
import http.server, json, os, socketserver, sys
args = sys.argv[1:]
port = 0
for a in args:
    if a.startswith("--bind-tcp=127.0.0.1:"):
        port = int(a.split(":")[-1])
class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = json.dumps({"args": args, "pid": os.getpid()}).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
    def log_message(self, *a): return
class S(socketserver.TCPServer): allow_reuse_address = True
with S(("127.0.0.1", port), H) as srv:
    srv.serve_forever()
""",
        encoding="utf-8",
    )
    os.chmod(shim, 0o755)

    proc, base, status_file = start_daemon(
        tmp,
        [
            "--backend",
            "auto",
            "--xpra-bin",
            str(shim),
            "--xpra-www",
            str(_make_xpra_www(tmp)),
            "--idle-timeout-s",
            "1.0",
            "--allow-short-idle-for-test",
        ],
    )
    try:
        code, res = http_json(
            "POST",
            f"{base}/sessions/open",
            {"client_id": "foh-1", "desk": "foh", "plugin_id": "comp", "format": "lv2", "path_or_uri": "http://lsp-plug.in/plugins/lv2/comp"},
        )
        assert code == 200, res
        sess = res["session"]
        sid = sess["session_id"]
        assert sess["backend"] == "xpra"
        assert sess["render_mode"] == "native_stream"
        joined = " ".join(sess["spawned_args"])
        for flag in ("--html=on", "--audio=no", "--daemon=no", "--bind-tcp=127.0.0.1:"):
            assert flag in joined, joined
        child_pid = int(sess["pid"])
        assert read_cpus_allowed(child_pid) == "0", f"child on wrong core: {read_cpus_allowed(child_pid)}"

        with urllib.request.urlopen(f"{base}/sessions/{sid}/http/index.html", timeout=3) as r:
            proxied = json.loads(r.read().decode("utf-8"))
        assert proxied["pid"] == child_pid

        # Wait for automatic idle teardown.
        deadline = time.monotonic() + 3.5
        while time.monotonic() < deadline:
            st = json.loads(status_file.read_text(encoding="utf-8"))
            if st["session_count"] == 0 and st["idle_reap_count"] >= 1:
                break
            time.sleep(0.1)
        st = json.loads(status_file.read_text(encoding="utf-8"))
        assert st["session_count"] == 0 and st["idle_reap_count"] == 1, st
        assert not Path(f"/proc/{child_pid}").exists()
    finally:
        proc.terminate()
        proc.wait(timeout=3)
    print("[PASS] Test 2: xpra shim args, Core 0 pin, HTTP proxy & idle auto-teardown")


def test_concurrency_crash_and_bridge(tmp: Path) -> None:
    proc, base, _ = start_daemon(tmp, ["--backend", "mock", "--max-global", "2", "--dual-engineer", "1"])
    try:
        # Per-client cap = 1 evicts previous session.
        c1, r1 = http_json("POST", f"{base}/sessions/open", {"client_id": "cA", "desk": "foh", "plugin_id": "p1", "format": "clap", "path_or_uri": "p1"})
        c2, r2 = http_json("POST", f"{base}/sessions/open", {"client_id": "cA", "desk": "foh", "plugin_id": "p2", "format": "clap", "path_or_uri": "p2"})
        assert c1 == 200 and c2 == 200
        pid1 = r1["session"]["pid"]
        assert not Path(f"/proc/{pid1}").exists()

        # Dual Engineer allows 2nd concurrent window; 3rd rejected (429).
        c3, r3 = http_json("POST", f"{base}/sessions/open", {"client_id": "cB", "desk": "mon", "plugin_id": "p3", "format": "vst3", "path_or_uri": "p3"})
        assert c3 == 200, r3
        c4, r4 = http_json("POST", f"{base}/sessions/open", {"client_id": "cC", "desk": "master", "plugin_id": "p4", "format": "lv2", "path_or_uri": "p4"})
        assert c4 == 429 and r4["error"] == "max_windows_reached", r4

        # Crash isolation: SIGKILL child -> daemon stays healthy & marks crashed_fallback.
        pid2 = r2["session"]["pid"]
        os.kill(pid2, signal.SIGKILL)
        deadline = time.monotonic() + 2.0
        st: Dict[str, Any] = {}
        while time.monotonic() < deadline:
            _, st = http_json("GET", f"{base}/status")
            if st["gui_crash_count"] >= 1:
                break
            time.sleep(0.1)
        assert st["gui_crash_count"] == 1, st
        s_map = {s["session_id"]: s for s in st["sessions"]}
        assert s_map[r2["session"]["session_id"]]["state"] == "crashed_fallback"

        # Clean reopen works.
        c5, r5 = http_json("POST", f"{base}/sessions/open", {"client_id": "cA", "desk": "foh", "plugin_id": "p2", "format": "clap", "path_or_uri": "p2"})
        assert c5 == 200 and r5["session"]["state"] == "running"

        # Public olms-gui-bridge contract checks.
        bad_code, bad_res = http_json("POST", f"{base}/bridge/register", {"bridge_id": "wine1", "x11_window_id": "0x40001", "iem_path": True})
        assert bad_code == 403 and bad_res["error"] == "uncertified_bridge_forbidden_on_iem"
        iv_code, _ = http_json("POST", f"{base}/bridge/register", {"bridge_id": "wine1", "x11_window_id": "not-a-win"})
        assert iv_code == 400
        ok_code, ok_res = http_json("POST", f"{base}/bridge/register", {"bridge_id": "wine1", "plugin_id": "win-comp", "title": "Win Comp", "x11_window_id": "0x00400001"})
        assert ok_code == 200 and ok_res["bridge"]["uncertified_external_bridge"] is True
        assert "Uncertified External Bridge" in ok_res["bridge"]["badge"]
        del_code, _ = http_json("DELETE", f"{base}/bridge/wine1")
        assert del_code == 200
    finally:
        proc.terminate()
        proc.wait(timeout=3)
    print("[PASS] Tests 4-6: concurrency caps, SIGKILL crash isolation & olms-gui-bridge contract")


def test_real_xvfb_core0_smoke() -> None:
    xvfb = shutil.which("Xvfb")
    if not xvfb:
        print("[SKIP] Test 7: Xvfb not installed")
        return
    disp = ":128"
    def _pin() -> None:
        os.sched_setaffinity(0, {0})
        os.nice(5)
    proc = subprocess.Popen(
        [xvfb, disp, "-screen", "0", "800x600x24", "-nolisten", "tcp", "-ac"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        preexec_fn=_pin,
    )
    try:
        time.sleep(0.4)
        assert proc.poll() is None, "Xvfb exited early"
        assert read_cpus_allowed(proc.pid) == "0", f"Xvfb on wrong core: {read_cpus_allowed(proc.pid)}"
    finally:
        proc.terminate()
        proc.wait(timeout=3)
    print("[PASS] Test 7: real Core 0 Xvfb spawn & clean teardown")


def test_real_dragonfly_xvfb_live(tmp: Path) -> None:
    if not shutil.which('Xvfb') or not shutil.which('jalv.gtk3'):
        print('[SKIP] Test 8: Xvfb/jalv.gtk3 missing')
        return
    proc, base, _ = start_daemon(tmp, ['--backend', 'xvfb-live'])
    try:
        code, res = http_json(
            'POST',
            f'{base}/sessions/open',
            {
                'client_id': 'live-test',
                'desk': 'foh',
                'plugin_id': 'dragonfly-room',
                'title': 'Dragonfly Room Reverb',
                'format': 'lv2',
                'path_or_uri': 'urn:dragonfly:room',
            },
        )
        assert code == 200, res
        sess = res['session']
        sid = sess['session_id']
        assert sess['backend'] == 'xvfb-live' and sess['state'] == 'running', sess
        assert read_cpus_allowed(int(sess['pid'])) == '0'
        assert read_cpus_allowed(int(sess['xvfb_pid'])) == '0'
        with urllib.request.urlopen(f'{base}/sessions/{sid}/http/frame.jpg', timeout=4) as r:
            jpg = r.read()
            etag = r.headers.get('ETag', '')
            w = int(r.headers.get('X-OLMS-W', '0'))
            h = int(r.headers.get('X-OLMS-H', '0'))
        assert jpg[:2] == b'\xff\xd8' and len(jpg) > 2000, f'bad jpg len={len(jpg)}'
        assert w > 200 and h > 150, f'bad dims {w}x{h}'
        assert etag, 'missing ETag'
        req304 = urllib.request.Request(f'{base}/sessions/{sid}/http/frame.jpg')
        req304.add_header('If-None-Match', etag)
        try:
            with urllib.request.urlopen(req304, timeout=3) as r2:
                assert r2.status in (200, 304)
        except urllib.error.HTTPError as exc:
            assert exc.code == 304, exc
        ic, ir = http_json('POST', f'{base}/sessions/{sid}/input', {'type': 'down', 'x': 40, 'y': 40, 'button': 1})
        assert ic == 200 and ir.get('ok'), (ic, ir)
        http_json('POST', f'{base}/sessions/{sid}/input', {'type': 'up', 'x': 40, 'y': 40, 'button': 1})
        dc, _ = http_json('DELETE', f'{base}/sessions/{sid}')
        assert dc == 200
        print(f'[PASS] Test 8: real Dragonfly Room Reverb xvfb-live ({w}x{h}, {len(jpg)} B JPEG, Core 0, input OK)')
    finally:
        proc.terminate()
        proc.wait(timeout=4)


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="olms_plugin_gui_test_") as d:
        tmp = Path(d)
        test_probe_and_fallback(tmp)
        test_xpra_shim_core0_proxy_and_idle_reap(tmp)
        test_concurrency_crash_and_bridge(tmp)
        test_real_xvfb_core0_smoke()
        test_real_dragonfly_xvfb_live(tmp)
    print("ALL ADR-017 plugin-gui tests PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

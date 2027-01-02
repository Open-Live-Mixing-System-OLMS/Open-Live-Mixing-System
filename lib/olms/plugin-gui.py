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

"""Isolated Core 0 on-demand native third-party plugin GUI daemon (ADR-017).

- Pure Python 3 standard library (zero extra runtime dependencies).
- Self-pins daemon and every spawned child process strictly to Core 0 (nice +5).
- Pluggable backend: `xpra` (single-window HTML5 baseline), `auto`, or `mock` (tests).
- Public `olms-gui-bridge` registration contract for uncertified external bridges
  (hard-blocks IEM paths, always badges as uncertified, zero Wine bundled).
- Enforces per-client cap (1), global cap (2 in Dual Engineer / 1 otherwise),
  idle auto-teardown (10-30 s), and crash-isolation watchdog (0 audio X-runs).
"""

from __future__ import annotations

import argparse
import http.server
import json
import os
import re
import shlex
import shutil
import signal
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

try:
    from plugin_gui_xvfb import XvfbLiveSession, is_xvfb_live_available
except Exception:
    XvfbLiveSession = None  # type: ignore[assignment]
    def is_xvfb_live_available() -> bool:  # type: ignore[misc]
        return False

UNCERTIFIED_BADGE = "Uncertified External Bridge (use at own risk)"
VALID_FORMATS = ("clap", "lv2", "vst3", "bridge")
VALID_DESKS = ("master", "foh", "mon")
VALID_BACKENDS = ("auto", "xpra", "xvfb-live", "mock")
IDENT_RE = re.compile(r"^[A-Za-z0-9._:-]{1,64}$")
WIN_HEX_RE = re.compile(r"^0x[0-9a-fA-F]{1,16}$")
WIN_DEC_RE = re.compile(r"^[1-9][0-9]{0,19}$")
DISPLAY_RE = re.compile(r"^:[0-9]{1,3}$")
SAFE_PATH_RE = re.compile(r"^[A-Za-z0-9._:/+=@%~,-]{1,512}$")
MAX_HTTP_BODY = 64 * 1024
MAX_PROXY_BYTES = 4 * 1024 * 1024
DISPLAY_RANGE = range(110, 130)

MOCK_SERVER_CODE = r"""
import http.server, os, socketserver, sys
port = int(sys.argv[1])
title = sys.argv[2]
win_id = sys.argv[3]
class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/health":
            body = b'{"ok":true,"backend":"mock"}'
            ctype = "application/json"
        else:
            body = (f"<!doctype html><html><body><h3>{title}</h3>"
                    f"<div id='win'>{win_id}</div>"
                    f"<div id='pid'>{os.getpid()}</div></body></html>").encode("utf-8")
            ctype = "text/html; charset=utf-8"
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
    def log_message(self, fmt, *args):
        return
class S(socketserver.TCPServer):
    allow_reuse_address = True
with S(("127.0.0.1", port), H) as srv:
    srv.serve_forever()
"""


def clamp_idle_timeout(val: float, allow_short: bool) -> float:
    if allow_short:
        return max(0.5, min(30.0, float(val)))
    return max(10.0, min(30.0, float(val)))


def pin_current_process_to_core0(apply_nice: bool = False) -> List[int]:
    try:
        os.sched_setaffinity(0, {0})
    except (AttributeError, OSError, PermissionError):
        pass
    if apply_nice:
        try:
            os.nice(5)
        except OSError:
            pass
    try:
        return sorted(os.sched_getaffinity(0))
    except (AttributeError, OSError):
        return []


def _child_preexec_core0() -> None:
    try:
        os.sched_setaffinity(0, {0})
    except (AttributeError, OSError, PermissionError):
        pass
    try:
        os.nice(5)
    except OSError:
        pass
    try:
        os.setsid()
    except OSError:
        pass


def atomic_write_json(path: Path, data: Dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.", dir=str(path.parent))
    try:
        payload = (json.dumps(data, indent=2, sort_keys=True) + "\n").encode("utf-8")
        with os.fdopen(fd, "wb") as f:
            f.write(payload)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp_name, 0o644)
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def find_free_loopback_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def find_free_x11_display() -> Optional[int]:
    for disp in DISPLAY_RANGE:
        if not Path(f"/tmp/.X{disp}-lock").exists() and not Path(f"/tmp/.X11-unix/X{disp}").exists():
            return disp
    return None


def wait_tcp_ready(host: str, port: int, proc: subprocess.Popen[bytes], timeout_s: float = 3.0) -> bool:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            return False
        try:
            with socket.create_connection((host, port), timeout=0.15):
                return True
        except OSError:
            time.sleep(0.05)
    return False


def validate_ident(raw: Any, field_name: str = "id") -> str:
    if not isinstance(raw, str) or not IDENT_RE.match(raw):
        raise ValueError(f"invalid_{field_name}")
    return raw


def validate_x11_window_id(raw: Any) -> str:
    if isinstance(raw, int) and raw > 0:
        return hex(raw)
    if isinstance(raw, str) and (WIN_HEX_RE.match(raw) or WIN_DEC_RE.match(raw)):
        return raw
    raise ValueError("invalid_x11_window_id")


def validate_display(raw: Any) -> Optional[str]:
    if raw is None or raw == "":
        return None
    if not isinstance(raw, str) or not DISPLAY_RE.match(raw):
        raise ValueError("invalid_display")
    return raw


def validate_plugin_path_or_uri(raw: Any) -> str:
    if not isinstance(raw, str) or not raw or ".." in raw or not SAFE_PATH_RE.match(raw):
        raise ValueError("invalid_plugin_path_or_uri")
    return raw


def resolve_jalv_bin() -> Optional[str]:
    for cand in ("jalv.gtk3", "jalv.qt5", "jalv.qt6", "jalv"):
        found = shutil.which(cand)
        if found:
            return found
    return None


def probe_environment(xpra_override: str = "", xpra_www: str = "") -> Dict[str, Any]:
    xpra_bin = xpra_override.strip() or os.environ.get("OLMS_PLUGIN_GUI_XPRA_BIN", "").strip()
    if xpra_bin:
        xpra_path = xpra_bin if (os.path.isfile(xpra_bin) and os.access(xpra_bin, os.X_OK)) else None
    else:
        xpra_path = shutil.which("xpra")
    xvfb_path = shutil.which("Xvfb")
    jalv_path = resolve_jalv_bin()
    xhost_path = shutil.which("xhost")
    www_dir = xpra_www.strip() or os.environ.get("OLMS_PLUGIN_GUI_XPRA_WWW", "").strip() or "/usr/share/xpra/www"
    xpra_html5_ok = (Path(www_dir) / "index.html").is_file()
    xvfb_live_ok = is_xvfb_live_available()
    try:
        aff = sorted(os.sched_getaffinity(0))
    except (AttributeError, OSError):
        aff = []
    return {
        "xpra_available": bool(xpra_path),
        "xpra_bin": xpra_path or "",
        "xpra_html5_available": xpra_html5_ok,
        "xpra_www_dir": www_dir,
        "xvfb_live_available": xvfb_live_ok,
        "xvfb_available": bool(xvfb_path),
        "xvfb_bin": xvfb_path or "",
        "jalv_available": bool(jalv_path),
        "jalv_bin": jalv_path or "",
        "xhost_available": bool(xhost_path),
        "core_affinity": aff,
        "core0_isolated": (aff == [0]) if aff else False,
        "supported_formats": list(VALID_FORMATS),
    }


def build_bridge_spec() -> Dict[str, Any]:
    return {
        "contract": "olms-gui-bridge",
        "version": "1.0",
        "adr": "ADR-017",
        "wine_bundled": False,
        "isolation": {
            "cpu_core": 0,
            "nice": 5,
            "boot_x11_required": False,
            "audio_circuit_breaker_ms": 5,
        },
        "endpoints": {
            "register": "POST /bridge/register",
            "list": "GET /bridges",
            "unregister": "DELETE /bridge/<bridge_id>",
        },
        "register_schema": {
            "bridge_id": "string matching ^[A-Za-z0-9._:-]{1,64}$",
            "plugin_id": "string matching ^[A-Za-z0-9._:-]{1,64}$",
            "title": "human-readable plugin name (<= 96 chars)",
            "x11_window_id": "hex 0x... or positive integer X11 Window ID",
            "display": "optional X11 display (e.g. :105)",
            "pid": "optional positive integer PID",
            "iem_path": "boolean; true is HARD-REJECTED (403)",
        },
        "mandatory_badge": UNCERTIFIED_BADGE,
    }


def build_xpra_args(
    xpra_bin: str,
    display_num: int,
    tcp_port: int,
    child_cmd: Optional[str],
    shadow_display: Optional[str] = None,
) -> List[str]:
    common = [
        "--daemon=no",
        f"--bind-tcp=127.0.0.1:{tcp_port}",
        "--html=on",
        "--audio=no",
        "--pulseaudio=no",
        "--webcam=no",
        "--printing=no",
        "--mdns=no",
        "--dbus-launch=no",
        "--notifications=no",
        "--system-tray=no",
        "--bell=no",
        "--sharing=no",
        "--clipboard=no",
    ]
    if shadow_display:
        return [xpra_bin, "shadow", shadow_display, *common]
    if not child_cmd:
        raise ValueError("missing_start_child")
    return [
        xpra_bin,
        "start",
        f":{display_num}",
        *common,
        "--exit-with-children=yes",
        f"--start-child={child_cmd}",
    ]


@dataclass
class BridgeRecord:
    bridge_id: str
    plugin_id: str
    title: str
    x11_window_id: str
    display: Optional[str]
    pid: Optional[int]
    iem_path: bool
    registered_at: float
    uncertified_external_bridge: bool = True
    badge: str = UNCERTIFIED_BADGE

    def to_dict(self) -> Dict[str, Any]:
        return {
            "bridge_id": self.bridge_id,
            "plugin_id": self.plugin_id,
            "title": self.title,
            "x11_window_id": self.x11_window_id,
            "display": self.display,
            "pid": self.pid,
            "iem_path": self.iem_path,
            "registered_at": round(self.registered_at, 3),
            "uncertified_external_bridge": self.uncertified_external_bridge,
            "badge": self.badge,
        }


@dataclass
class GuiSession:
    session_id: str
    client_id: str
    desk: str
    plugin_id: str
    title: str
    plugin_format: str
    path_or_uri: str
    backend: str
    render_mode: str
    state: str
    tcp_port: int
    display_num: Optional[int]
    created_at: float
    last_heartbeat: float
    uncertified_external_bridge: bool
    badge: str
    bridge_id: Optional[str] = None
    x11_window_id: Optional[str] = None
    cpu_pct: float = 0.0
    latency_ms: float = 0.0
    message: str = ""
    proc: Optional[subprocess.Popen[bytes]] = field(default=None, repr=False)
    xvfb_session: Any = field(default=None, repr=False)
    spawned_args: List[str] = field(default_factory=list)

    def to_dict(self) -> Dict[str, Any]:
        return {
            "session_id": self.session_id,
            "client_id": self.client_id,
            "desk": self.desk,
            "plugin_id": self.plugin_id,
            "title": self.title,
            "format": self.plugin_format,
            "path_or_uri": self.path_or_uri,
            "backend": self.backend,
            "render_mode": self.render_mode,
            "state": self.state,
            "tcp_port": self.tcp_port,
            "display": f":{self.display_num}" if self.display_num is not None else None,
            "pid": self.proc.pid if self.proc is not None else (self.xvfb_session.pids().get("plugin_pid") if self.xvfb_session is not None else None),
            "xvfb_pid": self.xvfb_session.pids().get("xvfb_pid") if self.xvfb_session is not None else None,
            "created_at": round(self.created_at, 3),
            "last_heartbeat": round(self.last_heartbeat, 3),
            "idle_s": round(max(0.0, time.monotonic() - self.last_heartbeat), 2),
            "uncertified_external_bridge": self.uncertified_external_bridge,
            "badge": self.badge,
            "bridge_id": self.bridge_id,
            "x11_window_id": self.x11_window_id,
            "cpu_pct": self.cpu_pct,
            "latency_ms": self.latency_ms,
            "message": self.message,
            "spawned_args": self.spawned_args,
        }


def terminate_proc_group(proc: Optional[subprocess.Popen[bytes]], timeout_s: float = 1.5) -> None:
    if proc is None or proc.poll() is not None:
        return
    try:
        os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
    except OSError:
        try:
            proc.terminate()
        except OSError:
            return
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            return
        time.sleep(0.05)
    try:
        os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
    except OSError:
        try:
            proc.kill()
        except OSError:
            pass
    try:
        proc.wait(timeout=0.5)
    except subprocess.TimeoutExpired:
        pass


class PluginGuiManager:
    def __init__(
        self,
        backend: str,
        status_file: Path,
        idle_timeout_s: float,
        max_global: int,
        xpra_bin: str = "",
        xpra_www: str = "",
        dual_engineer: bool = True,
        clap_gui_bin: str = "",
        vst3_gui_bin: str = "",
    ) -> None:
        self.backend = backend
        self.status_file = status_file
        self.idle_timeout_s = idle_timeout_s
        self.max_global = max(1, min(2, int(max_global)))
        self.xpra_override = xpra_bin
        self.xpra_www = xpra_www
        self.dual_engineer = dual_engineer
        self.clap_gui_bin = clap_gui_bin or os.environ.get("OLMS_PLUGIN_GUI_CLAP_BIN", "")
        self.vst3_gui_bin = vst3_gui_bin or os.environ.get("OLMS_PLUGIN_GUI_VST3_BIN", "")
        self.lock = threading.RLock()
        self.sessions: Dict[str, GuiSession] = {}
        self.bridges: Dict[str, BridgeRecord] = {}
        self.gui_crash_count = 0
        self.idle_reap_count = 0
        self.last_status_write = 0.0
        self.stop_event = threading.Event()
        self.watcher = threading.Thread(target=self._watch_loop, name="olms-plugin-gui-watch", daemon=True)
        self.started_at = time.time()
        self.write_status(force=True)
        self.watcher.start()

    def stop(self) -> None:
        self.stop_event.set()
        procs: List[subprocess.Popen[bytes]] = []
        xvs: List[Any] = []
        with self.lock:
            for s in self.sessions.values():
                if s.proc is not None:
                    procs.append(s.proc)
                if s.xvfb_session is not None:
                    xvs.append(s.xvfb_session)
            self.sessions.clear()
        for xv in xvs:
            xv.stop()
        for p in procs:
            terminate_proc_group(p)
        self.write_status(force=True)

    def _effective_max_global(self) -> int:
        return self.max_global if self.dual_engineer else 1

    def status_snapshot(self) -> Dict[str, Any]:
        env = probe_environment(self.xpra_override, self.xpra_www)
        with self.lock:
            sessions = [s.to_dict() for s in self.sessions.values()]
            bridges = [b.to_dict() for b in self.bridges.values()]
            return {
                "ok": True,
                "adr": "ADR-017",
                "backend_configured": self.backend,
                "dual_engineer": self.dual_engineer,
                "max_windows_per_client": 1,
                "max_windows_global": self._effective_max_global(),
                "idle_timeout_s": self.idle_timeout_s,
                "active_window_count": sum(1 for s in self.sessions.values() if s.state == "running"),
                "session_count": len(sessions),
                "gui_crash_count": self.gui_crash_count,
                "idle_reap_count": self.idle_reap_count,
                "started_at": round(self.started_at, 3),
                "updated_at": round(time.time(), 3),
                "probe": env,
                "sessions": sessions,
                "bridges": bridges,
            }

    def write_status(self, force: bool = False) -> None:
        now = time.monotonic()
        if not force and (now - self.last_status_write) < 0.25:
            return
        self.last_status_write = now
        try:
            atomic_write_json(self.status_file, self.status_snapshot())
        except OSError:
            pass

    def _watch_loop(self) -> None:
        while not self.stop_event.wait(0.15):
            now = time.monotonic()
            to_kill: List[subprocess.Popen[bytes]] = []
            xv_to_stop: List[Any] = []
            changed = False
            with self.lock:
                for sid, s in list(self.sessions.items()):
                    if s.state == "running" and s.xvfb_session is not None:
                        if not s.xvfb_session.is_alive():
                            self.gui_crash_count += 1
                            s.state = "crashed_fallback"
                            s.render_mode = "generic_params"
                            s.message = "Plugin GUI exited unexpectedly on Core 0; audio unaffected (0 X-runs)."
                            xv_to_stop.append(s.xvfb_session)
                            s.xvfb_session = None
                            changed = True
                            continue
                        if (now - s.last_heartbeat) > self.idle_timeout_s:
                            self.idle_reap_count += 1
                            xv_to_stop.append(s.xvfb_session)
                            del self.sessions[sid]
                            changed = True
                    elif s.state == "running" and s.proc is not None:
                        if s.proc.poll() is not None:
                            self.gui_crash_count += 1
                            s.state = "crashed_fallback"
                            s.render_mode = "generic_params"
                            s.message = "Plugin GUI exited unexpectedly on Core 0; audio unaffected (0 X-runs)."
                            s.proc = None
                            changed = True
                            continue
                        if (now - s.last_heartbeat) > self.idle_timeout_s:
                            self.idle_reap_count += 1
                            to_kill.append(s.proc)
                            del self.sessions[sid]
                            changed = True
                    elif s.state in ("fallback", "crashed_fallback"):
                        if (now - s.last_heartbeat) > self.idle_timeout_s:
                            del self.sessions[sid]
                            changed = True
            for xv in xv_to_stop:
                xv.stop()
            for p in to_kill:
                terminate_proc_group(p)
            if changed:
                self.write_status(force=True)

    def register_bridge(self, payload: Dict[str, Any]) -> Tuple[int, Dict[str, Any]]:
        if payload.get("iem_path") is True:
            return 403, {
                "error": "uncertified_bridge_forbidden_on_iem",
                "message": "Uncertified external bridges are forbidden on unprotected musician IEM paths (ADR-017).",
            }
        try:
            bridge_id = validate_ident(payload.get("bridge_id"), "bridge_id")
            plugin_id = validate_ident(payload.get("plugin_id") or bridge_id, "plugin_id")
            win_id = validate_x11_window_id(payload.get("x11_window_id"))
            display = validate_display(payload.get("display"))
        except ValueError as exc:
            return 400, {"error": str(exc)}
        title = str(payload.get("title") or plugin_id).strip()[:96]
        pid_raw = payload.get("pid")
        pid_val = int(pid_raw) if isinstance(pid_raw, int) and pid_raw > 0 else None
        rec = BridgeRecord(
            bridge_id=bridge_id,
            plugin_id=plugin_id,
            title=title,
            x11_window_id=win_id,
            display=display,
            pid=pid_val,
            iem_path=False,
            registered_at=time.time(),
        )
        with self.lock:
            self.bridges[bridge_id] = rec
        self.write_status(force=True)
        return 200, {"ok": True, "bridge": rec.to_dict()}

    def unregister_bridge(self, bridge_id: str) -> Tuple[int, Dict[str, Any]]:
        to_kill: List[subprocess.Popen[bytes]] = []
        with self.lock:
            if bridge_id not in self.bridges:
                return 404, {"error": "bridge_not_found"}
            del self.bridges[bridge_id]
            for sid, s in list(self.sessions.items()):
                if s.bridge_id == bridge_id:
                    if s.proc is not None:
                        to_kill.append(s.proc)
                    del self.sessions[sid]
        for p in to_kill:
            terminate_proc_group(p)
        self.write_status(force=True)
        return 200, {"ok": True, "bridge_id": bridge_id}

    def _build_child_command(self, fmt: str, path_or_uri: str) -> Optional[str]:
        if fmt == "lv2":
            jalv = resolve_jalv_bin()
            if not jalv:
                return None
            return f"{shlex.quote(jalv)} -m {shlex.quote(path_or_uri)}"
        if fmt == "clap" and self.clap_gui_bin:
            return f"{shlex.quote(self.clap_gui_bin)} {shlex.quote(path_or_uri)}"
        if fmt == "vst3" and self.vst3_gui_bin:
            return f"{shlex.quote(self.vst3_gui_bin)} {shlex.quote(path_or_uri)}"
        return None

    def open_session(self, payload: Dict[str, Any]) -> Tuple[int, Dict[str, Any]]:
        try:
            client_id = validate_ident(payload.get("client_id") or "local-client", "client_id")
            plugin_id = validate_ident(payload.get("plugin_id") or "plugin", "plugin_id")
        except ValueError as exc:
            return 400, {"error": str(exc)}
        desk = str(payload.get("desk") or "master").strip().lower()
        if desk not in VALID_DESKS:
            return 400, {"error": "invalid_desk"}
        fmt = str(payload.get("format") or "lv2").strip().lower()
        if fmt not in VALID_FORMATS:
            return 400, {"error": "invalid_plugin_format"}
        title = str(payload.get("title") or plugin_id).strip()[:96]
        has_gui = bool(payload.get("has_gui", True))
        prefer_generic = bool(payload.get("prefer_generic", False))
        iem_path = bool(payload.get("iem_path", False))
        cpu_pct = float(payload.get("cpu_pct", 0.0) or 0.0)
        latency_ms = float(payload.get("latency_ms", 0.0) or 0.0)
        bridge_rec: Optional[BridgeRecord] = None
        bridge_id = payload.get("bridge_id")
        if fmt == "bridge" or bridge_id:
            if iem_path:
                return 403, {"error": "uncertified_bridge_forbidden_on_iem"}
            with self.lock:
                bridge_rec = self.bridges.get(str(bridge_id or ""))
            if bridge_rec is None:
                return 404, {"error": "bridge_not_found"}
            title = str(payload.get("title") or bridge_rec.title).strip()[:96]
            plugin_id = bridge_rec.plugin_id
            path_or_uri = bridge_rec.x11_window_id
            fmt = "bridge"
        else:
            try:
                path_or_uri = validate_plugin_path_or_uri(payload.get("path_or_uri") or plugin_id)
            except ValueError as exc:
                return 400, {"error": str(exc)}

        if payload.get("dual_engineer") is not None:
            self.dual_engineer = bool(payload.get("dual_engineer"))

        evicted_procs: List[subprocess.Popen[bytes]] = []
        evicted_xvs: List[Any] = []
        with self.lock:
            # Per-client cap = 1 (auto-close previous window for same client).
            for sid, existing in list(self.sessions.items()):
                if existing.client_id == client_id:
                    if existing.proc is not None:
                        evicted_procs.append(existing.proc)
                    if existing.xvfb_session is not None:
                        evicted_xvs.append(existing.xvfb_session)
                    del self.sessions[sid]
            active_running = [s for s in self.sessions.values() if s.state == "running"]
            if len(active_running) >= self._effective_max_global():
                for p in evicted_procs:
                    terminate_proc_group(p)
                return 429, {
                    "error": "max_windows_reached",
                    "max_windows_global": self._effective_max_global(),
                }

        for xv in evicted_xvs:
            xv.stop()
        for p in evicted_procs:
            terminate_proc_group(p)

        env = probe_environment(self.xpra_override, self.xpra_www)
        sid = uuid.uuid4().hex[:16]
        now_m = time.monotonic()
        now_w = time.time()
        uncertified = bridge_rec is not None
        badge = UNCERTIFIED_BADGE if uncertified else ""

        chosen = self.backend
        if chosen == "auto":
            if env["xpra_available"] and env["xpra_html5_available"]:
                chosen = "xpra"
            elif env["xvfb_live_available"]:
                chosen = "xvfb-live"
            else:
                chosen = "generic_params"

        if prefer_generic or not has_gui or chosen == "generic_params":
            reason = (
                "Operator selected Quick Params view."
                if prefer_generic
                else "Plugin exposes no native GUI; showing Quick Params."
                if not has_gui
                else "xpra backend not installed on host; showing Quick Params fallback."
            )
            sess = GuiSession(
                session_id=sid,
                client_id=client_id,
                desk=desk,
                plugin_id=plugin_id,
                title=title,
                plugin_format=fmt,
                path_or_uri=path_or_uri,
                backend="none",
                render_mode="generic_params",
                state="fallback",
                tcp_port=0,
                display_num=None,
                created_at=now_w,
                last_heartbeat=now_m,
                uncertified_external_bridge=uncertified,
                badge=badge,
                bridge_id=bridge_rec.bridge_id if bridge_rec else None,
                x11_window_id=bridge_rec.x11_window_id if bridge_rec else None,
                cpu_pct=cpu_pct,
                latency_ms=latency_ms,
                message=reason,
            )
            with self.lock:
                self.sessions[sid] = sess
            self.write_status(force=True)
            return 200, {"ok": True, "session": sess.to_dict(), "xpra_available": env["xpra_available"]}

        tcp_port = find_free_loopback_port()
        disp_num: Optional[int] = None
        args: List[str] = []

        if chosen == "xvfb-live":
            if not env["xvfb_live_available"] or XvfbLiveSession is None:
                return 503, {"error": "xvfb_live_unavailable", "render_mode": "generic_params"}
            disp_num = find_free_x11_display()
            if disp_num is None:
                return 503, {"error": "no_free_x11_display"}
            child_cmd = self._build_child_command(fmt, path_or_uri)
            if not child_cmd:
                return 200, {
                    "ok": True,
                    "xpra_available": env["xpra_available"],
                    "session": GuiSession(
                        session_id=sid, client_id=client_id, desk=desk, plugin_id=plugin_id,
                        title=title, plugin_format=fmt, path_or_uri=path_or_uri, backend="xvfb-live",
                        render_mode="generic_params", state="fallback", tcp_port=0, display_num=None,
                        created_at=now_w, last_heartbeat=now_m, uncertified_external_bridge=uncertified,
                        badge=badge, cpu_pct=cpu_pct, latency_ms=latency_ms,
                        message=f"No GUI host launcher configured for format '{fmt}'; showing Quick Params.",
                    ).to_dict(),
                }
            xv = XvfbLiveSession(disp_num, tcp_port, child_cmd, use_preview_jack=(fmt == "lv2"))
            try:
                xv.start(wait_timeout_s=5.0)
            except Exception as exc:
                xv.stop()
                self.gui_crash_count += 1
                self.write_status(force=True)
                return 502, {"error": f"xvfb_live_start_failed:{exc}", "render_mode": "generic_params"}
            sess = GuiSession(
                session_id=sid, client_id=client_id, desk=desk, plugin_id=plugin_id,
                title=title, plugin_format=fmt, path_or_uri=path_or_uri, backend="xvfb-live",
                render_mode="native_stream", state="running", tcp_port=tcp_port, display_num=disp_num,
                created_at=now_w, last_heartbeat=time.monotonic(), uncertified_external_bridge=uncertified,
                badge=badge, bridge_id=bridge_rec.bridge_id if bridge_rec else None,
                x11_window_id=bridge_rec.x11_window_id if bridge_rec else None,
                cpu_pct=cpu_pct, latency_ms=latency_ms, xvfb_session=xv, spawned_args=shlex.split(child_cmd),
            )
            with self.lock:
                self.sessions[sid] = sess
            self.write_status(force=True)
            return 200, {"ok": True, "session": sess.to_dict(), "xpra_available": env["xpra_available"], "xvfb_live_available": True}

        if chosen == "mock":
            args = [
                sys.executable,
                "-c",
                MOCK_SERVER_CODE,
                str(tcp_port),
                title,
                bridge_rec.x11_window_id if bridge_rec else f"mock:{plugin_id}",
            ]
        elif chosen == "xpra":
            if not env["xpra_available"]:
                return 503, {"error": "xpra_not_installed", "render_mode": "generic_params"}
            if bridge_rec is not None and bridge_rec.display:
                args = build_xpra_args(
                    env["xpra_bin"], 0, tcp_port, None, shadow_display=bridge_rec.display
                )
            else:
                disp_num = find_free_x11_display()
                if disp_num is None:
                    return 503, {"error": "no_free_x11_display"}
                child_cmd = self._build_child_command(fmt, path_or_uri)
                if not child_cmd:
                    return 200, {
                        "ok": True,
                        "xpra_available": env["xpra_available"],
                        "session": GuiSession(
                            session_id=sid,
                            client_id=client_id,
                            desk=desk,
                            plugin_id=plugin_id,
                            title=title,
                            plugin_format=fmt,
                            path_or_uri=path_or_uri,
                            backend="xpra",
                            render_mode="generic_params",
                            state="fallback",
                            tcp_port=0,
                            display_num=None,
                            created_at=now_w,
                            last_heartbeat=now_m,
                            uncertified_external_bridge=uncertified,
                            badge=badge,
                            cpu_pct=cpu_pct,
                            latency_ms=latency_ms,
                            message=f"No GUI host launcher configured for format '{fmt}'; showing Quick Params.",
                        ).to_dict(),
                    }
                args = build_xpra_args(env["xpra_bin"], disp_num, tcp_port, child_cmd)
        else:
            return 400, {"error": "invalid_backend"}

        try:
            proc = subprocess.Popen(
                args,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                stdin=subprocess.DEVNULL,
                preexec_fn=_child_preexec_core0,
            )
        except OSError as exc:
            return 500, {"error": f"spawn_failed:{exc}"}

        if not wait_tcp_ready("127.0.0.1", tcp_port, proc, timeout_s=3.0):
            terminate_proc_group(proc)
            self.gui_crash_count += 1
            self.write_status(force=True)
            return 502, {"error": "gui_backend_start_failed", "render_mode": "generic_params"}

        sess = GuiSession(
            session_id=sid,
            client_id=client_id,
            desk=desk,
            plugin_id=plugin_id,
            title=title,
            plugin_format=fmt,
            path_or_uri=path_or_uri,
            backend=chosen,
            render_mode="native_stream",
            state="running",
            tcp_port=tcp_port,
            display_num=disp_num,
            created_at=now_w,
            last_heartbeat=time.monotonic(),
            uncertified_external_bridge=uncertified,
            badge=badge,
            bridge_id=bridge_rec.bridge_id if bridge_rec else None,
            x11_window_id=bridge_rec.x11_window_id if bridge_rec else None,
            cpu_pct=cpu_pct,
            latency_ms=latency_ms,
            proc=proc,
            spawned_args=args,
        )
        with self.lock:
            self.sessions[sid] = sess
        self.write_status(force=True)
        return 200, {"ok": True, "session": sess.to_dict(), "xpra_available": env["xpra_available"]}

    def get_session(self, sid: str) -> Optional[GuiSession]:
        with self.lock:
            return self.sessions.get(sid)

    def heartbeat(self, sid: str) -> Tuple[int, Dict[str, Any]]:
        with self.lock:
            s = self.sessions.get(sid)
            if s is None:
                return 404, {"error": "session_not_found"}
            s.last_heartbeat = time.monotonic()
            data = s.to_dict()
        self.write_status(force=False)
        return 200, {"ok": True, "session": data}

    def close_session(self, sid: str) -> Tuple[int, Dict[str, Any]]:
        proc: Optional[subprocess.Popen[bytes]] = None
        xv: Any = None
        with self.lock:
            s = self.sessions.pop(sid, None)
            if s is None:
                return 404, {"error": "session_not_found"}
            proc = s.proc
            xv = s.xvfb_session
        if xv is not None:
            xv.stop()
        terminate_proc_group(proc)
        self.write_status(force=True)
        return 200, {"ok": True, "session_id": sid, "closed": True}


class ThreadingHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def make_handler(mgr: PluginGuiManager):
    class Handler(http.server.BaseHTTPRequestHandler):
        def _send_json(self, code: int, obj: Dict[str, Any]) -> None:
            raw = (json.dumps(obj) + "\n").encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def _read_json(self) -> Dict[str, Any]:
            length = int(self.headers.get("Content-Length", "0") or "0")
            if length < 0 or length > MAX_HTTP_BODY:
                raise ValueError("body_too_large")
            if length == 0:
                return {}
            data = json.loads(self.rfile.read(length).decode("utf-8"))
            if not isinstance(data, dict):
                raise ValueError("expected_json_object")
            return data

        def _proxy_session_http(self, sid: str, subpath: str) -> None:
            s = mgr.get_session(sid)
            if s is None:
                self._send_json(404, {"error": "session_not_found"})
                return
            if s.state != "running" or s.tcp_port <= 0:
                self._send_json(409, {"error": "session_not_streaming", "state": s.state})
                return
            clean = urllib.parse.unquote(subpath).lstrip("/")
            if ".." in clean.split("/") or "\x00" in clean:
                self._send_json(400, {"error": "invalid_path"})
                return
            mgr.heartbeat(sid)
            target = f"http://127.0.0.1:{s.tcp_port}/{clean}"
            req_u = urllib.request.Request(target)
            inm = self.headers.get("If-None-Match")
            if inm:
                req_u.add_header("If-None-Match", inm)
            try:
                with urllib.request.urlopen(req_u, timeout=2.5) as resp:
                    body = resp.read(MAX_PROXY_BYTES + 1)
                    if len(body) > MAX_PROXY_BYTES:
                        self._send_json(502, {"error": "upstream_too_large"})
                        return
                    ctype = resp.headers.get("Content-Type", "application/octet-stream")
                    etag = resp.headers.get("ETag")
                    self.send_response(resp.status)
                    self.send_header("Content-Type", ctype)
                    self.send_header("Cache-Control", "no-store")
                    if etag:
                        self.send_header("ETag", etag)
                    for hdr in ("X-OLMS-W", "X-OLMS-H"):
                        val = resp.headers.get(hdr)
                        if val:
                            self.send_header(hdr, val)
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
            except urllib.error.HTTPError as exc:
                if exc.code == 304:
                    self.send_response(304)
                    etag = exc.headers.get("ETag") if exc.headers else None
                    if etag:
                        self.send_header("ETag", etag)
                    self.end_headers()
                    return
                self._send_json(exc.code, {"error": "upstream_http_error"})
            except OSError:
                self._send_json(502, {"error": "upstream_unreachable"})

        def do_GET(self) -> None:
            parsed = urllib.parse.urlsplit(self.path)
            path = parsed.path
            if path == "/health":
                self._send_json(200, {"ok": True, "service": "olms-plugin-gui"})
                return
            if path == "/status":
                self._send_json(200, mgr.status_snapshot())
                return
            if path == "/probe":
                self._send_json(200, probe_environment(mgr.xpra_override, mgr.xpra_www))
                return
            if path == "/bridge-spec":
                self._send_json(200, build_bridge_spec())
                return
            if path == "/bridges":
                with mgr.lock:
                    items = [b.to_dict() for b in mgr.bridges.values()]
                self._send_json(200, {"ok": True, "bridges": items})
                return
            m_proxy = re.match(r"^/sessions/([A-Za-z0-9._:-]{1,64})/http/(.*)$", path)
            if m_proxy:
                self._proxy_session_http(m_proxy.group(1), m_proxy.group(2))
                return
            m_sess = re.match(r"^/sessions/([A-Za-z0-9._:-]{1,64})$", path)
            if m_sess:
                s = mgr.get_session(m_sess.group(1))
                if s is None:
                    self._send_json(404, {"error": "session_not_found"})
                else:
                    self._send_json(200, {"ok": True, "session": s.to_dict()})
                return
            self._send_json(404, {"error": "not_found"})

        def do_POST(self) -> None:
            path = urllib.parse.urlsplit(self.path).path
            try:
                body = self._read_json()
            except ValueError as exc:
                self._send_json(400, {"error": str(exc)})
                return
            if path == "/sessions/open":
                code, res = mgr.open_session(body)
                self._send_json(code, res)
                return
            m_hb = re.match(r"^/sessions/([A-Za-z0-9._:-]{1,64})/heartbeat$", path)
            if m_hb:
                code, res = mgr.heartbeat(m_hb.group(1))
                self._send_json(code, res)
                return
            m_inp = re.match(r"^/sessions/([A-Za-z0-9._:-]{1,64})/input$", path)
            if m_inp:
                sid = m_inp.group(1)
                s = mgr.get_session(sid)
                if s is None:
                    self._send_json(404, {"error": "session_not_found"})
                    return
                if s.state != "running" or s.tcp_port <= 0:
                    self._send_json(409, {"error": "session_not_streaming"})
                    return
                mgr.heartbeat(sid)
                req_i = urllib.request.Request(
                    f"http://127.0.0.1:{s.tcp_port}/input",
                    data=json.dumps(body).encode("utf-8"),
                    method="POST",
                )
                req_i.add_header("Content-Type", "application/json")
                try:
                    with urllib.request.urlopen(req_i, timeout=2.0) as resp:
                        self._send_json(resp.status, json.loads(resp.read().decode("utf-8") or "{}"))
                except OSError:
                    self._send_json(502, {"error": "upstream_unreachable"})
                return
            if path == "/bridge/register":
                code, res = mgr.register_bridge(body)
                self._send_json(code, res)
                return
            self._send_json(404, {"error": "not_found"})

        def do_DELETE(self) -> None:
            path = urllib.parse.urlsplit(self.path).path
            m_sess = re.match(r"^/sessions/([A-Za-z0-9._:-]{1,64})$", path)
            if m_sess:
                code, res = mgr.close_session(m_sess.group(1))
                self._send_json(code, res)
                return
            m_br = re.match(r"^/bridge/([A-Za-z0-9._:-]{1,64})$", path)
            if m_br:
                code, res = mgr.unregister_bridge(m_br.group(1))
                self._send_json(code, res)
                return
            self._send_json(404, {"error": "not_found"})

        def log_message(self, fmt: str, *args: Any) -> None:
            return

    return Handler


def cmd_serve(args: argparse.Namespace) -> int:
    pin_current_process_to_core0(apply_nice=True)
    idle_s = clamp_idle_timeout(args.idle_timeout_s, args.allow_short_idle_for_test)
    mgr = PluginGuiManager(
        backend=args.backend,
        status_file=Path(args.status_file),
        idle_timeout_s=idle_s,
        max_global=args.max_global,
        xpra_bin=args.xpra_bin,
        xpra_www=args.xpra_www,
        dual_engineer=bool(args.dual_engineer),
        clap_gui_bin=args.clap_gui_bin,
        vst3_gui_bin=args.vst3_gui_bin,
    )
    httpd = ThreadingHTTPServer((args.bind, args.port), make_handler(mgr))

    def _handle_sig(_signum: int, _frame: Any) -> None:
        threading.Thread(target=httpd.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, _handle_sig)
    signal.signal(signal.SIGINT, _handle_sig)
    print(
        f"[olms-plugin-gui] listening on http://{args.bind}:{args.port} "
        f"(backend={args.backend}, idle={idle_s}s, max_global={args.max_global})",
        flush=True,
    )
    try:
        httpd.serve_forever(poll_interval=0.2)
    finally:
        mgr.stop()
        httpd.server_close()
    return 0


def cmd_status(args: argparse.Namespace) -> int:
    p = Path(args.status_file)
    if p.is_file():
        data = json.loads(p.read_text(encoding="utf-8"))
    else:
        data = {
            "ok": True,
            "running": False,
            "adr": "ADR-017",
            "message": "olms-plugin-gui daemon is idle/stopped (0 boot & idle cost).",
            "probe": probe_environment(args.xpra_bin),
        }
    if args.json:
        print(json.dumps(data, indent=2))
    else:
        probe = data.get("probe", {})
        print(f"OLMS Plugin GUI (ADR-017): sessions={data.get('session_count', 0)}, crashes={data.get('gui_crash_count', 0)}")
        print(f"  xpra={probe.get('xpra_available')}  Xvfb={probe.get('xvfb_available')}  jalv={probe.get('jalv_available')}")
        print(f"  Core affinity={probe.get('core_affinity')}")
    return 0


def cmd_probe(args: argparse.Namespace) -> int:
    data = probe_environment(args.xpra_bin, args.xpra_www)
    if args.json:
        print(json.dumps(data, indent=2))
    else:
        print(f"xpra_available={data['xpra_available']} ({data['xpra_bin'] or 'missing'})")
        print(f"xvfb_available={data['xvfb_available']} ({data['xvfb_bin'] or 'missing'})")
        print(f"jalv_available={data['jalv_available']} ({data['jalv_bin'] or 'missing'})")
        print(f"core_affinity={data['core_affinity']}")
    return 0


def cmd_bridge_spec(args: argparse.Namespace) -> int:
    data = build_bridge_spec()
    if args.json:
        print(json.dumps(data, indent=2))
    else:
        print(f"Contract: {data['contract']} v{data['version']} ({data['adr']})")
        print(f"Endpoints: {data['endpoints']}")
        print(f"Mandatory badge: {data['mandatory_badge']}")
        print(f"Wine bundled: {data['wine_bundled']}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="OLMS Core 0 on-demand plugin GUI daemon (ADR-017)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_serve = sub.add_parser("serve")
    p_serve.add_argument("--bind", default="127.0.0.1")
    p_serve.add_argument("--port", type=int, default=8094)
    p_serve.add_argument("--backend", choices=VALID_BACKENDS, default="auto")
    p_serve.add_argument("--idle-timeout-s", type=float, default=20.0)
    p_serve.add_argument("--allow-short-idle-for-test", action="store_true")
    p_serve.add_argument("--max-global", type=int, default=2)
    p_serve.add_argument("--dual-engineer", type=int, default=1)
    p_serve.add_argument("--status-file", default="/run/olms/plugin-gui.json")
    p_serve.add_argument("--xpra-bin", default="")
    p_serve.add_argument("--xpra-www", default="")
    p_serve.add_argument("--clap-gui-bin", default="")
    p_serve.add_argument("--vst3-gui-bin", default="")

    p_status = sub.add_parser("status")
    p_status.add_argument("--status-file", default="/run/olms/plugin-gui.json")
    p_status.add_argument("--xpra-bin", default="")
    p_status.add_argument("--json", action="store_true")

    p_probe = sub.add_parser("probe")
    p_probe.add_argument("--xpra-bin", default="")
    p_probe.add_argument("--xpra-www", default="")
    p_probe.add_argument("--json", action="store_true")

    p_bs = sub.add_parser("bridge-spec")
    p_bs.add_argument("--json", action="store_true")

    args = ap.parse_args()
    if args.cmd == "serve":
        return cmd_serve(args)
    if args.cmd == "status":
        return cmd_status(args)
    if args.cmd == "probe":
        return cmd_probe(args)
    if args.cmd == "bridge-spec":
        return cmd_bridge_spec(args)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

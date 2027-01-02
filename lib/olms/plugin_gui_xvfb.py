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

"""Zero-extra-package interactive single-window Xvfb live streamer (ADR-017).

Used automatically when Arch's `xpra` package lacks the optional `xpra-html5`
static web bundle (`index.html`). Runs strictly on Core 0 (nice +5) and uses
an isolated non-RT dummy JACK server (`olms-gui-preview`) for LV2 previews so
the live production `olms` JACK graph is never touched (0 X-runs).
"""

from __future__ import annotations

import ctypes
import ctypes.util
import hashlib
import http.server
import io
import json
import os
import shlex
import shutil
import signal
import socketserver
import subprocess
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SCREEN_W = 1280
SCREEN_H = 900
Z_PIXMAP = 2
ALL_PLANES = 0xFFFFFFFFFFFFFFFF
IS_VIEWABLE = 2
PREVIEW_JACK_NAME = "olms-gui-preview"


class _XWindowAttributes(ctypes.Structure):
    _fields_ = [
        ("x", ctypes.c_int),
        ("y", ctypes.c_int),
        ("width", ctypes.c_int),
        ("height", ctypes.c_int),
        ("border_width", ctypes.c_int),
        ("depth", ctypes.c_int),
        ("visual", ctypes.c_void_p),
        ("root", ctypes.c_ulong),
        ("c_class", ctypes.c_int),
        ("bit_gravity", ctypes.c_int),
        ("win_gravity", ctypes.c_int),
        ("backing_store", ctypes.c_int),
        ("backing_planes", ctypes.c_ulong),
        ("backing_pixel", ctypes.c_ulong),
        ("save_under", ctypes.c_int),
        ("colormap", ctypes.c_ulong),
        ("map_installed", ctypes.c_int),
        ("map_state", ctypes.c_int),
        ("all_event_masks", ctypes.c_long),
        ("your_event_mask", ctypes.c_long),
        ("do_not_propagate_mask", ctypes.c_long),
        ("override_redirect", ctypes.c_int),
        ("screen", ctypes.c_void_p),
    ]


class _XImage(ctypes.Structure):
    _fields_ = [
        ("width", ctypes.c_int),
        ("height", ctypes.c_int),
        ("xoffset", ctypes.c_int),
        ("format", ctypes.c_int),
        ("data", ctypes.c_void_p),
        ("byte_order", ctypes.c_int),
        ("bitmap_unit", ctypes.c_int),
        ("bitmap_bit_order", ctypes.c_int),
        ("bitmap_pad", ctypes.c_int),
        ("depth", ctypes.c_int),
        ("bytes_per_line", ctypes.c_int),
        ("bits_per_pixel", ctypes.c_int),
        ("red_mask", ctypes.c_ulong),
        ("green_mask", ctypes.c_ulong),
        ("blue_mask", ctypes.c_ulong),
        ("obdata", ctypes.c_void_p),
    ]


def is_xvfb_live_available() -> bool:
    if not shutil.which("Xvfb"):
        return False
    try:
        import PIL.Image  # noqa: F401
        x11_name = ctypes.util.find_library("X11") or "libX11.so.6"
        xtst_name = ctypes.util.find_library("Xtst") or "libXtst.so.6"
        ctypes.CDLL(x11_name)
        ctypes.CDLL(xtst_name)
        return True
    except Exception:
        return False


def _core0_preexec() -> None:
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


def _kill_group(proc: Optional[subprocess.Popen[bytes]], timeout_s: float = 1.2) -> None:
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
        pass
    try:
        proc.wait(timeout=0.5)
    except subprocess.TimeoutExpired:
        pass


class _PreviewJackManager:
    """Ref-counted non-RT dummy JACK server strictly on Core 0 for LV2 GUI previews."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._refs = 0
        self._proc: Optional[subprocess.Popen[bytes]] = None

    def acquire(self) -> Optional[str]:
        jackd = shutil.which("jackd")
        if not jackd:
            return None
        with self._lock:
            if self._proc is None or self._proc.poll() is not None:
                env = os.environ.copy()
                env["JACK_NO_AUDIO_RESERVATION"] = "1"
                env["JACK_DEFAULT_SERVER"] = PREVIEW_JACK_NAME
                self._proc = subprocess.Popen(
                    [
                        jackd,
                        "--no-realtime",
                        "-n",
                        PREVIEW_JACK_NAME,
                        "-d",
                        "dummy",
                        "-r",
                        "48000",
                        "-p",
                        "256",
                    ],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    stdin=subprocess.DEVNULL,
                    env=env,
                    preexec_fn=_core0_preexec,
                )
                time.sleep(0.45)
            self._refs += 1
            return PREVIEW_JACK_NAME

    def release(self) -> None:
        with self._lock:
            if self._refs > 0:
                self._refs -= 1
            if self._refs == 0 and self._proc is not None:
                p = self._proc
                self._proc = None
                _kill_group(p)


_PREVIEW_JACK = _PreviewJackManager()

_KEY_MAP = {
    "Enter": "Return",
    "Escape": "Escape",
    "Backspace": "BackSpace",
    "Tab": "Tab",
    "Delete": "Delete",
    "ArrowLeft": "Left",
    "ArrowRight": "Right",
    "ArrowUp": "Up",
    "ArrowDown": "Down",
    "Home": "Home",
    "End": "End",
    " ": "space",
}


class _X11Capture:
    def __init__(self, display_str: str) -> None:
        self.display_str = display_str
        x11_name = ctypes.util.find_library("X11") or "libX11.so.6"
        xtst_name = ctypes.util.find_library("Xtst") or "libXtst.so.6"
        self.x11 = ctypes.CDLL(x11_name)
        self.xtst = ctypes.CDLL(xtst_name)
        self._bind_types()
        self.lock = threading.Lock()
        self.dpy = self.x11.XOpenDisplay(display_str.encode("ascii"))
        if not self.dpy:
            raise RuntimeError(f"XOpenDisplay({display_str}) failed")
        self.root = self.x11.XDefaultRootWindow(self.dpy)
        self.bbox: Tuple[int, int, int, int] = (0, 0, SCREEN_W, SCREEN_H)

    def _bind_types(self) -> None:
        x11 = self.x11
        x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
        x11.XOpenDisplay.restype = ctypes.c_void_p
        x11.XCloseDisplay.argtypes = [ctypes.c_void_p]
        x11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
        x11.XDefaultRootWindow.restype = ctypes.c_ulong
        x11.XQueryTree.argtypes = [
            ctypes.c_void_p,
            ctypes.c_ulong,
            ctypes.POINTER(ctypes.c_ulong),
            ctypes.POINTER(ctypes.c_ulong),
            ctypes.POINTER(ctypes.POINTER(ctypes.c_ulong)),
            ctypes.POINTER(ctypes.c_uint),
        ]
        x11.XQueryTree.restype = ctypes.c_int
        x11.XFree.argtypes = [ctypes.c_void_p]
        x11.XGetWindowAttributes.argtypes = [
            ctypes.c_void_p,
            ctypes.c_ulong,
            ctypes.POINTER(_XWindowAttributes),
        ]
        x11.XGetWindowAttributes.restype = ctypes.c_int
        x11.XGetImage.argtypes = [
            ctypes.c_void_p,
            ctypes.c_ulong,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_uint,
            ctypes.c_uint,
            ctypes.c_ulong,
            ctypes.c_int,
        ]
        x11.XGetImage.restype = ctypes.POINTER(_XImage)
        x11.XDestroyImage.argtypes = [ctypes.POINTER(_XImage)]
        x11.XFlush.argtypes = [ctypes.c_void_p]
        x11.XStringToKeysym.argtypes = [ctypes.c_char_p]
        x11.XStringToKeysym.restype = ctypes.c_ulong
        x11.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        x11.XKeysymToKeycode.restype = ctypes.c_ubyte
        self.xtst.XTestFakeMotionEvent.argtypes = [
            ctypes.c_void_p,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_ulong,
        ]
        self.xtst.XTestFakeButtonEvent.argtypes = [
            ctypes.c_void_p,
            ctypes.c_uint,
            ctypes.c_int,
            ctypes.c_ulong,
        ]
        self.xtst.XTestFakeKeyEvent.argtypes = [
            ctypes.c_void_p,
            ctypes.c_uint,
            ctypes.c_int,
            ctypes.c_ulong,
        ]

    def close(self) -> None:
        with self.lock:
            if self.dpy:
                try:
                    self.x11.XCloseDisplay(self.dpy)
                except Exception:
                    pass
                self.dpy = None

    def _compute_bbox_locked(self) -> Tuple[int, int, int, int]:
        root_ret = ctypes.c_ulong()
        parent_ret = ctypes.c_ulong()
        children = ctypes.POINTER(ctypes.c_ulong)()
        nchildren = ctypes.c_uint(0)
        ok = self.x11.XQueryTree(
            self.dpy,
            self.root,
            ctypes.byref(root_ret),
            ctypes.byref(parent_ret),
            ctypes.byref(children),
            ctypes.byref(nchildren),
        )
        if not ok or nchildren.value == 0:
            return self.bbox
        min_x, min_y = SCREEN_W, SCREEN_H
        max_x, max_y = 0, 0
        found = False
        try:
            for i in range(nchildren.value):
                win = children[i]
                attrs = _XWindowAttributes()
                if not self.x11.XGetWindowAttributes(self.dpy, win, ctypes.byref(attrs)):
                    continue
                if attrs.map_state != IS_VIEWABLE or attrs.width < 10 or attrs.height < 10:
                    continue
                x0 = max(0, attrs.x)
                y0 = max(0, attrs.y)
                x1 = min(SCREEN_W, attrs.x + attrs.width)
                y1 = min(SCREEN_H, attrs.y + attrs.height)
                if x1 > x0 and y1 > y0:
                    found = True
                    min_x = min(min_x, x0)
                    min_y = min(min_y, y0)
                    max_x = max(max_x, x1)
                    max_y = max(max_y, y1)
        finally:
            if children:
                self.x11.XFree(children)
        if found:
            self.bbox = (min_x, min_y, max_x - min_x, max_y - min_y)
        return self.bbox

    def capture_jpeg(self, quality: int = 82) -> Tuple[bytes, str, int, int]:
        from PIL import Image

        with self.lock:
            if not self.dpy:
                raise RuntimeError("display_closed")
            bx, by, bw, bh = self._compute_bbox_locked()
            img_ptr = self.x11.XGetImage(
                self.dpy, self.root, bx, by, bw, bh, ALL_PLANES, Z_PIXMAP
            )
            if not img_ptr:
                raise RuntimeError("XGetImage failed")
            try:
                img = img_ptr.contents
                nbytes = img.bytes_per_line * img.height
                raw = ctypes.string_at(img.data, nbytes)
                pil = Image.frombuffer(
                    "RGB",
                    (img.width, img.height),
                    raw,
                    "raw",
                    "BGRX",
                    img.bytes_per_line,
                    1,
                ).copy()
                w, h = img.width, img.height
            finally:
                self.x11.XDestroyImage(img_ptr)
        etag = hashlib.blake2b(pil.tobytes()[::64] + f"{w}x{h}".encode(), digest_size=8).hexdigest()
        buf = io.BytesIO()
        pil.save(buf, format="JPEG", quality=quality)
        return buf.getvalue(), etag, w, h

    def inject_input(self, ev: Dict[str, Any]) -> None:
        kind = str(ev.get("type", "")).lower()
        with self.lock:
            if not self.dpy:
                return
            bx, by, bw, bh = self.bbox
            if kind in ("move", "down", "up", "wheel"):
                rx = max(0, min(bw - 1, int(float(ev.get("x", 0)))))
                ry = max(0, min(bh - 1, int(float(ev.get("y", 0)))))
                self.xtst.XTestFakeMotionEvent(self.dpy, -1, bx + rx, by + ry, 0)
            if kind == "down":
                btn = max(1, min(3, int(ev.get("button", 1))))
                self.xtst.XTestFakeButtonEvent(self.dpy, btn, 1, 0)
            elif kind == "up":
                btn = max(1, min(3, int(ev.get("button", 1))))
                self.xtst.XTestFakeButtonEvent(self.dpy, btn, 0, 0)
            elif kind == "wheel":
                dy = float(ev.get("dy", 0))
                if dy != 0:
                    btn = 5 if dy > 0 else 4
                    self.xtst.XTestFakeButtonEvent(self.dpy, btn, 1, 0)
                    self.xtst.XTestFakeButtonEvent(self.dpy, btn, 0, 0)
            elif kind in ("keydown", "keyup"):
                key = str(ev.get("key", ""))
                sym_name = _KEY_MAP.get(key, key if len(key) == 1 else "")
                if sym_name:
                    ks = self.x11.XStringToKeysym(sym_name.encode("ascii", errors="ignore"))
                    if ks:
                        kc = self.x11.XKeysymToKeycode(self.dpy, ks)
                        if kc:
                            self.xtst.XTestFakeKeyEvent(self.dpy, kc, 1 if kind == "keydown" else 0, 0)
            self.x11.XFlush(self.dpy)


VIEWER_HTML = r"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<style>
  html,body{margin:0;padding:0;width:100%;height:100%;background:#0a0c0f;overflow:hidden;
    display:flex;align-items:center;justify-content:center;user-select:none;touch-action:none;}
  canvas{max-width:100%;max-height:100%;object-fit:contain;cursor:default;background:#111;}
  #msg{position:fixed;bottom:8px;left:50%;transform:translateX(-50%);
    font:12px/1.2 ui-monospace,monospace;color:#cbd5e1;background:rgba(15,23,42,.78);
    padding:4px 10px;border-radius:999px;pointer-events:none;opacity:.85;}
</style>
</head>
<body>
<canvas id="c" width="640" height="480" tabindex="0"></canvas>
<div id="msg">connecting...</div>
<script>
(function(){
  const q = new URLSearchParams(location.search);
  const token = q.get("token") || "";
  const m = location.pathname.match(/\/sessions\/([^/]+)\/http\//);
  const sid = q.get("sid") || (m ? m[1] : "");
  const frameUrl = "frame.jpg" + (token ? "?token=" + encodeURIComponent(token) : "");
  const inputUrl = m
    ? location.pathname.replace(/\/http\/.*$/, "/input") + (token ? "?token=" + encodeURIComponent(token) : "")
    : "/input";
  const cv = document.getElementById("c");
  const ctx = cv.getContext("2d");
  const msg = document.getElementById("msg");
  let etag = "", fine = false, active = false, lastX = 0, lastY = 0, fastUntil = 0;

  window.addEventListener("message", (e) => {
    if (e.data && e.data.type === "olms-fine") fine = !!e.data.enabled;
  });

  function toCoords(e) {
    const r = cv.getBoundingClientRect();
    const scaleX = cv.width / r.width, scaleY = cv.height / r.height;
    return {
      x: Math.max(0, Math.min(cv.width - 1, (e.clientX - r.left) * scaleX)),
      y: Math.max(0, Math.min(cv.height - 1, (e.clientY - r.top) * scaleY))
    };
  }

  async function send(ev) {
    fastUntil = Date.now() + 900;
    try {
      await fetch(inputUrl, {
        method: "POST",
        headers: Object.assign({"Content-Type": "application/json"}, token ? {"Authorization": "Bearer " + token} : {}),
        body: JSON.stringify(ev)
      });
    } catch (_e) {}
  }

  cv.addEventListener("pointerdown", (e) => {
    cv.setPointerCapture(e.pointerId);
    cv.focus();
    const p = toCoords(e);
    active = true; lastX = p.x; lastY = p.y;
    const btn = e.button === 2 ? 3 : (e.button === 1 ? 2 : 1);
    send({type: "down", x: p.x, y: p.y, button: btn});
    e.preventDefault();
  });
  cv.addEventListener("pointermove", (e) => {
    const p = toCoords(e);
    if (active && fine) {
      const nx = lastX + (p.x - lastX) * 0.25;
      const ny = lastY + (p.y - lastY) * 0.25;
      lastX = nx; lastY = ny;
      send({type: "move", x: nx, y: ny});
    } else if (active) {
      lastX = p.x; lastY = p.y;
      send({type: "move", x: p.x, y: p.y});
    }
  });
  cv.addEventListener("pointerup", (e) => {
    const p = toCoords(e);
    active = false;
    const btn = e.button === 2 ? 3 : (e.button === 1 ? 2 : 1);
    send({type: "up", x: fine ? lastX : p.x, y: fine ? lastY : p.y, button: btn});
  });
  cv.addEventListener("contextmenu", (e) => e.preventDefault());
  cv.addEventListener("wheel", (e) => {
    const p = toCoords(e);
    send({type: "wheel", x: p.x, y: p.y, dy: e.deltaY});
    e.preventDefault();
  }, {passive: false});
  cv.addEventListener("keydown", (e) => send({type: "keydown", key: e.key}));
  cv.addEventListener("keyup", (e) => send({type: "keyup", key: e.key}));

  async function loop() {
    while (true) {
      try {
        const hdrs = etag ? {"If-None-Match": etag} : {};
        const r = await fetch(frameUrl, {headers: hdrs, cache: "no-store"});
        if (r.status === 200) {
          etag = r.headers.get("ETag") || "";
          const blob = await r.blob();
          const bmp = await createImageBitmap(blob);
          if (cv.width !== bmp.width || cv.height !== bmp.height) {
            cv.width = bmp.width; cv.height = bmp.height;
          }
          ctx.drawImage(bmp, 0, 0);
          bmp.close();
          msg.textContent = bmp.width + "×" + bmp.height + " · live" + (fine ? " · FINE" : "");
        }
      } catch (_e) {
        msg.textContent = "reconnecting...";
      }
      const delay = Date.now() < fastUntil ? 55 : 280;
      await new Promise((res) => setTimeout(res, delay));
    }
  }
  loop();
})();
</script>
</body>
</html>
"""


class _ReuseServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class XvfbLiveSession:
    """Self-contained Core 0 Xvfb + live JPEG/input HTTP server for one plugin window."""

    def __init__(
        self,
        display_num: int,
        tcp_port: int,
        child_cmd: str,
        use_preview_jack: bool,
    ) -> None:
        self.display_num = display_num
        self.display_str = f":{display_num}"
        self.tcp_port = tcp_port
        self.child_cmd = child_cmd
        self.use_preview_jack = use_preview_jack
        self.xvfb_proc: Optional[subprocess.Popen[bytes]] = None
        self.plugin_proc: Optional[subprocess.Popen[bytes]] = None
        self.cap: Optional[_X11Capture] = None
        self.httpd: Optional[_ReuseServer] = None
        self.thread: Optional[threading.Thread] = None
        self._jack_acquired = False
        self._last_frame: Tuple[bytes, str, int, int] = (b"", "", 0, 0)
        self._frame_lock = threading.Lock()
        self._last_cap_ts = 0.0
        self._stop_flag = False

    def start(self, wait_timeout_s: float = 4.0) -> None:
        xvfb = shutil.which("Xvfb")
        if not xvfb:
            raise RuntimeError("xvfb_missing")
        self.xvfb_proc = subprocess.Popen(
            [
                xvfb,
                self.display_str,
                "-screen",
                "0",
                f"{SCREEN_W}x{SCREEN_H}x24",
                "-nolisten",
                "tcp",
                "-ac",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            stdin=subprocess.DEVNULL,
            preexec_fn=_core0_preexec,
        )
        sock_path = Path(f"/tmp/.X11-unix/X{self.display_num}")
        deadline = time.monotonic() + 3.0
        while not sock_path.exists() and time.monotonic() < deadline:
            if self.xvfb_proc.poll() is not None:
                raise RuntimeError("xvfb_exited_early")
            time.sleep(0.05)
        if not sock_path.exists():
            raise RuntimeError("xvfb_socket_timeout")

        env = os.environ.copy()
        env["DISPLAY"] = self.display_str
        env["GDK_BACKEND"] = "x11"
        env["QT_QPA_PLATFORM"] = "xcb"
        env["LIBGL_ALWAYS_SOFTWARE"] = "1"
        if self.use_preview_jack:
            srv_name = _PREVIEW_JACK.acquire()
            if srv_name:
                self._jack_acquired = True
                env["JACK_DEFAULT_SERVER"] = srv_name
                env["JACK_NO_START_SERVER"] = "1"

        self.plugin_proc = subprocess.Popen(
            shlex.split(self.child_cmd),
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            stdin=subprocess.DEVNULL,
            env=env,
            preexec_fn=_core0_preexec,
        )
        self.cap = _X11Capture(self.display_str)

        # Wait briefly for plugin window to map so first frame is ready.
        map_deadline = time.monotonic() + wait_timeout_s
        while time.monotonic() < map_deadline:
            if self.plugin_proc.poll() is not None:
                raise RuntimeError("plugin_gui_exited_early")
            try:
                jpg, etag, w, h = self.cap.capture_jpeg()
                if w >= 80 and h >= 60 and len(jpg) > 800:
                    with self._frame_lock:
                        self._last_frame = (jpg, etag, w, h)
                        self._last_cap_ts = time.monotonic()
                    break
            except Exception:
                pass
            time.sleep(0.15)

        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                path = self.path.split("?", 1)[0]
                if path in ("/", "/index.html"):
                    raw = VIEWER_HTML.encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "text/html; charset=utf-8")
                    self.send_header("Cache-Control", "no-store")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                    return
                if path == "/health":
                    raw = b'{"ok":true,"backend":"xvfb-live"}'
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                    return
                if path == "/frame.jpg":
                    try:
                        jpg, etag, w, h = parent.get_frame()
                    except Exception:
                        self.send_response(503)
                        self.end_headers()
                        return
                    inm = self.headers.get("If-None-Match", "").strip('" ')
                    if inm and inm == etag:
                        self.send_response(304)
                        self.send_header("ETag", f'"{etag}"')
                        self.end_headers()
                        return
                    self.send_response(200)
                    self.send_header("Content-Type", "image/jpeg")
                    self.send_header("Cache-Control", "no-store")
                    self.send_header("ETag", f'"{etag}"')
                    self.send_header("X-OLMS-W", str(w))
                    self.send_header("X-OLMS-H", str(h))
                    self.send_header("Content-Length", str(len(jpg)))
                    self.end_headers()
                    self.wfile.write(jpg)
                    return
                self.send_response(404)
                self.end_headers()

            def do_POST(self) -> None:
                path = self.path.split("?", 1)[0]
                if path != "/input":
                    self.send_response(404)
                    self.end_headers()
                    return
                length = int(self.headers.get("Content-Length", "0") or "0")
                if length <= 0 or length > 8192:
                    self.send_response(400)
                    self.end_headers()
                    return
                try:
                    ev = json.loads(self.rfile.read(length).decode("utf-8"))
                    if parent.cap is not None:
                        parent.cap.inject_input(ev)
                    raw = b'{"ok":true}'
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                except Exception:
                    self.send_response(400)
                    self.end_headers()

            def log_message(self, fmt: str, *args: Any) -> None:
                return

        self.httpd = _ReuseServer(("127.0.0.1", self.tcp_port), Handler)
        self.thread = threading.Thread(
            target=self.httpd.serve_forever, kwargs={"poll_interval": 0.15}, daemon=True
        )
        self.thread.start()

    def get_frame(self) -> Tuple[bytes, str, int, int]:
        now = time.monotonic()
        with self._frame_lock:
            if self._last_frame[0] and (now - self._last_cap_ts) < 0.04:
                return self._last_frame
        if self.cap is None:
            raise RuntimeError("capture_closed")
        jpg, etag, w, h = self.cap.capture_jpeg()
        with self._frame_lock:
            self._last_frame = (jpg, etag, w, h)
            self._last_cap_ts = time.monotonic()
        return jpg, etag, w, h

    def is_alive(self) -> bool:
        return (
            not self._stop_flag
            and self.plugin_proc is not None
            and self.plugin_proc.poll() is None
            and self.xvfb_proc is not None
            and self.xvfb_proc.poll() is None
        )

    def pids(self) -> Dict[str, Optional[int]]:
        return {
            "plugin_pid": self.plugin_proc.pid if self.plugin_proc else None,
            "xvfb_pid": self.xvfb_proc.pid if self.xvfb_proc else None,
        }

    def stop(self) -> None:
        self._stop_flag = True
        if self.httpd is not None:
            try:
                self.httpd.shutdown()
                self.httpd.server_close()
            except Exception:
                pass
            self.httpd = None
        if self.cap is not None:
            self.cap.close()
            self.cap = None
        _kill_group(self.plugin_proc)
        self.plugin_proc = None
        _kill_group(self.xvfb_proc)
        self.xvfb_proc = None
        if self._jack_acquired:
            self._jack_acquired = False
            _PREVIEW_JACK.release()

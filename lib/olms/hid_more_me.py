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

"""Opt-in hot-plug-safe USB HID "More Me" monitor controller module (Core 0).

Zero third-party Python packages required: reads Linux /dev/input/by-path/*
event nodes using stdlib struct/fcntl/select and grabs matched devices with
EVIOCGRAB so maintenance mice are never hijacked.

Supports:
  - webui target (default): UDP 127.0.0.1:8001 (/olms/ext/aux/<aux>/ch/<ch>/fader)
  - engine target (headless Slave): UDP 127.0.0.1:3819 (/strip/send/fader)
"""

import errno
import fcntl
import json
import math
import os
import re
import select
import socket
import struct
import sys
import time
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple

# Linux input_event ABI (64-bit: struct timeval (2 long) + u16 + u16 + s32 = 24 bytes)
INPUT_EVENT_FMT = "@llHHi"
INPUT_EVENT_SIZE = struct.calcsize(INPUT_EVENT_FMT)

EV_SYN = 0x00
SYN_REPORT = 0
EV_KEY = 0x01
EV_REL = 0x02

REL_X = 0x00
REL_Y = 0x01
REL_WHEEL = 0x08
REL_WHEEL_HI_RES = 0x0B

BTN_LEFT = 0x110
BTN_RIGHT = 0x111
BTN_MIDDLE = 0x112

EVIOCGRAB = 0x40044590

DEFAULT_BY_PATH_DIR = Path("/dev/input/by-path")
DEFAULT_SYS_ROOT = Path("/sys")
PCI_ADDR_RE = re.compile(r"([0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-9])")


def _osc_pad(data: bytes) -> bytes:
    rem = len(data) % 4
    return data if rem == 0 else data + (b"\x00" * (4 - rem))


def osc_encode(address: str, *args) -> bytes:
    out = _osc_pad(address.encode("utf-8") + b"\x00")
    tags = ","
    body = bytearray()
    for a in args:
        if isinstance(a, bool):
            tags += "i"
            body += struct.pack(">i", 1 if a else 0)
        elif isinstance(a, int):
            tags += "i"
            body += struct.pack(">i", a)
        elif isinstance(a, float):
            tags += "f"
            body += struct.pack(">f", a)
        else:
            tags += "s"
            body += _osc_pad(str(a).encode("utf-8") + b"\x00")
    return out + _osc_pad(tags.encode("utf-8") + b"\x00") + bytes(body)


def _read_cstr(buf: bytes, off: int) -> Tuple[str, int]:
    end = buf.find(b"\x00", off)
    if end == -1:
        end = len(buf)
    s = buf[off:end].decode("utf-8", errors="ignore")
    nxt = end + 1
    nxt += (4 - (nxt % 4)) % 4
    return s, nxt


def osc_decode(buf: bytes):
    if len(buf) < 4 or buf[0:1] != b"/":
        return None
    addr, off = _read_cstr(buf, 0)
    if off >= len(buf):
        return addr, []
    tags, off = _read_cstr(buf, off)
    if not tags.startswith(","):
        return addr, []
    args = []
    for t in tags[1:]:
        if t == "i" and off + 4 <= len(buf):
            args.append(struct.unpack(">i", buf[off:off + 4])[0])
            off += 4
        elif t == "f" and off + 4 <= len(buf):
            args.append(struct.unpack(">f", buf[off:off + 4])[0])
            off += 4
        elif t == "s":
            s, off = _read_cstr(buf, off)
            args.append(s)
        elif t == "T":
            args.append(1)
        elif t == "F":
            args.append(0)
    return addr, args


def _clamp(val: float, lo: float, hi: float) -> float:
    if val < lo:
        return lo
    if val > hi:
        return hi
    return val


def _normalize_channels(raw, exclude: Optional[Set[int]] = None) -> List[int]:
    out: List[int] = []
    seen: Set[int] = set(exclude or ())
    if not isinstance(raw, list):
        return out
    for item in raw:
        try:
            ch = int(item)
        except (TypeError, ValueError):
            continue
        if 1 <= ch <= 48 and ch not in seen:
            seen.add(ch)
            out.append(ch)
    return out


def resolve_by_path(device_by_path: str, by_path_dir: Path = DEFAULT_BY_PATH_DIR) -> Optional[Path]:
    """Validate and resolve a strictly opt-in /dev/input/by-path entry."""
    if not isinstance(device_by_path, str):
        return None
    raw = device_by_path.strip()
    if not raw or "\x00" in raw or ".." in raw:
        return None
    base_dir = by_path_dir
    if raw.startswith("/"):
        prefix = str(base_dir).rstrip("/") + "/"
        if not raw.startswith(prefix):
            return None
        name = raw[len(prefix):]
    else:
        name = raw
    if not name or "/" in name or name in (".", ".."):
        return None
    return base_dir / name


def find_audio_usb_pci_controllers(sys_root: Path = DEFAULT_SYS_ROOT) -> Dict[str, List[str]]:
    """Return mapping pci_addr -> [card_name, ...] for USB ALSA sound cards."""
    out: Dict[str, List[str]] = {}
    sound_dir = sys_root / "class" / "sound"
    if not sound_dir.is_dir():
        return out
    for entry in sorted(sound_dir.iterdir()):
        if not re.match(r"^card\d+$", entry.name):
            continue
        dev_link = entry / "device"
        if not dev_link.exists():
            continue
        try:
            resolved = str(dev_link.resolve())
        except OSError:
            continue
        # Only flag USB audio devices (skip virtual snd_aloop, HDA PCIe, FireWire)
        is_usb = ("/usb" in resolved) or bool(re.search(r"/\d+-\d+(\.\d+)*:\d+\.\d+", resolved))
        if not is_usb:
            continue
        m = PCI_ADDR_RE.findall(resolved)
        if not m:
            continue
        pci_addr = m[-1].lower()
        out.setdefault(pci_addr, []).append(entry.name)
    return out


def extract_pci_controller_for_input(by_path_entry: Path, sys_root: Path = DEFAULT_SYS_ROOT) -> Optional[str]:
    m = PCI_ADDR_RE.search(by_path_entry.name)
    if m:
        return m.group(1).lower()
    try:
        ev_name = by_path_entry.resolve().name
    except OSError:
        return None
    sys_dev = sys_root / "class" / "input" / ev_name / "device"
    if sys_dev.exists():
        try:
            resolved = str(sys_dev.resolve())
        except OSError:
            return None
        matches = PCI_ADDR_RE.findall(resolved)
        if matches:
            return matches[-1].lower()
    return None


def read_input_device_name(event_name: str, sys_root: Path = DEFAULT_SYS_ROOT) -> str:
    name_file = sys_root / "class" / "input" / event_name / "device" / "name"
    try:
        return name_file.read_text(encoding="utf-8", errors="ignore").strip()
    except OSError:
        return ""


class MoreMeCrossfade:
    """Constant-loudness Soundcraft Ui24R-style ME vs BAND monitor crossfade."""

    def __init__(self, profile: dict):
        if not isinstance(profile, dict):
            raise ValueError("profile must be a dict")
        pid = str(profile.get("id") or "").strip()
        if not pid:
            raise ValueError("profile missing id")
        self.id = pid
        self.name = str(profile.get("name") or pid)
        self.enabled = profile.get("enabled") is True
        self.role = str(profile.get("role") or "musician")

        aux_raw = profile.get("aux_id")
        if aux_raw is None:
            aux_list = profile.get("aux_sends")
            aux_raw = aux_list[0] if isinstance(aux_list, list) and aux_list else 1
        aux_id = int(aux_raw)
        if not (1 <= aux_id <= 16):
            raise ValueError(f"aux_id out of range: {aux_id}")
        self.aux_id = aux_id

        self.device_by_path = str(profile.get("device_by_path") or "").strip()
        if not self.device_by_path:
            raise ValueError(f"profile {pid} missing device_by_path")

        self.me_channels = _normalize_channels(profile.get("me_channels", []))
        self.band_channels = _normalize_channels(
            profile.get("band_channels", []),
            exclude=set(self.me_channels),
        )
        self.me_set: Set[int] = set(self.me_channels)
        self.band_set: Set[int] = set(self.band_channels)
        self.all_channels: List[int] = self.me_channels + self.band_channels

        self.min_fader = _clamp(float(profile.get("min_fader", 0.0)), 0.0, 0.90)
        self.me_max_fader = _clamp(float(profile.get("me_max_fader", 0.90)), self.min_fader, 0.95)
        self.band_max_fader = _clamp(float(profile.get("band_max_fader", 0.85)), self.min_fader, 0.95)
        self.default_fader = _clamp(float(profile.get("default_fader", 0.75)), self.min_fader, 1.0)
        self.step = _clamp(float(profile.get("step", 0.05)), 0.005, 0.50)
        self.invert_wheel = bool(profile.get("invert_wheel", False))
        self.middle_click_reset = bool(profile.get("middle_click_reset", True))
        self.enable_left_button = bool(profile.get("enable_left_button", False))
        self.enable_right_button = bool(profile.get("enable_right_button", False))

        osc_target = str(profile.get("osc_target") or "webui").strip().lower()
        if osc_target not in ("webui", "engine"):
            osc_target = "webui"
        self.osc_target = osc_target
        self.osc_host = str(profile.get("osc_host") or "127.0.0.1")
        default_port = int(os.environ.get("OLMS_CTRL_OSC_PORT", "8001")) if osc_target == "webui" else int(os.environ.get("OLMS_ENGINE_OSC_PORT", "3819"))
        self.osc_port = int(profile.get("osc_port", default_port))

        raw_base = profile.get("baseline") if isinstance(profile.get("baseline"), dict) else {}
        self.baseline: Dict[int, float] = {}
        for ch in self.all_channels:
            val = raw_base.get(str(ch), raw_base.get(ch, self.default_fader))
            try:
                fval = float(val)
            except (TypeError, ValueError):
                fval = self.default_fader
            self.baseline[ch] = _clamp(fval, self.min_fader, 1.0)

        self.balance = 0.0
        self.last_sent: Dict[int, float] = {}
        self.last_sent_ts: Dict[int, float] = {}
        self.events_processed = 0
        self.ignored_buttons = 0
        self.resets = 0

        # Linux evdev frame buffering (deduplicate REL_WHEEL + REL_WHEEL_HI_RES)
        self._rx_buf = bytearray()
        self._frame_wheel = 0
        self._frame_wheel_seen = False
        self._frame_wheel_hi_res = 0
        self._hi_res_accum = 0

    def _band_scale(self, s: float) -> float:
        max_b = max((self.baseline[ch] for ch in self.band_channels), default=0.0)
        if max_b <= 0.0:
            return 1.0
        return min(self.band_max_fader / max_b, 1.0 + 0.25 * s)

    def compute_levels(self) -> Dict[int, float]:
        b = _clamp(self.balance, -1.0, 1.0)
        levels: Dict[int, float] = {}
        if abs(b) < 1e-9:
            for ch in self.all_channels:
                levels[ch] = _clamp(self.baseline[ch], self.min_fader, 1.0)
            return levels

        if b > 0.0:
            theta = b * (math.pi * 0.5)
            s = math.sin(theta)
            c = math.cos(theta)
            for ch in self.me_channels:
                base = self.baseline[ch]
                levels[ch] = _clamp(min(self.me_max_fader, base + max(0.0, self.me_max_fader - base) * s), self.min_fader, 1.0)
            for ch in self.band_channels:
                base = self.baseline[ch]
                levels[ch] = _clamp(max(self.min_fader, base * c), self.min_fader, 1.0)
            return levels

        # b < 0.0 ("More Band / Less Me")
        theta = (-b) * (math.pi * 0.5)
        s = math.sin(theta)
        c = math.cos(theta)
        scale = self._band_scale(s)
        for ch in self.me_channels:
            base = self.baseline[ch]
            levels[ch] = _clamp(max(self.min_fader, base * c), self.min_fader, 1.0)
        for ch in self.band_channels:
            base = self.baseline[ch]
            levels[ch] = _clamp(min(self.band_max_fader, base * scale), self.min_fader, 1.0)
        return levels

    def record_sent(self, levels: Dict[int, float], now: Optional[float] = None):
        ts = time.monotonic() if now is None else now
        for ch, val in levels.items():
            self.last_sent[ch] = val
            self.last_sent_ts[ch] = ts

    def apply_feedback(self, ch: int, val: float, now: Optional[float] = None) -> bool:
        if ch not in self.me_set and ch not in self.band_set:
            return False
        ts = time.monotonic() if now is None else now
        v = _clamp(float(val), self.min_fader, 1.0)
        last_ts = self.last_sent_ts.get(ch, -1e9)
        last_v = self.last_sent.get(ch, -1e9)
        if (ts - last_ts) < 0.20 and abs(v - last_v) < 0.015:
            return False

        b = self.balance
        if abs(b) < 1e-9:
            self.baseline[ch] = v
        elif b > 0.0:
            theta = b * (math.pi * 0.5)
            s = math.sin(theta)
            c = math.cos(theta)
            if ch in self.me_set:
                if s < (1.0 - 1e-6) and v < self.me_max_fader:
                    self.baseline[ch] = _clamp((v - self.me_max_fader * s) / (1.0 - s), self.min_fader, 1.0)
                else:
                    self.baseline[ch] = v
            else:
                self.baseline[ch] = _clamp(v / c, self.min_fader, 1.0) if c > 1e-3 else v
        else:
            theta = (-b) * (math.pi * 0.5)
            s = math.sin(theta)
            c = math.cos(theta)
            if ch in self.me_set:
                self.baseline[ch] = _clamp(v / c, self.min_fader, 1.0) if c > 1e-3 else v
            else:
                scale = self._band_scale(s)
                self.baseline[ch] = _clamp(v / scale, self.min_fader, 1.0) if scale > 1e-3 else v
        return True

    def reset_balance(self) -> Dict[int, float]:
        self.balance = 0.0
        self._frame_wheel = 0
        self._frame_wheel_seen = False
        self._frame_wheel_hi_res = 0
        self._hi_res_accum = 0
        self.resets += 1
        return self.compute_levels()

    def apply_wheel_detents(self, detents: int) -> Dict[int, float]:
        signed = -detents if self.invert_wheel else detents
        self.balance = _clamp(self.balance + (signed * self.step), -1.0, 1.0)
        return self.compute_levels()

    def feed_bytes(self, data: bytes) -> Tuple[bool, Optional[Dict[int, float]], str]:
        """Parse raw Linux input_event bytes.

        Returns (changed, levels_or_none, event_label).
        """
        self._rx_buf.extend(data)
        changed = False
        last_label = ""
        levels: Optional[Dict[int, float]] = None

        while len(self._rx_buf) >= INPUT_EVENT_SIZE:
            raw = bytes(self._rx_buf[:INPUT_EVENT_SIZE])
            del self._rx_buf[:INPUT_EVENT_SIZE]
            _sec, _usec, ev_type, ev_code, ev_value = struct.unpack(INPUT_EVENT_FMT, raw)
            self.events_processed += 1

            if ev_type == EV_REL:
                if ev_code == REL_WHEEL:
                    self._frame_wheel += int(ev_value)
                    self._frame_wheel_seen = True
                elif ev_code == REL_WHEEL_HI_RES:
                    self._frame_wheel_hi_res += int(ev_value)
                # REL_X / REL_Y intentionally ignored and swallowed by EVIOCGRAB
            elif ev_type == EV_KEY:
                if ev_code == BTN_MIDDLE and ev_value == 1:
                    if self.middle_click_reset:
                        levels = self.reset_balance()
                        changed = True
                        last_label = "middle_click_reset"
                elif ev_code == BTN_LEFT and ev_value == 1:
                    if not self.enable_left_button:
                        self.ignored_buttons += 1
                    else:
                        last_label = "left_button"
                elif ev_code == BTN_RIGHT and ev_value == 1:
                    if not self.enable_right_button:
                        self.ignored_buttons += 1
                    else:
                        last_label = "right_button"
            elif ev_type == EV_SYN and ev_code == SYN_REPORT:
                detents = 0
                if self._frame_wheel_seen:
                    detents = self._frame_wheel
                    self._hi_res_accum = 0
                elif self._frame_wheel_hi_res != 0:
                    self._hi_res_accum += self._frame_wheel_hi_res
                    detents = int(self._hi_res_accum / 120)
                    self._hi_res_accum -= detents * 120
                self._frame_wheel = 0
                self._frame_wheel_seen = False
                self._frame_wheel_hi_res = 0
                if detents != 0:
                    levels = self.apply_wheel_detents(detents)
                    changed = True
                    last_label = f"wheel({detents:+d})->bal={self.balance:+.2f}"

        return changed, levels, last_label


class HidTapTempo:
    """Opt-in USB HID footswitch/button Tap Tempo trigger (Core 0, EVIOCGRAB, 150 ms debounce)."""

    def __init__(self, profile: dict):
        if not isinstance(profile, dict):
            raise ValueError("profile must be a dict")
        pid = str(profile.get("id") or "").strip()
        if not pid:
            raise ValueError("profile missing id")
        self.id = pid
        self.name = str(profile.get("name") or pid)
        self.protocol = "hid_tap_tempo"
        self.enabled = profile.get("enabled") is True
        self.device_by_path = str(profile.get("device_by_path") or "").strip()
        if not self.device_by_path:
            raise ValueError(f"profile {pid} missing device_by_path")
        raw_codes = profile.get("key_codes") or []
        self.key_codes: Set[int] = {int(c) for c in raw_codes if isinstance(c, int) or str(c).isdigit()}
        self.debounce_ms = max(50, int(profile.get("debounce_ms", 150)))
        self.osc_target = "tempo"
        self.osc_host = "127.0.0.1"
        self.osc_port = int(profile.get("tempo_osc_port", os.environ.get("OLMS_CONTROL_HUB_OSC_PORT", "8091")))
        self.aux_id = 0
        self.last_tap_ns = 0
        self.taps_sent = 0
        self.events_processed = 0
        self._rx_buf = bytearray()

    def feed_bytes(self, data: bytes, now_ns: Optional[int] = None) -> Tuple[bool, Optional[Dict[int, float]], str]:
        if now_ns is None:
            now_ns = time.monotonic_ns()
        self._rx_buf.extend(data)
        triggered = False
        label = ""
        debounce_ns = self.debounce_ms * 1_000_000
        while len(self._rx_buf) >= INPUT_EVENT_SIZE:
            raw = bytes(self._rx_buf[:INPUT_EVENT_SIZE])
            del self._rx_buf[:INPUT_EVENT_SIZE]
            _sec, _usec, ev_type, ev_code, ev_value = struct.unpack(INPUT_EVENT_FMT, raw)
            self.events_processed += 1
            if ev_type == EV_KEY and ev_value == 1:
                if self.key_codes and ev_code not in self.key_codes:
                    continue
                if self.last_tap_ns == 0 or (now_ns - self.last_tap_ns) >= debounce_ns:
                    self.last_tap_ns = now_ns
                    self.taps_sent += 1
                    triggered = True
                    label = f"tap(key={ev_code})"
        return triggered, None, label


class HidMoreMeManager:
    """Hot-plug safe Core 0 manager for opt-in USB HID "More Me" profiles."""

    def __init__(
        self,
        ctrl_dir: Path,
        by_path_dir: Path = DEFAULT_BY_PATH_DIR,
        sys_root: Path = DEFAULT_SYS_ROOT,
        use_grab: bool = True,
    ):
        self.ctrl_dir = Path(ctrl_dir)
        self.by_path_dir = Path(by_path_dir)
        self.sys_root = Path(sys_root)
        self.use_grab = bool(use_grab)
        self._dir_sig = ""
        self.profiles: Dict[str, MoreMeCrossfade] = {}
        self.devices: Dict[str, dict] = {}  # profile_id -> runtime entry
        self.fd_to_id: Dict[int, str] = {}
        self.sock_to_id: Dict[int, str] = {}
        self.last_error = ""
        self.last_event = "-"
        self.hotplug_events = 0

    def load_profiles(self, force: bool = False) -> bool:
        if not self.ctrl_dir.is_dir():
            if force or self.profiles:
                self.profiles = {}
                self._dir_sig = ""
                return True
            return False

        files = sorted(self.ctrl_dir.glob("*.json"))
        sig_parts = []
        for f in files:
            try:
                st = f.stat()
                sig_parts.append(f"{f.name}:{st.st_mtime_ns}:{st.st_size}")
            except OSError:
                continue
        sig = "|".join(sig_parts)
        if not force and sig == self._dir_sig:
            return False
        self._dir_sig = sig

        loaded: Dict[str, MoreMeCrossfade] = {}
        for f in files:
            try:
                obj = json.loads(f.read_text(encoding="utf-8"))
            except Exception as exc:
                print(f"[OLMS HID] Ignoring invalid {f.name}: {exc}", flush=True)
                continue
            if not isinstance(obj, dict):
                continue
            proto = obj.get("protocol")
            if proto not in ("hid_more_me", "hid_tap_tempo"):
                continue
            # Strictly opt-in: enabled must be explicitly true
            if obj.get("enabled") is not True:
                continue
            raw_path = str(obj.get("device_by_path") or "").strip()
            if resolve_by_path(raw_path, self.by_path_dir) is None:
                print(f"[OLMS HID] Rejecting {f.name}: invalid device_by_path {raw_path}", flush=True)
                continue
            try:
                state = HidTapTempo(obj) if proto == "hid_tap_tempo" else MoreMeCrossfade(obj)
            except Exception as exc:
                print(f"[OLMS HID] Ignoring invalid HID profile {f.name}: {exc}", flush=True)
                continue
            loaded[state.id] = state

        # Detach any active device whose profile was removed or disabled
        for pid in list(self.devices.keys()):
            if pid not in loaded:
                self._disconnect(pid, "profile disabled or removed")
            else:
                # Reconnect if target path changed
                old_p = self.devices[pid]["state"].device_by_path
                new_p = loaded[pid].device_by_path
                if old_p != new_p:
                    self._disconnect(pid, "device_by_path changed")
                else:
                    old_st = self.devices[pid]["state"]
                    if isinstance(old_st, MoreMeCrossfade) and isinstance(loaded[pid], MoreMeCrossfade):
                        loaded[pid].balance = old_st.balance
                        loaded[pid].baseline = dict(old_st.baseline)
                        loaded[pid].last_sent = dict(old_st.last_sent)
                        loaded[pid].last_sent_ts = dict(old_st.last_sent_ts)
                    self.devices[pid]["state"] = loaded[pid]

        self.profiles = loaded
        return True

    def _send_register(self, entry: dict):
        state: MoreMeCrossfade = entry["state"]
        if state.osc_target != "webui":
            return
        try:
            pkt = osc_encode("/olms/ext/register", state.id)
            entry["sock"].sendto(pkt, (state.osc_host, state.osc_port))
        except OSError:
            pass

    def _send_levels(self, entry: dict, levels: Dict[int, float]):
        state: MoreMeCrossfade = entry["state"]
        sock: socket.socket = entry["sock"]
        target = (state.osc_host, state.osc_port)
        for ch, val in levels.items():
            try:
                if state.osc_target == "engine":
                    pkt = osc_encode("/strip/send/fader", int(ch), int(state.aux_id), float(val))
                else:
                    pkt = osc_encode(f"/olms/ext/aux/{state.aux_id}/ch/{ch}/fader", float(val))
                sock.sendto(pkt, target)
            except OSError:
                pass
        state.record_sent(levels)

    def _disconnect(self, pid: str, reason: str):
        entry = self.devices.pop(pid, None)
        if not entry:
            return
        fd = entry.get("fd")
        if fd is not None:
            self.fd_to_id.pop(fd, None)
            if entry.get("grabbed"):
                try:
                    fcntl.ioctl(fd, EVIOCGRAB, 0)
                except OSError:
                    pass
            try:
                os.close(fd)
            except OSError:
                pass
        sock = entry.get("sock")
        if sock is not None:
            try:
                self.sock_to_id.pop(sock.fileno(), None)
            except OSError:
                pass
            if entry["state"].osc_target == "webui":
                try:
                    pkt = osc_encode("/olms/ext/unregister", 1)
                    sock.sendto(pkt, (entry["state"].osc_host, entry["state"].osc_port))
                except OSError:
                    pass
            try:
                sock.close()
            except OSError:
                pass
        self.hotplug_events += 1
        self.last_event = f"disconnect {pid}: {reason}"
        print(f"[OLMS HID] Disconnected {pid} ({reason})", flush=True)

    def scan_hotplug(self):
        audio_pcis = find_audio_usb_pci_controllers(self.sys_root)

        # Verify existing devices still exist at their by-path target
        for pid, entry in list(self.devices.items()):
            path_obj: Path = entry["path"]
            if not path_obj.exists():
                self._disconnect(pid, "device unplugged")

        # Attach newly connected matching devices
        for pid, state in self.profiles.items():
            if pid in self.devices:
                continue
            path_obj = resolve_by_path(state.device_by_path, self.by_path_dir)
            if path_obj is None or not path_obj.exists():
                continue
            fd = None
            grabbed = False
            sock = None
            try:
                fd = os.open(str(path_obj), os.O_RDONLY | os.O_NONBLOCK)
                if self.use_grab:
                    fcntl.ioctl(fd, EVIOCGRAB, 1)
                    grabbed = True
                sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                sock.bind(("127.0.0.1", 0))
                sock.setblocking(False)
            except OSError as exc:
                self.last_error = f"{pid}: {exc}"
                print(f"[OLMS HID] Cannot attach {pid} ({path_obj}): {exc}", flush=True)
                if grabbed and fd is not None:
                    try:
                        fcntl.ioctl(fd, EVIOCGRAB, 0)
                    except OSError:
                        pass
                if fd is not None:
                    try:
                        os.close(fd)
                    except OSError:
                        pass
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass
                continue

            pci_id = extract_pci_controller_for_input(path_obj, self.sys_root)
            warning = ""
            if pci_id and pci_id in audio_pcis:
                cards = ", ".join(audio_pcis[pci_id])
                warning = (
                    f"Shared USB host controller {pci_id} with audio interface ({cards}); "
                    "move HID controller to a separate USB host controller/hub"
                )
                print(f"[OLMS HID WARN] {pid}: {warning}", flush=True)

            entry = {
                "state": state,
                "path": path_obj,
                "fd": fd,
                "grabbed": grabbed,
                "sock": sock,
                "pci_controller": pci_id or "unknown",
                "usb_controller_warning": warning,
                "connected_at": time.time(),
            }
            self.devices[pid] = entry
            self.fd_to_id[fd] = pid
            self.sock_to_id[sock.fileno()] = pid
            self.hotplug_events += 1
            self.last_event = f"connect {pid} ({path_obj.name})"
            print(
                f"[OLMS HID] Attached {pid} ({path_obj.name}, grabbed={grabbed}, "
                f"aux={state.aux_id}, target={state.osc_target}:{state.osc_port})",
                flush=True,
            )
            self._send_register(entry)

    def select_fds(self) -> List[int]:
        fds: List[int] = []
        fds.extend(self.fd_to_id.keys())
        fds.extend(self.sock_to_id.keys())
        return fds

    def handle_readable(self, fd: int):
        if fd in self.fd_to_id:
            pid = self.fd_to_id[fd]
            entry = self.devices.get(pid)
            if not entry:
                self.fd_to_id.pop(fd, None)
                return
            state: MoreMeCrossfade = entry["state"]
            try:
                while True:
                    chunk = os.read(fd, INPUT_EVENT_SIZE * 32)
                    if not chunk:
                        self._disconnect(pid, "EOF")
                        return
                    changed, levels, label = state.feed_bytes(chunk)
                    if changed and isinstance(state, HidTapTempo):
                        try:
                            pkt = osc_encode("/olms/tempo/tap")
                            entry["sock"].sendto(pkt, (state.osc_host, state.osc_port))
                        except OSError:
                            pass
                        self.last_event = f"{pid}: {label}"
                    elif changed and levels is not None:
                        self._send_levels(entry, levels)
                        self.last_event = f"{pid}: {label}"
                    elif label:
                        self.last_event = f"{pid}: {label}"
            except BlockingIOError:
                return
            except OSError as exc:
                if exc.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
                    return
                self._disconnect(pid, f"read error ({exc.strerror or exc.errno})")
            return

        if fd in self.sock_to_id:
            pid = self.sock_to_id[fd]
            entry = self.devices.get(pid)
            if not entry:
                self.sock_to_id.pop(fd, None)
                return
            state = entry["state"]
            sock: socket.socket = entry["sock"]
            while True:
                try:
                    pkt, _ = sock.recvfrom(4096)
                except BlockingIOError:
                    break
                except OSError:
                    break
                parsed = osc_decode(pkt)
                if not parsed:
                    continue
                addr, args = parsed
                if not args:
                    continue
                m = re.match(r"^/olms/ext/aux/(\d+)/ch/(\d+)/fader$", addr)
                if m and int(m.group(1)) == state.aux_id:
                    ch_id = int(m.group(2))
                    try:
                        state.apply_feedback(ch_id, float(args[0]))
                    except (TypeError, ValueError):
                        pass
                elif addr == "/strip/send/fader" and len(args) >= 3:
                    try:
                        ch_id = int(args[0])
                        aux_id = int(args[1])
                        fval = float(args[2])
                    except (TypeError, ValueError):
                        continue
                    if aux_id == state.aux_id:
                        state.apply_feedback(ch_id, fval)

    def refresh_registrations(self):
        for entry in list(self.devices.values()):
            self._send_register(entry)

    def get_status(self) -> dict:
        warnings = []
        dev_list = []
        for pid, entry in sorted(self.devices.items()):
            st: MoreMeCrossfade = entry["state"]
            if entry["usb_controller_warning"]:
                warnings.append({"profile": pid, "warning": entry["usb_controller_warning"]})
            if isinstance(st, HidTapTempo):
                dev_list.append({
                    "id": pid,
                    "name": st.name,
                    "protocol": "hid_tap_tempo",
                    "device_by_path": st.device_by_path,
                    "grabbed": bool(entry["grabbed"]),
                    "osc_target": f"tempo:{st.osc_host}:{st.osc_port}",
                    "pci_controller": entry["pci_controller"],
                    "usb_controller_warning": entry["usb_controller_warning"],
                    "events_processed": st.events_processed,
                    "taps_sent": st.taps_sent,
                })
            else:
                dev_list.append({
                    "id": pid,
                    "name": st.name,
                    "protocol": "hid_more_me",
                    "aux_id": st.aux_id,
                    "device_by_path": st.device_by_path,
                    "grabbed": bool(entry["grabbed"]),
                    "osc_target": f"{st.osc_target}:{st.osc_host}:{st.osc_port}",
                    "balance": round(st.balance, 4),
                    "me_channels": st.me_channels,
                    "band_channels": st.band_channels,
                    "pci_controller": entry["pci_controller"],
                    "usb_controller_warning": entry["usb_controller_warning"],
                    "events_processed": st.events_processed,
                    "ignored_buttons": st.ignored_buttons,
                    "resets": st.resets,
                })
        return {
            "enabled_profiles": sorted(self.profiles.keys()),
            "attached_count": len(dev_list),
            "devices": dev_list,
            "usb_warnings": warnings,
            "hotplug_events": self.hotplug_events,
            "last_event": self.last_event,
            "last_error": self.last_error,
        }

    def close_all(self):
        for pid in list(self.devices.keys()):
            self._disconnect(pid, "shutdown")


def list_hid_devices(
    by_path_dir: Path = DEFAULT_BY_PATH_DIR,
    sys_root: Path = DEFAULT_SYS_ROOT,
) -> List[dict]:
    audio_pcis = find_audio_usb_pci_controllers(sys_root)
    result: List[dict] = []
    if not by_path_dir.is_dir():
        return result

    seen_events: Dict[str, dict] = {}
    for entry in sorted(by_path_dir.iterdir()):
        if "-event" not in entry.name:
            continue
        if not entry.is_symlink() and not entry.exists():
            continue
        try:
            resolved = entry.resolve()
        except OSError:
            continue
        ev_name = resolved.name
        if not ev_name.startswith("event"):
            continue
        # Prefer canonical non-usbv2 symlink name when both point to same eventX
        if ev_name in seen_events:
            if entry.name.startswith("pci-") and "-usbv2-" in seen_events[ev_name]["device_by_path"] and "-usb-" in entry.name:
                seen_events[ev_name]["device_by_path"] = entry.name
                seen_events[ev_name]["path"] = str(entry)
            continue
        pci_id = extract_pci_controller_for_input(entry, sys_root) or "unknown"
        shared_cards = audio_pcis.get(pci_id, [])
        info = {
            "device_by_path": entry.name,
            "path": str(entry),
            "event_node": str(resolved),
            "name": read_input_device_name(ev_name, sys_root),
            "pci_controller": pci_id,
            "shares_usb_controller_with_audio": bool(shared_cards),
            "audio_cards_on_same_controller": shared_cards,
        }
        seen_events[ev_name] = info
        result.append(info)
    return result


def probe_hid(
    listen_secs: float = 0.0,
    as_json: bool = False,
    by_path_dir: Path = DEFAULT_BY_PATH_DIR,
    sys_root: Path = DEFAULT_SYS_ROOT,
) -> int:
    devices = list_hid_devices(by_path_dir=by_path_dir, sys_root=sys_root)
    detected = None

    if listen_secs > 0:
        if not as_json:
            print(f"[OLMS HID PROBE] Listening for scroll wheel events for {listen_secs:.1f}s (non-exclusive)...", flush=True)
        fds: Dict[int, dict] = {}
        for d in devices:
            try:
                fd = os.open(d["event_node"], os.O_RDONLY | os.O_NONBLOCK)
                fds[fd] = d
            except OSError:
                continue
        if not fds:
            msg = "No readable /dev/input/event* devices found (check input group membership or run with sudo)."
            if as_json:
                print(json.dumps({"devices": devices, "detected": None, "error": msg}, indent=2))
            else:
                print(f"[OLMS HID PROBE] {msg}", flush=True)
            return 1

        deadline = time.monotonic() + listen_secs
        try:
            while time.monotonic() < deadline and detected is None:
                wait = max(0.05, min(0.25, deadline - time.monotonic()))
                rlist, _, _ = select.select(list(fds.keys()), [], [], wait)
                for fd in rlist:
                    try:
                        chunk = os.read(fd, INPUT_EVENT_SIZE * 16)
                    except OSError:
                        continue
                    for off in range(0, len(chunk) - INPUT_EVENT_SIZE + 1, INPUT_EVENT_SIZE):
                        _s, _u, et, ec, ev = struct.unpack(INPUT_EVENT_FMT, chunk[off:off + INPUT_EVENT_SIZE])
                        if et == EV_REL and ec in (REL_WHEEL, REL_WHEEL_HI_RES) and ev != 0:
                            detected = dict(fds[fd])
                            detected["kind"] = "wheel"
                            break
                        if et == EV_KEY and ev == 1:
                            detected = dict(fds[fd])
                            detected["kind"] = "key"
                            detected["key_code"] = ec
                            break
                    if detected is not None:
                        break
        finally:
            for fd in fds:
                try:
                    os.close(fd)
                except OSError:
                    pass

    snippet = None
    if detected is not None and detected.get("kind") == "key":
        snippet = {
            "id": "hid-tap-tempo",
            "name": f"Tap Tempo ({detected.get('name') or detected['device_by_path']})",
            "protocol": "hid_tap_tempo",
            "enabled": True,
            "device_by_path": detected["device_by_path"],
            "key_codes": [int(detected.get("key_code", 0))] if detected.get("key_code") else [],
            "debounce_ms": 150,
            "tempo_osc_port": 8091,
        }
    elif detected is not None:
        snippet = {
            "id": "hid-more-me-aux1",
            "name": f"More Me ({detected.get('name') or detected['device_by_path']})",
            "protocol": "hid_more_me",
            "enabled": True,
            "role": "musician",
            "aux_id": 1,
            "aux_sends": [1],
            "device_by_path": detected["device_by_path"],
            "me_channels": [1],
            "band_channels": [2, 3, 4, 5, 6, 7, 8],
            "me_max_fader": 0.90,
            "band_max_fader": 0.85,
            "middle_click_reset": True,
            "enable_left_button": False,
            "enable_right_button": False,
            "osc_target": "webui",
        }

    if as_json:
        print(json.dumps({"devices": devices, "detected": detected, "profile_snippet": snippet}, indent=2))
        return 0

    print("=== OLMS USB HID Input Devices (by-path) ===")
    if not devices:
        print("  (none found)")
    for d in devices:
        warn = ""
        if d["shares_usb_controller_with_audio"]:
            cards = ",".join(d["audio_cards_on_same_controller"])
            warn = f" [WARN: shared USB PCI {d['pci_controller']} with {cards}]"
        print(f"  {d['device_by_path']} -> {d['event_node']} | {d['name'] or '(unnamed)'} | pci={d['pci_controller']}{warn}")

    if listen_secs > 0:
        if detected is not None and snippet is not None:
            print("\n=== Detected Wheel Device ===")
            print(f"  {detected['device_by_path']} ({detected['name']})")
            print("\n=== Suggested /etc/olms/controllers/hid-more-me-aux1.json ===")
            print(json.dumps(snippet, indent=2))
        else:
            print("\n[OLMS HID PROBE] No scroll wheel event detected.")
    return 0

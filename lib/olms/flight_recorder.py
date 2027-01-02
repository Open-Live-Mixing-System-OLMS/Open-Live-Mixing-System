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

"""Core 0 circular 'black box' flight recorder (15 min @ 1 Hz in RAM).

Zero real-time impact and zero steady-state disk writes: samples are retained in
a bounded collections.deque(maxlen=900) reading only tmpfs (/run/olms/*.json)
and sysfs. Flushed atomically to disk ONLY on SIGUSR1 (olms bug-report / crash
handler), detected fault spikes (rate-limited), or clean SIGTERM shutdown.
"""

from collections import deque
import datetime
import json
import os
from pathlib import Path
import tempfile
import time
from typing import Any, Deque, Dict, Optional

DEFAULT_CAPACITY = 900  # 15 minutes @ 1 Hz
DEFAULT_INTERVAL_SEC = 1
AUTO_FLUSH_MIN_GAP_SEC = 30.0


def atomic_write_json(path: Path, payload: Dict[str, Any], mode: int = 0o664) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(dir=str(path.parent), prefix=f".{path.name}.")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(payload, fh, separators=(",", ":"))
            fh.write("\n")
        os.chmod(tmp_name, mode)
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def _read_json(path: Path) -> Optional[Dict[str, Any]]:
    try:
        if not path.is_file():
            return None
        data = json.loads(path.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else None
    except Exception:
        return None


def _detect_usb_audio_ok(sound_root: Path = Path("/sys/class/sound")) -> bool:
    if not sound_root.is_dir():
        return False
    for card in sound_root.glob("card*"):
        if not card.name[4:].isdigit():
            continue
        dev = card / "device"
        if dev.exists():
            try:
                resolved = str(dev.resolve())
                if "/usb" in resolved:
                    return True
            except OSError:
                pass
    return False


def _read_nic_carrier(
    net_root: Path = Path("/sys/class/net"),
    preferred_nic: Optional[str] = None,
) -> Optional[bool]:
    if not net_root.is_dir():
        return None
    if preferred_nic:
        c = net_root / preferred_nic / "carrier"
        try:
            return c.read_text(encoding="utf-8").strip() == "1"
        except Exception:
            return False
    any_eth = False
    for nic in net_root.iterdir():
        if nic.name == "lo" or (nic / "wireless").exists():
            continue
        c = nic / "carrier"
        if not c.is_file():
            continue
        any_eth = True
        try:
            if c.read_text(encoding="utf-8").strip() == "1":
                return True
        except Exception:
            pass
    return False if any_eth else None


class FlightRecorder:
    """Bounded in-RAM ring buffer of 1 Hz Core 0 health & RT telemetry snapshots."""

    def __init__(
        self,
        capacity: int = DEFAULT_CAPACITY,
        run_dir: Path = Path("/run/olms"),
        reports_dir: Path = Path("/var/lib/olms/reports"),
        audio_nic: Optional[str] = None,
    ) -> None:
        self.capacity = max(1, int(capacity))
        self.run_dir = Path(run_dir)
        self.reports_dir = Path(reports_dir)
        self.audio_nic = audio_nic
        self.samples: Deque[Dict[str, Any]] = deque(maxlen=self.capacity)
        self._last_xruns: Optional[int] = None
        self._last_sbx_faults: Optional[int] = None
        self._last_crash_ts: Optional[str] = None
        self._last_auto_flush: float = 0.0
        self.flush_count: int = 0

    @property
    def output_path(self) -> Path:
        return self.reports_dir / "flight-recorder-latest.json"

    def collect_sample(
        self,
        cpu_temp_c: Optional[int] = None,
        thermal_throttle: bool = False,
        rec_mounted: bool = False,
        now_ts: Optional[float] = None,
        usb_audio_ok: Optional[bool] = None,
        nic_carrier: Optional[bool] = None,
    ) -> Dict[str, Any]:
        ts = round(time.time() if now_ts is None else float(now_ts), 2)
        hub = _read_json(self.run_dir / "control-hub.json") or {}
        nodes = _read_json(self.run_dir / "nodes.json") or {}
        peers = nodes.get("nodes", []) if isinstance(nodes.get("nodes"), list) else []
        aoip_online = sum(1 for p in peers if isinstance(p, dict) and p.get("state") == "online")
        aoip_count = len(peers)

        if usb_audio_ok is None:
            usb_audio_ok = _detect_usb_audio_ok()
        if nic_carrier is None:
            nic_carrier = _read_nic_carrier(preferred_nic=self.audio_nic)

        return {
            "ts": ts,
            "cpu_load_pct": round(float(hub.get("cpu_load_pct", 0.0) or 0.0), 2),
            "cb_max_us": round(float(hub.get("cb_max_us_window", 0.0) or 0.0), 2),
            "cb_spikes": int(hub.get("cb_spike_count", 0) or 0),
            "xruns": int(hub.get("xrun_count", 0) or 0),
            "sbx_mask": int(hub.get("sandbox_fault_mask", 0) or 0),
            "sbx_faults": int(hub.get("sandbox_fault_count", 0) or 0),
            "sbx_restarts": int(hub.get("sandbox_restart_count", 0) or 0),
            "stalled": bool(hub.get("stalled", False)),
            "ws_clients": int(hub.get("ws_clients", 0) or 0),
            "cpu_temp_c": cpu_temp_c,
            "thermal_throttle": bool(thermal_throttle),
            "rec_mounted": bool(rec_mounted),
            "usb_audio_ok": bool(usb_audio_ok),
            "aoip_online": aoip_online,
            "aoip_count": aoip_count,
            "nic_carrier": nic_carrier,
        }

    def record(self, sample: Dict[str, Any], allow_auto_flush: bool = True) -> Optional[str]:
        """Appends sample to in-RAM ring. Returns flush reason if auto-flushed."""
        self.samples.append(sample)
        if not allow_auto_flush:
            return None

        reason: Optional[str] = None
        xruns = int(sample.get("xruns", 0) or 0)
        sbx_faults = int(sample.get("sbx_faults", 0) or 0)

        if self._last_xruns is not None and xruns > self._last_xruns:
            reason = "xrun_spike"
        elif self._last_sbx_faults is not None and sbx_faults > self._last_sbx_faults:
            reason = "sandbox_fault"

        self._last_xruns = xruns
        self._last_sbx_faults = sbx_faults

        crash_state = _read_json(self.run_dir / "crash-state.json")
        if crash_state and crash_state.get("unclean_exit") and not crash_state.get("acknowledged"):
            ct = str(crash_state.get("last_crash_at", ""))
            if ct and ct != self._last_crash_ts:
                self._last_crash_ts = ct
                reason = "crash_state"

        if reason:
            now_mono = time.monotonic()
            if (now_mono - self._last_auto_flush) >= AUTO_FLUSH_MIN_GAP_SEC or reason == "crash_state":
                self._last_auto_flush = now_mono
                self.flush(reason=reason)
                return reason
        return None

    def flush(self, out_path: Optional[Path] = None, reason: str = "manual") -> Path:
        target = Path(out_path) if out_path is not None else self.output_path
        payload: Dict[str, Any] = {
            "version": 1,
            "flushed_at": datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="seconds"),
            "reason": reason,
            "capacity": self.capacity,
            "sample_interval_sec": DEFAULT_INTERVAL_SEC,
            "sample_count": len(self.samples),
            "samples": list(self.samples),
        }
        atomic_write_json(target, payload)
        self.flush_count += 1
        return target


def restore_crash_state_if_pending(run_dir: Path, reports_dir: Path) -> bool:
    """Restores unacknowledged crash flag from persistent storage to /run/olms."""
    persist_path = Path(reports_dir) / "last-crash-state.json"
    run_path = Path(run_dir) / "crash-state.json"
    if run_path.is_file():
        return False
    data = _read_json(persist_path)
    if not data:
        return False
    if data.get("unclean_exit") and not data.get("acknowledged"):
        atomic_write_json(run_path, data)
        return True
    return False

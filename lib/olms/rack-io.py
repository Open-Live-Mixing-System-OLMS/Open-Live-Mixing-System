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

"""Core 0 Slave-Host Analog Insert & Link-Aware Dynamic I/O Manager (ADR-016).

Strictly scoped to non-Master slave / external hosts (`plugin-rack` and `dsp-node`).
Provides:
  - Link-aware startup/probe (`uncabled AoIP -> auto-search local card`,
    `cabled AoIP -> allow per-slot local card mapping or reversible replace`)
  - Safe redundancy baseline (`local_only` / `hybrid_*` auto-demotes
    Hot-Standby AoIP -> Warm-Standby State-Only)
  - Logical slot preservation (`unpatched_overflow`, 1-click `revert-aoip`)
  - Per-slot live-safe trim (+/-24 dB), polarity flip, and bypass (+ UDP OSC)
  - `CONFIG MODE`-only loopback unity / RTL / Tip-Ring swap / 50-60 Hz hum analyzer
  - Strict `SHOW MODE` hot-plug immunity and structural locks
"""

import argparse
import json
import math
import os
import re
import socket
import struct
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SLAVE_ROLES = ("plugin-rack", "dsp-node")
CANONICAL_MODES = (
    "aoip_only",
    "local_only",
    "hybrid_aoip_primary",
    "hybrid_local_primary",
)
MODE_ALIASES = {
    "aoip-only": "aoip_only",
    "aoip_only": "aoip_only",
    "local-only": "local_only",
    "local_only": "local_only",
    "hybrid-aoip": "hybrid_aoip_primary",
    "hybrid_aoip": "hybrid_aoip_primary",
    "hybrid-aoip-primary": "hybrid_aoip_primary",
    "hybrid_aoip_primary": "hybrid_aoip_primary",
    "hybrid-local": "hybrid_local_primary",
    "hybrid_local": "hybrid_local_primary",
    "hybrid-local-primary": "hybrid_local_primary",
    "hybrid_local_primary": "hybrid_local_primary",
}
VALID_SAMPLE_RATES = (44100, 48000, 88200, 96000)
VALID_INSERT_ROLES = ("serial_insert", "parallel_fx", "bus_insert", "outboard_hw_loop")
VALID_TRANSPORTS = ("aoip", "local")
VALID_NOMINAL_LEVELS = ("+4dBu", "0dBu_insert", "-10dBV", "digital")
ALSA_DEV_RE = re.compile(r"^hw:[A-Za-z0-9_]+(,[0-9]+)?$")
IDENT_RE = re.compile(r"^[A-Za-z0-9_.:-]{1,64}$")

DEMOTION_REASON = "local_physical_soundcard_active_no_auto_failover"


def _utc_now() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _paths() -> Dict[str, Path]:
    script_dir = Path(__file__).resolve().parent
    return {
        "conf": Path(os.environ.get("OLMS_RACK_IO_CONF", "/etc/olms/rack-io.json")),
        "status": Path(os.environ.get("OLMS_RACK_IO_STATUS", "/run/olms/rack-io.json")),
        "net_conf": Path(os.environ.get("OLMS_NETWORK_CONF", "/etc/olms/network.conf")),
        "olms_status": Path(os.environ.get("OLMS_STATUS_FILE", "/run/olms/status.json")),
        "proc_root": Path(os.environ.get("OLMS_PROC_ROOT", "/proc")),
        "sys_root": Path(os.environ.get("OLMS_SYS_ROOT", "/sys")),
        "audio_detect": Path(os.environ.get("OLMS_AUDIO_DETECT_BIN", str(script_dir / "audio-detect.py"))),
    }


def _atomic_write_json(path: Path, data: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def _load_json(path: Path, default: Any) -> Any:
    if not path.is_file():
        return default
    try:
        obj = json.loads(path.read_text(encoding="utf-8"))
        return obj if isinstance(obj, type(default)) else default
    except Exception:
        return default


def _load_shell_conf(path: Path) -> Dict[str, str]:
    out: Dict[str, str] = {}
    if not path.is_file():
        return out
    try:
        for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip().strip(chr(34)).strip(chr(39))
    except Exception:
        pass
    return out


def _default_conf(host_role: str = "plugin-rack") -> Dict[str, Any]:
    return {
        "schema_version": 1,
        "host_role": host_role if host_role in SLAVE_ROLES else "plugin-rack",
        "host_io_mode": "aoip_only",
        "local_card_role": "none",
        "clock_owner": "aoip",
        "sample_rate_policy": "auto_follow",
        "fixed_sample_rate": 48000,
        "buffer_frames": 64,
        "buffer_periods": 3,
        "aoip_transport": "netjack2",
        "aoip_saved_config_ref": str(_paths()["net_conf"]),
        "local_devices": [],
        "slots": [],
        "saved_profiles": {},
    }


def _is_show_mode(olms_status_path: Path) -> bool:
    st = _load_json(olms_status_path, {})
    if not st:
        return False
    if "show_mode" in st and isinstance(st["show_mode"], bool):
        return st["show_mode"]
    op = str(st.get("op_state", "")).strip().lower()
    if op == "show":
        return True
    if op == "config":
        return False
    return False


def _validate_host_role(role: str) -> str:
    r = role.strip().lower()
    if r == "master":
        raise ValueError("REJECTED_MASTER_ROLE: ADR-016 rack-io applies strictly to slave/external hosts (plugin-rack, dsp-node).")
    if r not in SLAVE_ROLES:
        raise ValueError(f"Invalid host_role {role} (expected plugin-rack|dsp-node).")
    return r


def _validate_mode(raw: str) -> str:
    m = MODE_ALIASES.get(raw.strip().lower())
    if not m:
        raise ValueError(f"Invalid mode {raw} (expected aoip-only|local-only|hybrid-aoip|hybrid-local).")
    return m


def _validate_alsa_device(dev: str) -> str:
    d = dev.strip()
    if not d or len(d) > 64 or not ALSA_DEV_RE.match(d):
        raise ValueError(f"Invalid ALSA device {dev} (expected hw:<card>[,<dev>]).")
    return d


def _validate_sr(sr: int) -> int:
    if sr not in VALID_SAMPLE_RATES:
        raise ValueError(f"Invalid sample rate {sr} (expected 44100|48000|88200|96000).")
    return sr


def _clamp_trim(val: float) -> float:
    if not math.isfinite(val):
        raise ValueError("Trim value must be finite.")
    if val < -24.0 or val > 24.0:
        raise ValueError(f"Trim {val} dB out of range [-24.0, +24.0].")
    return round(float(val), 2)


def _check_nic_carrier(sys_root: Path, net_cfg: Dict[str, str]) -> Tuple[str, bool]:
    nic = net_cfg.get("OLMS_NET_AUDIO_NIC", "").strip()
    if not nic:
        return "", False
    carrier_file = sys_root / "class" / "net" / nic / "carrier"
    if not carrier_file.is_file():
        return nic, False
    try:
        return nic, carrier_file.read_text(encoding="utf-8").strip() == "1"
    except Exception:
        return nic, False


def _detect_local_cards(p: Dict[str, Path]) -> List[Dict[str, Any]]:
    script = p["audio_detect"]
    if not script.is_file():
        return []
    env = os.environ.copy()
    env["OLMS_PROC_ROOT"] = str(p["proc_root"])
    env["OLMS_SYS_ROOT"] = str(p["sys_root"])
    try:
        out = subprocess.check_output(
            [sys.executable, str(script), "list", "--json"],
            env=env,
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=5,
        )
        raw = json.loads(out)
        if not isinstance(raw, list):
            return []
    except Exception:
        return []

    cards: List[Dict[str, Any]] = []
    for item in raw:
        if not isinstance(item, dict):
            continue
        drv = str(item.get("driver", "")).lower()
        name = str(item.get("name", ""))
        if "hda" in drv or "loopback" in drv or "ravenna" in name.lower() or "ravenna" in drv:
            continue
        card_num = item.get("card")
        if card_num is None:
            continue
        cards.append({
            "card": int(card_num),
            "alsa_device": f"hw:{int(card_num)},0",
            "bus_type": str(item.get("bus", "unknown")),
            "display_name": name or f"ALSA Card {card_num}",
            "driver": str(item.get("driver", "")),
            "id": str(item.get("id", "")),
            "channels_in": int(item.get("capture_ch", 0) or 0),
            "channels_out": int(item.get("playback_ch", 0) or 0),
            "lab_certified": bool(item.get("certified_in_lab", False)),
            "warnings": list(item.get("warnings", []) or []),
        })
    return cards


def _effective_redundancy(configured: str, eff_mode: str) -> Dict[str, Any]:
    cfg_m = (configured or "off").strip().lower()
    local_active = eff_mode in ("local_only", "hybrid_aoip_primary", "hybrid_local_primary")
    if local_active and cfg_m in ("primary", "standby"):
        eff = "state-primary" if cfg_m == "primary" else "state-standby"
        return {
            "configured_mode": cfg_m,
            "effective_mode": eff,
            "demoted": True,
            "audio_failover": False,
            "reason": DEMOTION_REASON,
        }
    return {
        "configured_mode": cfg_m,
        "effective_mode": cfg_m,
        "demoted": False,
        "audio_failover": (cfg_m in ("primary", "standby") and not local_active),
        "reason": "" if not local_active else "local_io_no_auto_failover",
    }


def _slot_runtime_list(
    conf: Dict[str, Any],
    eff_mode: str,
    primary_card: Optional[Dict[str, Any]],
    prev_slots_rt: Dict[int, Dict[str, Any]],
) -> Tuple[List[Dict[str, Any]], List[int]]:
    slots_rt: List[Dict[str, Any]] = []
    overflow: List[int] = []
    max_in = int(primary_card.get("channels_in", 0)) if primary_card else 0
    max_out = int(primary_card.get("channels_out", 0)) if primary_card else 0

    for slot in conf.get("slots", []):
        sid = int(slot.get("slot_id", 0))
        if sid < 1 or sid > 32:
            continue
        transport = str(slot.get("transport", "aoip"))
        cap = [int(c) for c in slot.get("capture_ch", []) if isinstance(c, int)]
        play = [int(c) for c in slot.get("playback_ch", []) if isinstance(c, int)]
        bypassed = bool(slot.get("bypass", False))
        effective_transport = "local" if eff_mode == "local_only" else transport

        status = "active"
        if bypassed:
            status = "bypassed"
        if effective_transport == "local":
            if not primary_card:
                status = "unpatched_overflow"
                overflow.append(sid)
            elif (cap and max(cap) > max_in) or (play and max(play) > max_out):
                status = "unpatched_overflow"
                overflow.append(sid)

        prev = prev_slots_rt.get(sid, {})
        slots_rt.append({
            "slot_id": sid,
            "label": str(slot.get("label", f"Slot {sid}")),
            "transport": effective_transport,
            "insert_role": str(slot.get("insert_role", "serial_insert")),
            "nominal_level": str(slot.get("nominal_level", "digital" if effective_transport == "aoip" else "+4dBu")),
            "in_trim_db": float(slot.get("in_trim_db", 0.0)),
            "out_trim_db": float(slot.get("out_trim_db", 0.0)),
            "polarity_invert": bool(slot.get("polarity_invert", False)),
            "pdc_group": slot.get("pdc_group"),
            "bypass": bypassed,
            "status": status,
            "auto_failover": (effective_transport == "aoip" and eff_mode == "aoip_only"),
            "measured_rtl_ms": prev.get("measured_rtl_ms"),
            "air_distance_m": prev.get("air_distance_m"),
            "unity_delta_db": prev.get("unity_delta_db"),
            "polarity_inverted_detected": prev.get("polarity_inverted_detected", False),
            "tip_ring_swap_warning": bool(prev.get("tip_ring_swap_warning", False)),
            "hum_50_60hz_warning": bool(prev.get("hum_50_60hz_warning", False)),
            "latency_warning": bool(prev.get("latency_warning", False)),
        })
    return slots_rt, overflow


def _osc_pad(data: bytes) -> bytes:
    rem = len(data) % 4
    return data if rem == 0 else data + b"\x00" * (4 - rem)


def _send_osc_udp(port: int, address: str, typetag: str, args: List[Any]) -> None:
    if port <= 0:
        return
    pkt = _osc_pad(address.encode("ascii") + b"\x00")
    pkt += _osc_pad(("," + typetag).encode("ascii") + b"\x00")
    for t, val in zip(typetag, args):
        if t == "i":
            pkt += struct.pack(">i", int(val))
        elif t == "f":
            pkt += struct.pack(">f", float(val))
        elif t == "s":
            pkt += _osc_pad(str(val).encode("utf-8") + b"\x00")
    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.settimeout(0.05)
        sock.sendto(pkt, ("127.0.0.1", port))
        sock.close()
    except Exception:
        pass


def build_and_write_runtime_status(write_file: bool = True) -> Dict[str, Any]:
    p = _paths()
    net_cfg = _load_shell_conf(p["net_conf"])
    raw_role = net_cfg.get("OLMS_NET_NODE_ROLE", "")
    conf = _load_json(p["conf"], {})
    if not conf:
        conf = _default_conf(raw_role if raw_role in SLAVE_ROLES else "plugin-rack")
    host_role = _validate_host_role(str(conf.get("host_role", raw_role or "plugin-rack")))

    show_locked = _is_show_mode(p["olms_status"])
    audio_nic, aoip_link_up = _check_nic_carrier(p["sys_root"], net_cfg)
    detected_cards = _detect_local_cards(p)

    configured_mode = str(conf.get("host_io_mode", "aoip_only"))
    if configured_mode not in CANONICAL_MODES:
        configured_mode = "aoip_only"

    assigned_devs = {str(d.get("alsa_device", "")) for d in conf.get("local_devices", []) if isinstance(d, dict)}
    primary_dev_cfg = conf.get("local_devices", [{}])[0] if conf.get("local_devices") else {}
    primary_dev_name = str(primary_dev_cfg.get("alsa_device", ""))

    primary_card: Optional[Dict[str, Any]] = None
    if primary_dev_name:
        for c in detected_cards:
            if c["alsa_device"] == primary_dev_name:
                primary_card = c
                break
    if primary_card is None and detected_cards:
        primary_card = detected_cards[0]

    # Link-Aware Auto-Search Rule (ADR-016):
    #   Uncabled AoIP (Link: no) outside SHOW MODE -> auto-search local soundcard -> local_only
    eff_mode = configured_mode
    auto_fallback_local = False
    fallback_reason = ""
    if not show_locked and not aoip_link_up and configured_mode in ("aoip_only", "hybrid_aoip_primary", "hybrid_local_primary"):
        if detected_cards:
            eff_mode = "local_only"
            auto_fallback_local = True
            fallback_reason = "aoip_nic_uncabled_auto_local"

    # Hot-plug safety: NEVER surface hot-add assignment banners during SHOW MODE.
    hotplug_suppressed = False
    enriched_cards: List[Dict[str, Any]] = []
    for c in detected_cards:
        is_new = c["alsa_device"] not in assigned_devs
        if show_locked and is_new:
            hotplug_suppressed = True
            is_new = False
        cc = dict(c)
        cc["new_unassigned"] = is_new and (eff_mode == "aoip_only" or configured_mode == "aoip_only")
        enriched_cards.append(cc)

    # Effective clock, sample rate, transport & ASRC paths
    fixed_sr = int(conf.get("fixed_sample_rate", 48000) or 48000)
    if fixed_sr not in VALID_SAMPLE_RATES:
        fixed_sr = 48000
    hw_clock_synced = bool(primary_dev_cfg.get("hw_clock_synced", False))

    if eff_mode == "local_only":
        clock_owner = "local"
        eff_sr = fixed_sr
        sr_policy = "fixed"
        eff_aoip_transport = "paused"
        asrc_paths: List[Dict[str, Any]] = []
    elif eff_mode == "hybrid_aoip_primary":
        clock_owner = "aoip"
        eff_sr = fixed_sr
        sr_policy = str(conf.get("sample_rate_policy", "fixed"))
        eff_aoip_transport = str(conf.get("aoip_transport", "netjack2"))
        asrc_paths = [] if hw_clock_synced else [{
            "leg": "local_soundcard",
            "tool": "zita-a2j/zita-j2a -Q 48",
            "est_latency_ms": 3.0,
            "reason": "local_card_not_hw_clock_synced",
        }]
    elif eff_mode == "hybrid_local_primary":
        clock_owner = "local"
        eff_sr = fixed_sr
        sr_policy = "fixed"
        # ADR-015: dsp-node switching to local clock uses zita-njbridge for independent survival.
        eff_aoip_transport = "zita-njbridge" if host_role == "dsp-node" else str(conf.get("aoip_transport", "zita-njbridge"))
        asrc_paths = [{
            "leg": "aoip_bridge",
            "tool": eff_aoip_transport,
            "est_latency_ms": 8.2 if eff_aoip_transport == "zita-njbridge" else 3.0,
            "reason": "independent_local_clock_survival",
        }]
    else:
        clock_owner = "aoip"
        eff_sr = fixed_sr
        sr_policy = str(conf.get("sample_rate_policy", "auto_follow"))
        eff_aoip_transport = str(conf.get("aoip_transport", "netjack2"))
        asrc_paths = []

    redundancy = _effective_redundancy(net_cfg.get("OLMS_NET_REDUNDANCY_MODE", "off"), eff_mode)

    prev_status = _load_json(p["status"], {})
    prev_slots_rt = {
        int(s["slot_id"]): s for s in prev_status.get("slots", [])
        if isinstance(s, dict) and "slot_id" in s
    }
    slots_rt, overflow = _slot_runtime_list(conf, eff_mode, primary_card, prev_slots_rt)

    # Pre-show traffic-light gate
    remediations: List[str] = []
    gate = "GREEN"
    if not aoip_link_up and not detected_cards:
        gate = "RED"
        remediations.append("no_aoip_link_and_no_local_soundcard")
    elif auto_fallback_local:
        gate = "YELLOW"
        remediations.append("aoip_uncabled_using_local_soundcard")
    elif eff_mode in ("hybrid_aoip_primary", "hybrid_local_primary") and not aoip_link_up:
        gate = "YELLOW"
        remediations.append("aoip_link_down_in_hybrid_mode")
    if eff_mode in ("local_only", "hybrid_aoip_primary", "hybrid_local_primary") and not primary_card:
        gate = "RED"
        remediations.append("configured_local_soundcard_missing")
    if overflow:
        if gate == "GREEN":
            gate = "YELLOW"
        remediations.append(f"unpatched_overflow_slots:{','.join(str(x) for x in overflow)}")
    if any(s["tip_ring_swap_warning"] for s in slots_rt):
        gate = "RED"
        remediations.append("analog_loop_open_or_tip_ring_swap")
    if any(s["hum_50_60hz_warning"] or s["latency_warning"] for s in slots_rt) and gate == "GREEN":
        gate = "YELLOW"
        remediations.append("analog_calibration_warning_check_slots")

    status = {
        "schema_version": 1,
        "updated_at": _utc_now(),
        "host_role": host_role,
        "configured_mode": configured_mode,
        "active_mode": eff_mode,
        "show_mode_locked": show_locked,
        "hotplug_suppressed": hotplug_suppressed,
        "aoip_nic": audio_nic,
        "aoip_link_up": aoip_link_up,
        "auto_fallback_local": auto_fallback_local,
        "fallback_reason": fallback_reason,
        "active_local_device": primary_card["alsa_device"] if (primary_card and eff_mode != "aoip_only") else "",
        "detected_local_devices": enriched_cards,
        "active_clock": {
            "owner": clock_owner,
            "sample_rate": eff_sr,
            "sample_rate_policy": sr_policy,
            "buffer_config": f"{conf.get('buffer_frames', 64)}:{conf.get('buffer_periods', 3)}",
            "hw_clock_synced": hw_clock_synced,
            "aoip_transport": eff_aoip_transport,
        },
        "asrc_paths": asrc_paths,
        "redundancy": redundancy,
        "slots": slots_rt,
        "unpatched_overflow_slots": overflow,
        "saved_profiles": sorted(list(conf.get("saved_profiles", {}).keys())),
        "revert_aoip_available": "aoip_default" in conf.get("saved_profiles", {}),
        "gate": gate,
        "remediations": remediations,
    }
    if write_file:
        _atomic_write_json(p["status"], status)
    return status


def _goertzel_dbfs(samples: List[float], sr: int, freq_hz: float) -> float:
    n = len(samples)
    if n < 16:
        return -120.0
    k = int(round((n * freq_hz) / sr))
    w = (2.0 * math.pi * k) / n
    coeff = 2.0 * math.cos(w)
    s_prev = 0.0
    s_prev2 = 0.0
    for x in samples:
        s = x + coeff * s_prev - s_prev2
        s_prev2 = s_prev
        s_prev = s
    power = s_prev2 * s_prev2 + s_prev * s_prev - coeff * s_prev * s_prev2
    mag = math.sqrt(max(power, 0.0)) * (2.0 / n)
    return -120.0 if mag <= 1e-6 else 20.0 * math.log10(mag)


def analyze_loopback_buffer(
    ref_samples: List[float],
    ret_samples: List[float],
    sr: int,
    insert_role: str = "serial_insert",
    silence_samples: Optional[List[float]] = None,
) -> Dict[str, Any]:
    """Pure-Python loopback ping, unity gain, polarity, RTL & 50/60 Hz hum analyzer."""
    ref_rms = math.sqrt(sum(x * x for x in ref_samples) / max(len(ref_samples), 1))
    ret_rms = math.sqrt(sum(x * x for x in ret_samples) / max(len(ret_samples), 1))
    ret_dbfs = -120.0 if ret_rms <= 1e-6 else 20.0 * math.log10(ret_rms)
    ref_dbfs = -120.0 if ref_rms <= 1e-6 else 20.0 * math.log10(ref_rms)

    tip_ring_swap_warning = ret_dbfs < -45.0
    hum_warning = False
    hum_peak_dbfs = -120.0
    if silence_samples and len(silence_samples) >= 64:
        hum_levels = [_goertzel_dbfs(silence_samples, sr, f) for f in (50.0, 60.0, 100.0, 120.0)]
        hum_peak_dbfs = max(hum_levels)
        hum_warning = hum_peak_dbfs > -55.0

    if tip_ring_swap_warning:
        return {
            "tip_ring_swap_warning": True,
            "unity_delta_db": None,
            "recommended_out_trim_db": 0.0,
            "polarity_inverted_detected": False,
            "measured_lag_samples": None,
            "measured_rtl_ms": None,
            "air_distance_m": None,
            "latency_warning": False,
            "hum_50_60hz_warning": hum_warning,
            "hum_peak_dbfs": round(hum_peak_dbfs, 2),
        }

    # Bounded cross-correlation up to 30 ms lag to detect exact sample offset & polarity.
    max_lag = min(int(sr * 0.030), max(0, len(ret_samples) - len(ref_samples)))
    best_lag = 0
    best_abs = -1.0
    best_signed = 0.0
    n_ref = len(ref_samples)
    for lag in range(max_lag + 1):
        acc = 0.0
        for i in range(n_ref):
            acc += ref_samples[i] * ret_samples[lag + i]
        if abs(acc) > best_abs:
            best_abs = abs(acc)
            best_lag = lag
            best_signed = acc

    aligned = ret_samples[best_lag:best_lag + n_ref]
    aligned_rms = math.sqrt(sum(x * x for x in aligned) / max(len(aligned), 1))
    aligned_dbfs = -120.0 if aligned_rms <= 1e-6 else 20.0 * math.log10(aligned_rms)
    unity_delta_db = aligned_dbfs - ref_dbfs
    rec_trim = max(-24.0, min(24.0, round(-unity_delta_db, 2)))
    rtl_ms = round((best_lag * 1000.0) / float(sr), 3)
    air_m = round(rtl_ms * 0.340, 3)
    limit_ms = 15.0 if insert_role == "parallel_fx" else 6.0

    return {
        "tip_ring_swap_warning": False,
        "unity_delta_db": round(unity_delta_db, 2),
        "recommended_out_trim_db": rec_trim,
        "polarity_inverted_detected": best_signed < 0.0,
        "measured_lag_samples": best_lag,
        "measured_rtl_ms": rtl_ms,
        "air_distance_m": air_m,
        "latency_warning": rtl_ms > limit_ms,
        "hum_50_60hz_warning": hum_warning,
        "hum_peak_dbfs": round(hum_peak_dbfs, 2),
    }


def _auto_map_slots_to_local(conf: Dict[str, Any], max_ch: int) -> None:
    next_ch = 1
    for slot in conf.get("slots", []):
        fmt = str(slot.get("format", "mono"))
        width = 2 if fmt == "stereo" else 1
        slot["capture_ch"] = list(range(next_ch, next_ch + width))
        slot["playback_ch"] = list(range(next_ch, next_ch + width))
        slot["transport"] = "local"
        next_ch += width


def cmd_status(args: argparse.Namespace) -> int:
    st = build_and_write_runtime_status(write_file=True)
    if args.json:
        print(json.dumps(st, indent=2))
        return 0
    clk = st["active_clock"]
    red = st["redundancy"]
    print(f"OLMS Slave-Host Rack I/O [ADR-016] — {st['gate']}")
    print(f"  host_role    : {st['host_role']} | show_mode_locked={st['show_mode_locked']}")
    print(f"  mode         : active={st['active_mode']} (configured={st['configured_mode']})")
    print(f"  aoip_link    : nic={st['aoip_nic'] or 'unset'} up={st['aoip_link_up']} auto_fallback_local={st['auto_fallback_local']}")
    print(f"  local_device : {st['active_local_device'] or 'none'} (detected={len(st['detected_local_devices'])})")
    print(f"  clock        : owner={clk['owner']} sr={clk['sample_rate']} Hz ({clk['sample_rate_policy']}) transport={clk['aoip_transport']}")
    print(f"  asrc_paths   : {len(st['asrc_paths'])}")
    print(f"  redundancy   : {red['effective_mode']} (configured={red['configured_mode']}, demoted={red['demoted']}, audio_failover={red['audio_failover']})")
    print(f"  slots        : {len(st['slots'])} total, overflow={st['unpatched_overflow_slots']}")
    if st["remediations"]:
        print(f"  remediations : {', '.join(st['remediations'])}")
    return 0


def cmd_resolve(args: argparse.Namespace) -> int:
    st = build_and_write_runtime_status(write_file=True)
    eff_mode = st["active_mode"]
    backend = "alsa" if eff_mode in ("local_only", "hybrid_local_primary") else "net"
    device = st["active_local_device"] or "none"
    sr = st["active_clock"]["sample_rate"]
    if args.json:
        print(json.dumps({"backend": backend, "device": device, "sample_rate": sr, "mode": eff_mode, "gate": st["gate"]}))
    else:
        print(f"BACKEND={backend} DEVICE={device} SR={sr} MODE={eff_mode}")
    return 0


def cmd_mode(args: argparse.Namespace) -> int:
    p = _paths()
    if _is_show_mode(p["olms_status"]):
        print("LOCKED_IN_SHOW_MODE: Rack I/O mode changes are permitted in CONFIG MODE only.", file=sys.stderr)
        return 2

    target_mode = _validate_mode(args.target_mode)
    net_cfg = _load_shell_conf(p["net_conf"])
    conf = _load_json(p["conf"], {}) or _default_conf(net_cfg.get("OLMS_NET_NODE_ROLE", "plugin-rack"))
    role = _validate_host_role(args.role or str(conf.get("host_role", net_cfg.get("OLMS_NET_NODE_ROLE", "plugin-rack"))))
    conf["host_role"] = role

    if args.sr is not None:
        conf["fixed_sample_rate"] = _validate_sr(int(args.sr))
    elif target_mode == "local_only" and int(conf.get("fixed_sample_rate", 48000)) not in VALID_SAMPLE_RATES:
        conf["fixed_sample_rate"] = 48000

    # Save previous AoIP config snapshot before switching away from aoip_only.
    profiles = conf.setdefault("saved_profiles", {})
    if conf.get("host_io_mode") == "aoip_only" and target_mode != "aoip_only":
        profiles["aoip_default"] = {
            "host_io_mode": "aoip_only",
            "clock_owner": "aoip",
            "sample_rate_policy": conf.get("sample_rate_policy", "auto_follow"),
            "fixed_sample_rate": conf.get("fixed_sample_rate", 48000),
            "aoip_transport": conf.get("aoip_transport", "netjack2"),
            "slots": json.loads(json.dumps(conf.get("slots", []))),
            "updated_at": _utc_now(),
        }

    detected = _detect_local_cards(p)
    dev_str = _validate_alsa_device(args.device) if args.device else ""
    if target_mode in ("local_only", "hybrid_aoip_primary", "hybrid_local_primary"):
        chosen = None
        if dev_str:
            for c in detected:
                if c["alsa_device"] == dev_str:
                    chosen = c
                    break
            if chosen is None:
                chosen = {"alsa_device": dev_str, "bus_type": "unknown", "display_name": dev_str, "channels_in": 0, "channels_out": 0}
        elif detected:
            chosen = detected[0]
        if chosen:
            conf["local_devices"] = [{
                "id": "primary_local",
                "alsa_device": chosen["alsa_device"],
                "bus_type": chosen.get("bus_type", "unknown"),
                "display_name": chosen.get("display_name", chosen["alsa_device"]),
                "hw_clock_synced": bool(args.hw_clock_synced),
                "channels_in": int(chosen.get("channels_in", 0)),
                "channels_out": int(chosen.get("channels_out", 0)),
            }]
        if target_mode == "local_only" and args.replace:
            max_ch = int(chosen.get("channels_in", 0)) if chosen else 0
            _auto_map_slots_to_local(conf, max_ch)

    conf["host_io_mode"] = target_mode
    if target_mode == "aoip_only":
        conf["local_card_role"] = "none"
        conf["clock_owner"] = "aoip"
        conf["sample_rate_policy"] = "auto_follow"
    elif target_mode == "local_only":
        conf["local_card_role"] = "replace"
        conf["clock_owner"] = "local"
        conf["sample_rate_policy"] = "fixed"
    elif target_mode == "hybrid_aoip_primary":
        conf["local_card_role"] = "integrate"
        conf["clock_owner"] = "aoip"
        conf["sample_rate_policy"] = "fixed"
    elif target_mode == "hybrid_local_primary":
        conf["local_card_role"] = "integrate"
        conf["clock_owner"] = "local"
        conf["sample_rate_policy"] = "fixed"
        if role == "dsp-node":
            conf["aoip_transport"] = "zita-njbridge"

    if args.profile_name:
        if not IDENT_RE.match(args.profile_name):
            raise ValueError("Invalid --profile-name.")
        profiles[args.profile_name] = {
            "host_io_mode": target_mode,
            "fixed_sample_rate": conf["fixed_sample_rate"],
            "updated_at": _utc_now(),
        }

    _atomic_write_json(p["conf"], conf)
    st = build_and_write_runtime_status(write_file=True)
    print(json.dumps({"ok": True, "mode": st["active_mode"], "configured_mode": target_mode, "redundancy": st["redundancy"], "overflow_slots": st["unpatched_overflow_slots"]}))
    return 0


def cmd_revert_aoip(args: argparse.Namespace) -> int:
    p = _paths()
    if _is_show_mode(p["olms_status"]):
        print("LOCKED_IN_SHOW_MODE: revert-aoip is permitted in CONFIG MODE only.", file=sys.stderr)
        return 2
    conf = _load_json(p["conf"], {})
    if not conf:
        print("ERROR: rack-io.json not found.", file=sys.stderr)
        return 1
    _validate_host_role(str(conf.get("host_role", "plugin-rack")))
    saved = conf.get("saved_profiles", {}).get("aoip_default")
    if not isinstance(saved, dict):
        print("ERROR: no saved aoip_default profile available to revert.", file=sys.stderr)
        return 1
    conf["host_io_mode"] = "aoip_only"
    conf["local_card_role"] = "none"
    conf["clock_owner"] = "aoip"
    conf["sample_rate_policy"] = str(saved.get("sample_rate_policy", "auto_follow"))
    conf["aoip_transport"] = str(saved.get("aoip_transport", "netjack2"))
    if "slots" in saved and isinstance(saved["slots"], list):
        conf["slots"] = saved["slots"]
    _atomic_write_json(p["conf"], conf)
    st = build_and_write_runtime_status(write_file=True)
    print(json.dumps({"ok": True, "reverted": True, "mode": st["active_mode"], "slots": len(st["slots"])}))
    return 0


def cmd_slot(args: argparse.Namespace) -> int:
    p = _paths()
    slot_id = int(args.slot_id)
    if slot_id < 1 or slot_id > 32:
        raise ValueError("slot_id must be 1..32.")

    structural = any(
        x is not None for x in (
            args.transport, args.insert_role, args.capture_ch, args.playback_ch, args.pdc_group, args.nominal, args.label
        )
    )
    if structural and _is_show_mode(p["olms_status"]):
        print("LOCKED_IN_SHOW_MODE: structural slot routing edits are permitted in CONFIG MODE only.", file=sys.stderr)
        return 2

    conf = _load_json(p["conf"], {}) or _default_conf("plugin-rack")
    _validate_host_role(str(conf.get("host_role", "plugin-rack")))

    slots = conf.setdefault("slots", [])
    slot = None
    for s in slots:
        if int(s.get("slot_id", 0)) == slot_id:
            slot = s
            break
    if slot is None:
        slot = {
            "slot_id": slot_id,
            "label": f"Slot {slot_id}",
            "transport": "local" if conf.get("host_io_mode") == "local_only" else "aoip",
            "insert_role": "serial_insert",
            "nominal_level": "+4dBu",
            "capture_ch": [slot_id],
            "playback_ch": [slot_id],
            "in_trim_db": 0.0,
            "out_trim_db": 0.0,
            "polarity_invert": False,
            "pdc_group": None,
            "bypass": False,
        }
        slots.append(slot)

    # Structural updates (CONFIG MODE only)
    if args.label is not None:
        slot["label"] = args.label[:64]
    if args.transport is not None:
        if args.transport not in VALID_TRANSPORTS:
            raise ValueError(f"Invalid transport {args.transport}.")
        slot["transport"] = args.transport
    if args.insert_role is not None:
        if args.insert_role not in VALID_INSERT_ROLES:
            raise ValueError(f"Invalid insert_role {args.insert_role}.")
        slot["insert_role"] = args.insert_role
    if args.nominal is not None:
        if args.nominal not in VALID_NOMINAL_LEVELS:
            raise ValueError(f"Invalid nominal_level {args.nominal}.")
        slot["nominal_level"] = args.nominal
    if args.capture_ch is not None:
        slot["capture_ch"] = [int(x) for x in args.capture_ch.split(",") if x.strip()]
    if args.playback_ch is not None:
        slot["playback_ch"] = [int(x) for x in args.playback_ch.split(",") if x.strip()]
    if args.pdc_group is not None:
        slot["pdc_group"] = None if args.pdc_group in ("", "none", "0") else int(args.pdc_group)

    # Live-safe updates (allowed in SHOW MODE)
    osc_port = int(os.environ.get("OLMS_RACK_OSC_PORT", "8098") or "8098")
    if args.in_trim is not None:
        slot["in_trim_db"] = _clamp_trim(float(args.in_trim))
    if args.out_trim is not None:
        slot["out_trim_db"] = _clamp_trim(float(args.out_trim))
    if args.in_trim is not None or args.out_trim is not None:
        _send_osc_udp(osc_port, "/olms/rack/trim", "iff", [slot_id, slot["in_trim_db"], slot["out_trim_db"]])
    if args.polarity is not None:
        pol = args.polarity.lower() in ("1", "true", "yes", "on", "invert")
        slot["polarity_invert"] = pol
        _send_osc_udp(osc_port, "/olms/rack/polarity", "ii", [slot_id, 1 if pol else 0])
    if args.bypass is not None:
        byp = args.bypass.lower() in ("1", "true", "yes", "on")
        slot["bypass"] = byp
        _send_osc_udp(osc_port, "/olms/rack/bypass", "ii", [slot_id, 1 if byp else 0])

    _atomic_write_json(p["conf"], conf)
    build_and_write_runtime_status(write_file=True)
    print(json.dumps({"ok": True, "slot": slot}))
    return 0


def cmd_calibrate_slot(args: argparse.Namespace) -> int:
    p = _paths()
    if _is_show_mode(p["olms_status"]):
        print("LOCKED_IN_SHOW_MODE: loopback calibration is permitted in CONFIG MODE only.", file=sys.stderr)
        return 2
    slot_id = int(args.slot_id)
    if slot_id < 1 or slot_id > 32:
        raise ValueError("slot_id must be 1..32.")

    conf = _load_json(p["conf"], {}) or _default_conf("plugin-rack")
    _validate_host_role(str(conf.get("host_role", "plugin-rack")))
    slot_cfg = next((s for s in conf.get("slots", []) if int(s.get("slot_id", 0)) == slot_id), None)
    insert_role = str(slot_cfg.get("insert_role", "serial_insert")) if slot_cfg else "serial_insert"
    sr = int(conf.get("fixed_sample_rate", 48000) or 48000)

    if args.test_signal:
        sig = json.loads(Path(args.test_signal).read_text(encoding="utf-8"))
        sr = int(sig.get("sample_rate", sr))
        res = analyze_loopback_buffer(
            sig["ref_samples"],
            sig["ret_samples"],
            sr,
            insert_role=str(sig.get("insert_role", insert_role)),
            silence_samples=sig.get("silence_samples"),
        )
    else:
        # Without explicit test buffer or live loopback capture device, report unmeasured cleanly.
        res = {
            "tip_ring_swap_warning": False,
            "unity_delta_db": 0.0,
            "recommended_out_trim_db": 0.0,
            "polarity_inverted_detected": False,
            "measured_lag_samples": None,
            "measured_rtl_ms": None,
            "air_distance_m": None,
            "latency_warning": False,
            "hum_50_60hz_warning": False,
            "hum_peak_dbfs": -120.0,
            "note": "No --test-signal provided and live loopback probe requires physical patch cable.",
        }

    if args.apply_unity and slot_cfg is not None and not res["tip_ring_swap_warning"]:
        slot_cfg["out_trim_db"] = _clamp_trim(float(res["recommended_out_trim_db"]))
        _atomic_write_json(p["conf"], conf)
        osc_port = int(os.environ.get("OLMS_RACK_OSC_PORT", "8098") or "8098")
        _send_osc_udp(osc_port, "/olms/rack/trim", "iff", [slot_id, slot_cfg.get("in_trim_db", 0.0), slot_cfg["out_trim_db"]])

    st = build_and_write_runtime_status(write_file=False)
    for srt in st["slots"]:
        if int(srt["slot_id"]) == slot_id:
            srt["measured_rtl_ms"] = res["measured_rtl_ms"]
            srt["air_distance_m"] = res["air_distance_m"]
            srt["unity_delta_db"] = res["unity_delta_db"]
            srt["polarity_inverted_detected"] = res["polarity_inverted_detected"]
            srt["tip_ring_swap_warning"] = res["tip_ring_swap_warning"]
            srt["hum_50_60hz_warning"] = res["hum_50_60hz_warning"]
            srt["latency_warning"] = res["latency_warning"]
    _atomic_write_json(p["status"], st)
    print(json.dumps({"ok": True, "slot_id": slot_id, "calibration": res}))
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="OLMS Slave-Host Rack I/O Manager (ADR-016)")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_st = sub.add_parser("status", help="Show Rack I/O status and write /run/olms/rack-io.json")
    p_st.add_argument("--json", action="store_true")

    p_pr = sub.add_parser("probe", help="Re-scan AoIP link and local soundcards")
    p_pr.add_argument("--json", action="store_true")

    p_rs = sub.add_parser("resolve", help="Resolve backend/device/SR for slave launchers")
    p_rs.add_argument("--json", action="store_true")

    p_md = sub.add_parser("mode", help="Set slave-host I/O mode (CONFIG MODE only)")
    p_md.add_argument("target_mode")
    p_md.add_argument("--role", default="")
    p_md.add_argument("--device", default="")
    p_md.add_argument("--sr", type=int, default=None)
    p_md.add_argument("--replace", action="store_true")
    p_md.add_argument("--integrate", action="store_true")
    p_md.add_argument("--hw-clock-synced", action="store_true")
    p_md.add_argument("--profile-name", default="")

    p_rv = sub.add_parser("revert-aoip", help="Revert to saved aoip_default profile (CONFIG MODE only)")
    p_rv.add_argument("--json", action="store_true")

    p_sl = sub.add_parser("slot", help="Update slot trim/polarity/bypass (live-safe) or routing (CONFIG only)")
    p_sl.add_argument("slot_id", type=int)
    p_sl.add_argument("--label", default=None)
    p_sl.add_argument("--transport", default=None)
    p_sl.add_argument("--insert-role", default=None)
    p_sl.add_argument("--nominal", default=None)
    p_sl.add_argument("--capture-ch", default=None)
    p_sl.add_argument("--playback-ch", default=None)
    p_sl.add_argument("--pdc-group", default=None)
    p_sl.add_argument("--in-trim", type=float, default=None)
    p_sl.add_argument("--out-trim", type=float, default=None)
    p_sl.add_argument("--polarity", default=None)
    p_sl.add_argument("--bypass", default=None)

    p_cal = sub.add_parser("calibrate-slot", help="Run loopback unity/RTL/hum calibration (CONFIG MODE only)")
    p_cal.add_argument("slot_id", type=int)
    p_cal.add_argument("--test-signal", default="")
    p_cal.add_argument("--apply-unity", action="store_true")

    args = parser.parse_args()
    try:
        if args.cmd in ("status", "probe"):
            return cmd_status(args)
        if args.cmd == "resolve":
            return cmd_resolve(args)
        if args.cmd == "mode":
            return cmd_mode(args)
        if args.cmd == "revert-aoip":
            return cmd_revert_aoip(args)
        if args.cmd == "slot":
            return cmd_slot(args)
        if args.cmd == "calibrate-slot":
            return cmd_calibrate_slot(args)
        return 1
    except ValueError as exc:
        msg = str(exc)
        print(f"ERROR: {msg}", file=sys.stderr)
        return 2 if "REJECTED_MASTER_ROLE" in msg else 1


if __name__ == "__main__":
    sys.exit(main())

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

"""Unified Master Clock Source selector & resolver for OLMS Core (P3-01).

IMPORTANT — LAB CERTIFICATION STATUS:
  - local (USB UAC Class-Compliant): Lab-verified on real hardware (LAB-CERTIFIED).
  - ptp-aes67 (hw:RAVENNA / aes67-linux-daemon + pmc), word-clock, hw-bridge,
    native PCIe pro cards, and FireWire (TI OHCI 0x104c): Physical hardware is NOT
    available in the current OLMS lab. These code paths are verified via isolated
    /tmp/ simulations ONLY and are explicitly marked NOT LAB-CERTIFIED until
    validated on real hardware before X-OLMS certification.

Supports environment overrides for isolated /tmp/ testing:
  - OLMS_PROC_ROOT          (default: /proc)
  - OLMS_SYS_ROOT           (default: /sys)
  - OLMS_PMC_BIN            (default: pmc)
  - OLMS_NETWORK_CONF       (default: /etc/olms/network.conf)
  - OLMS_CLOCK_STATUS_FILE  (default: /run/olms/clock.json)
  - OLMS_AUDIO_DETECT_BIN   (default: sibling audio-detect.py or /usr/lib/olms/audio-detect.py)
"""

from __future__ import annotations

import argparse
import datetime
import grp
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

VALID_SOURCES = ("auto", "local", "ptp-aes67", "word-clock", "hw-bridge")
VALID_FALLBACKS = ("local", "strict")
DEVICE_RE = re.compile(r"^hw:[A-Za-z0-9_]+(,[0-9]+)?$")
DEFAULT_TIMEOUT_S = 8
MIN_SET_TIMEOUT_S = 1
MAX_SET_TIMEOUT_S = 12

UNCERTIFIED_PTP_MSG = (
    "NOT LAB-CERTIFIED: external PTPv2/AES67 clock path is simulation-tested only; "
    "validate on physical hardware before X-OLMS certification."
)
UNCERTIFIED_EXT_MSG = (
    "NOT LAB-CERTIFIED: external Word Clock / hardware bridge clock path is "
    "simulation-tested only; validate on physical hardware before X-OLMS certification."
)
UNCERTIFIED_LOCAL_MSG = (
    "NOT LAB-CERTIFIED: selected local interface (PCIe/FireWire) has not been "
    "validated on real lab hardware yet."
)
DEFAULT_UNINIT_MSG = (
    "Master Clock status not initialized yet; external PTPv2/Word-Clock/Bridge "
    "sources are NOT LAB-CERTIFIED."
)


def now_iso() -> str:
    return datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="seconds")


def proc_root() -> Path:
    return Path(os.environ.get("OLMS_PROC_ROOT", "/proc"))


def sys_root() -> Path:
    return Path(os.environ.get("OLMS_SYS_ROOT", "/sys"))


def network_conf_path() -> Path:
    return Path(os.environ.get("OLMS_NETWORK_CONF", "/etc/olms/network.conf"))


def status_file_path() -> Path:
    return Path(os.environ.get("OLMS_CLOCK_STATUS_FILE", "/run/olms/clock.json"))


def audio_detect_path() -> Path | None:
    env_bin = os.environ.get("OLMS_AUDIO_DETECT_BIN", "").strip()
    if env_bin:
        p = Path(env_bin)
        return p if p.is_file() else None
    sibling = Path(__file__).resolve().parent / "audio-detect.py"
    if sibling.is_file():
        return sibling
    installed = Path("/usr/lib/olms/audio-detect.py")
    if installed.is_file():
        return installed
    return None


def resolve_pmc_bin() -> str | None:
    raw = os.environ.get("OLMS_PMC_BIN", "pmc").strip()
    if not raw:
        return None
    if os.sep in raw:
        p = Path(raw)
        return str(p) if p.is_file() and os.access(p, os.X_OK) else None
    return shutil.which(raw)


def validate_device(dev: str) -> bool:
    return bool(dev) and len(dev) <= 64 and bool(DEVICE_RE.fullmatch(dev))


def is_ravenna_card(card: dict[str, Any]) -> bool:
    drv = str(card.get("driver", "")).strip().lower().replace("-", "_")
    cid = str(card.get("id", "")).strip().lower()
    name = str(card.get("name", "")).strip().lower()
    return drv == "mergingravennaalsa" or cid == "ravenna" or "ravenna" in name


def parse_conf_value(raw: str) -> str:
    val = raw.strip()
    if len(val) >= 2 and val[0] == val[-1] and val[0] in ('"', "'"):
        return val[1:-1]
    return val


def load_clock_config() -> dict[str, Any]:
    cfg: dict[str, Any] = {
        "source": "auto",
        "device": "",
        "timeout_s": DEFAULT_TIMEOUT_S,
        "fallback": "local",
    }
    conf = network_conf_path()
    if conf.is_file():
        try:
            for line in conf.read_text(encoding="utf-8", errors="ignore").splitlines():
                s = line.strip()
                if not s or s.startswith("#") or "=" not in s:
                    continue
                k, v = s.split("=", 1)
                key = k.strip()
                val = parse_conf_value(v)
                if key == "OLMS_MASTER_CLOCK_SOURCE" and val in VALID_SOURCES:
                    cfg["source"] = val
                elif key == "OLMS_MASTER_CLOCK_DEVICE":
                    cfg["device"] = val
                elif key == "OLMS_MASTER_CLOCK_TIMEOUT_S":
                    try:
                        parsed = float(val)
                        if parsed >= 0:
                            cfg["timeout_s"] = int(parsed) if parsed.is_integer() else parsed
                    except ValueError:
                        pass
                elif key == "OLMS_MASTER_CLOCK_FALLBACK" and val in VALID_FALLBACKS:
                    cfg["fallback"] = val
        except OSError:
            pass

    # Explicit environment variables override network.conf
    env_src = os.environ.get("OLMS_MASTER_CLOCK_SOURCE")
    if env_src and env_src in VALID_SOURCES:
        cfg["source"] = env_src
    if "OLMS_MASTER_CLOCK_DEVICE" in os.environ:
        cfg["device"] = os.environ["OLMS_MASTER_CLOCK_DEVICE"].strip()
    env_to = os.environ.get("OLMS_MASTER_CLOCK_TIMEOUT_S")
    if env_to:
        try:
            parsed = float(env_to)
            if parsed >= 0:
                cfg["timeout_s"] = int(parsed) if parsed.is_integer() else parsed
        except ValueError:
            pass
    env_fb = os.environ.get("OLMS_MASTER_CLOCK_FALLBACK")
    if env_fb and env_fb in VALID_FALLBACKS:
        cfg["fallback"] = env_fb

    return cfg


def read_asound_cards_map() -> tuple[dict[str, str], dict[str, str]]:
    """Return (card_num -> card_id, lowercase_card_id -> card_num) from OLMS_PROC_ROOT/asound."""
    asound = proc_root() / "asound"
    num_to_id: dict[str, str] = {}
    id_to_num: dict[str, str] = {}
    if not asound.is_dir():
        return num_to_id, id_to_num

    cards_file = asound / "cards"
    if cards_file.is_file():
        try:
            for line in cards_file.read_text(encoding="utf-8", errors="ignore").splitlines():
                m = re.match(r"^\s*(\d+)\s+\[([^\]]+?)\s*\]", line)
                if m:
                    num, cid = m.group(1), m.group(2).strip()
                    num_to_id[num] = cid
                    id_to_num[cid.lower()] = num
        except OSError:
            pass

    for entry in sorted(asound.glob("card*")):
        if not entry.is_dir():
            continue
        suffix = entry.name[4:]
        if not suffix.isdigit():
            continue
        id_file = entry / "id"
        if id_file.is_file():
            try:
                cid = id_file.read_text(encoding="utf-8", errors="ignore").strip()
                if cid:
                    num_to_id[suffix] = cid
                    id_to_num[cid.lower()] = suffix
            except OSError:
                pass
    return num_to_id, id_to_num


def detect_all_audio_cards() -> list[dict[str, Any]]:
    detector = audio_detect_path()
    if detector is not None:
        env = os.environ.copy()
        env["OLMS_PROC_ROOT"] = str(proc_root())
        env["OLMS_SYS_ROOT"] = str(sys_root())
        try:
            res = subprocess.run(
                [sys.executable, str(detector), "list", "--bus", "all", "--json"],
                env=env,
                capture_output=True,
                text=True,
                timeout=5.0,
                check=False,
            )
            if res.returncode == 0 and res.stdout.strip():
                data = json.loads(res.stdout)
                if isinstance(data, list):
                    return data
        except (OSError, subprocess.SubprocessError, json.JSONDecodeError):
            pass

    # Fallback: minimal USB card scan under OLMS_PROC_ROOT/asound
    cards: list[dict[str, Any]] = []
    asound = proc_root() / "asound"
    if not asound.is_dir():
        return cards
    num_to_id, _ = read_asound_cards_map()
    for entry in sorted(asound.glob("card*")):
        if not entry.is_dir() or not (entry / "usbid").is_file():
            continue
        suffix = entry.name[4:]
        if not suffix.isdigit():
            continue
        cid = num_to_id.get(suffix, f"card{suffix}")
        cards.append(
            {
                "card": int(suffix),
                "id": cid,
                "name": cid,
                "bus": "usb",
                "driver": "snd_usb_audio",
                "certified_in_lab": True,
            }
        )
    return sorted(cards, key=lambda c: int(c.get("card", 0)))


def detect_local_cards() -> list[dict[str, Any]]:
    """Return local ALSA cards explicitly excluding hw:RAVENNA / MergingRavennaALSA."""
    return [c for c in detect_all_audio_cards() if not is_ravenna_card(c)]


def detect_ravenna_present(all_cards: list[dict[str, Any]] | None = None) -> bool:
    asound = proc_root() / "asound"
    if asound.is_dir():
        if (asound / "RAVENNA").exists() or (asound / "ravenna").exists():
            return True
        _, id_to_num = read_asound_cards_map()
        if "ravenna" in id_to_num:
            return True
    cards = all_cards if all_cards is not None else detect_all_audio_cards()
    return any(is_ravenna_card(c) for c in cards)


def device_present_in_asound(dev: str) -> bool:
    if not validate_device(dev):
        return False
    target = dev[3:].split(",", 1)[0]
    asound = proc_root() / "asound"
    if not asound.is_dir():
        return False
    if target.isdigit():
        return (asound / f"card{target}").is_dir()
    if (asound / target).exists():
        return True
    _, id_to_num = read_asound_cards_map()
    return target.lower() in id_to_num


def device_matches_ravenna(dev: str, all_cards: list[dict[str, Any]]) -> bool:
    if not validate_device(dev):
        return False
    target = dev[3:].split(",", 1)[0].lower()
    if target == "ravenna":
        return True
    for c in all_cards:
        if is_ravenna_card(c) and (str(c.get("card", "")) == target or str(c.get("id", "")).lower() == target):
            return True
    return False


def match_local_card_for_device(dev: str, local_cards: list[dict[str, Any]]) -> dict[str, Any] | None:
    if not validate_device(dev):
        return None
    target = dev[3:].split(",", 1)[0].lower()
    for c in local_cards:
        if str(c.get("card", "")) == target or str(c.get("id", "")).lower() == target:
            return c
    return None


def probe_pmc_state() -> tuple[bool, str]:
    pmc = resolve_pmc_bin()
    if not pmc:
        return False, "UNAVAILABLE"
    try:
        res = subprocess.run(
            [pmc, "-u", "-b", "0", "GET", "PORT_DATA_SET"],
            capture_output=True,
            text=True,
            timeout=2.0,
            check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return False, "ERROR"
    if res.returncode != 0:
        return False, "NO_RESPONSE"
    out = (res.stdout or "") + "\n" + (res.stderr or "")
    m = re.search(r"\bportState\s+([A-Z_]+)\b", out)
    if not m:
        return False, "UNKNOWN"
    state = m.group(1).strip().upper()
    return (state == "SLAVE"), state


def wait_for_ptp_lock(target_device: str, timeout_s: float) -> tuple[bool, bool, str]:
    """Poll device presence and pmc SLAVE lock up to timeout_s seconds."""
    deadline = time.monotonic() + max(0.0, float(timeout_s))
    last_state = "UNKNOWN"
    dev_ok = False
    while True:
        all_cards = detect_all_audio_cards()
        dev_ok = device_present_in_asound(target_device) or (
            target_device.lower().startswith("hw:ravenna") and detect_ravenna_present(all_cards)
        )
        if dev_ok:
            locked, last_state = probe_pmc_state()
            if locked:
                return True, True, last_state
        if time.monotonic() >= deadline:
            return dev_ok, False, last_state
        remaining = deadline - time.monotonic()
        time.sleep(min(0.25, max(0.02, remaining)))


def write_status_atomic(payload: dict[str, Any]) -> None:
    target = status_file_path()
    try:
        target.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp_name = tempfile.mkstemp(dir=str(target.parent), prefix=f".{target.name}.")
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(payload, fh, indent=2)
            fh.write("\n")
        os.chmod(tmp_name, 0o664)
        if os.geteuid() == 0:
            try:
                audio_gid = grp.getgrnam("audio").gr_gid
                os.chown(tmp_name, -1, audio_gid)
            except (KeyError, OSError):
                pass
        os.replace(tmp_name, target)
    except PermissionError:
        sys.stderr.write(f"[OLMS WARN] Cannot write {target} (permission denied).\n")
    except OSError as exc:
        sys.stderr.write(f"[OLMS WARN] Failed to write {target}: {exc}\n")


def base_status(cfg: dict[str, Any], sample_rate: int, timeout_s: float) -> dict[str, Any]:
    return {
        "configured_source": cfg["source"],
        "configured_device": cfg["device"],
        "fallback_policy": cfg["fallback"],
        "timeout_s": timeout_s,
        "active_source": "none",
        "active_device": "",
        "active_card_name": "",
        "active_bus": "",
        "ptp_locked": False,
        "ptp_port_state": "NONE",
        "ravenna_present": False,
        "fallback_active": False,
        "fallback_reason": "",
        "sample_rate": sample_rate,
        "lab_certified": False,
        "certification_warning": "",
        "updated_at": now_iso(),
    }


def apply_local_card(st: dict[str, Any], card: dict[str, Any], fallback_active: bool, reason: str) -> None:
    st["active_source"] = "local"
    st["active_device"] = f"hw:{card['card']},0"
    st["active_card_name"] = str(card.get("name", ""))
    st["active_bus"] = str(card.get("bus", "unknown"))
    st["fallback_active"] = fallback_active
    st["fallback_reason"] = reason
    certified = bool(card.get("certified_in_lab", False))
    st["lab_certified"] = certified
    if not certified:
        st["certification_warning"] = UNCERTIFIED_LOCAL_MSG
    else:
        st["certification_warning"] = ""


def cmd_list(args: argparse.Namespace) -> int:
    cfg = load_clock_config()
    all_cards = detect_all_audio_cards()
    local_cards = [c for c in all_cards if not is_ravenna_card(c)]
    ravenna_present = detect_ravenna_present(all_cards)
    ptp_locked, ptp_state = probe_pmc_state() if ravenna_present else (False, "NOT_PRESENT")

    candidates: list[dict[str, Any]] = []
    for c in local_cards:
        cert = bool(c.get("certified_in_lab", False))
        candidates.append(
            {
                "source": "local",
                "device": f"hw:{c['card']},0",
                "name": str(c.get("name", "")),
                "bus": str(c.get("bus", "unknown")),
                "driver": str(c.get("driver", "")),
                "available": True,
                "lab_certified": cert,
                "certification_warning": "" if cert else UNCERTIFIED_LOCAL_MSG,
            }
        )

    candidates.append(
        {
            "source": "ptp-aes67",
            "device": cfg["device"] if cfg["source"] == "ptp-aes67" and validate_device(cfg["device"]) else "hw:RAVENNA",
            "name": "PTPv2 / AES67 Grandmaster (hw:RAVENNA)",
            "bus": "aoip",
            "driver": "mergingravennaalsa",
            "available": ravenna_present and ptp_locked,
            "ravenna_present": ravenna_present,
            "ptp_locked": ptp_locked,
            "ptp_port_state": ptp_state,
            "lab_certified": False,
            "certification_warning": UNCERTIFIED_PTP_MSG,
        }
    )

    cfg_dev = cfg["device"]
    if cfg_dev and validate_device(cfg_dev) and not device_matches_ravenna(cfg_dev, all_cards):
        ext_src = cfg["source"] if cfg["source"] in ("word-clock", "hw-bridge") else "hw-bridge"
        candidates.append(
            {
                "source": ext_src,
                "device": cfg_dev,
                "name": f"Configured external clock ({cfg_dev})",
                "bus": "external",
                "driver": "",
                "available": device_present_in_asound(cfg_dev),
                "lab_certified": False,
                "certification_warning": UNCERTIFIED_EXT_MSG,
            }
        )

    if args.json:
        print(json.dumps(candidates, indent=2))
        return 0

    print(
        f"Configured Master Clock: source={cfg['source']} "
        f"device={cfg['device'] or '<auto>'} timeout={cfg['timeout_s']}s fallback={cfg['fallback']}"
    )
    print("Candidate Master Clock sources:")
    for item in candidates:
        cert = "LAB-CERTIFIED" if item["lab_certified"] else "NOT LAB-CERTIFIED"
        avail = "AVAILABLE" if item["available"] else "unavailable"
        extra = ""
        if item["source"] == "ptp-aes67":
            extra = f" | ravenna={item.get('ravenna_present')} ptp={item.get('ptp_port_state')}"
        print(f"  - [{item['source']}] {item['device']} ({item['name']}) | {avail} | {cert}{extra}")
        if item.get("certification_warning"):
            print(f"      WARN: {item['certification_warning']}")
    return 0


def cmd_resolve(args: argparse.Namespace) -> int:
    cfg = load_clock_config()
    timeout_s = float(args.timeout) if args.timeout is not None else float(cfg["timeout_s"])
    sample_rate = int(args.sample_rate)
    st = base_status(cfg, sample_rate, timeout_s)

    all_cards = detect_all_audio_cards()
    local_cards = [c for c in all_cards if not is_ravenna_card(c)]
    ravenna_present = detect_ravenna_present(all_cards)
    st["ravenna_present"] = ravenna_present

    # Operator explicit OLMS_AUDIO_DEVICE override
    if args.override_device is not None and args.override_device.strip():
        override_dev = args.override_device.strip()
        if not validate_device(override_dev):
            sys.stderr.write(f"[OLMS ERROR] Invalid override audio device '{override_dev}'.\n")
            return 1
        st["active_source"] = "override"
        st["active_device"] = override_dev
        matched = match_local_card_for_device(override_dev, local_cards)
        if matched is not None:
            st["active_card_name"] = str(matched.get("name", ""))
            st["active_bus"] = str(matched.get("bus", "unknown"))
            st["lab_certified"] = bool(matched.get("certified_in_lab", False))
            if not st["lab_certified"]:
                st["certification_warning"] = UNCERTIFIED_LOCAL_MSG
        else:
            st["lab_certified"] = False
            st["certification_warning"] = UNCERTIFIED_EXT_MSG
        write_status_atomic(st)
        print(json.dumps(st, indent=2) if args.json else st["active_device"])
        return 0

    src = cfg["source"]
    cfg_dev = cfg["device"]
    fallback_policy = cfg["fallback"]

    if src == "local":
        if not local_cards:
            st["fallback_reason"] = "no_local_card"
            write_status_atomic(st)
            sys.stderr.write("[OLMS ERROR] No local ALSA audio card (USB/PCIe/FireWire) detected.\n")
            return 1
        apply_local_card(st, local_cards[0], fallback_active=False, reason="")
        if not st["lab_certified"]:
            sys.stderr.write(f"[OLMS WARN] {st['certification_warning']}\n")
        write_status_atomic(st)
        print(json.dumps(st, indent=2) if args.json else st["active_device"])
        return 0

    if src == "ptp-aes67":
        target_dev = cfg_dev if validate_device(cfg_dev) else "hw:RAVENNA"
        dev_ok, ptp_locked, ptp_state = wait_for_ptp_lock(target_dev, timeout_s)
        st["ptp_locked"] = ptp_locked
        st["ptp_port_state"] = ptp_state
        st["ravenna_present"] = dev_ok or ravenna_present
        if dev_ok and ptp_locked:
            st["active_source"] = "ptp-aes67"
            st["active_device"] = target_dev
            st["active_card_name"] = "PTPv2 / AES67 Grandmaster"
            st["active_bus"] = "aoip"
            st["lab_certified"] = False
            st["certification_warning"] = UNCERTIFIED_PTP_MSG
            sys.stderr.write(f"[OLMS WARN] {UNCERTIFIED_PTP_MSG}\n")
            write_status_atomic(st)
            print(json.dumps(st, indent=2) if args.json else st["active_device"])
            return 0

        reason = "ravenna_device_missing" if not dev_ok else "ptp_lock_timeout"
        if fallback_policy == "strict":
            st["fallback_reason"] = reason
            st["certification_warning"] = UNCERTIFIED_PTP_MSG
            write_status_atomic(st)
            sys.stderr.write(f"[OLMS ERROR] Strict PTPv2 mode failed ({reason}, state={ptp_state}). Refusing to start JACK.\n")
            return 1
        if not local_cards:
            st["fallback_reason"] = "no_local_card"
            write_status_atomic(st)
            sys.stderr.write(f"[OLMS ERROR] PTPv2 failed ({reason}) and no local ALSA fallback card found.\n")
            return 1
        apply_local_card(st, local_cards[0], fallback_active=True, reason=reason)
        sys.stderr.write(
            f"[OLMS WARN] FALLBACK -> LOCAL ({st['active_device']}): PTPv2 unavailable "
            f"(reason={reason}, state={ptp_state}).\n"
        )
        write_status_atomic(st)
        print(json.dumps(st, indent=2) if args.json else st["active_device"])
        return 0

    if src in ("word-clock", "hw-bridge"):
        if cfg_dev and validate_device(cfg_dev) and device_present_in_asound(cfg_dev):
            st["active_source"] = src
            st["active_device"] = cfg_dev
            st["active_card_name"] = f"External {src} ({cfg_dev})"
            st["active_bus"] = "external"
            st["lab_certified"] = False
            st["certification_warning"] = UNCERTIFIED_EXT_MSG
            sys.stderr.write(f"[OLMS WARN] {UNCERTIFIED_EXT_MSG}\n")
            write_status_atomic(st)
            print(json.dumps(st, indent=2) if args.json else st["active_device"])
            return 0

        reason = "clock_device_missing"
        if fallback_policy == "strict":
            st["fallback_reason"] = reason
            st["certification_warning"] = UNCERTIFIED_EXT_MSG
            write_status_atomic(st)
            sys.stderr.write(f"[OLMS ERROR] Strict {src} mode failed ({reason}: '{cfg_dev}'). Refusing to start JACK.\n")
            return 1
        if not local_cards:
            st["fallback_reason"] = "no_local_card"
            write_status_atomic(st)
            sys.stderr.write(f"[OLMS ERROR] {src} device '{cfg_dev}' missing and no local fallback card found.\n")
            return 1
        apply_local_card(st, local_cards[0], fallback_active=True, reason=reason)
        sys.stderr.write(
            f"[OLMS WARN] FALLBACK -> LOCAL ({st['active_device']}): {src} device '{cfg_dev}' absent.\n"
        )
        write_status_atomic(st)
        print(json.dumps(st, indent=2) if args.json else st["active_device"])
        return 0

    # auto mode:
    # 1) hw:RAVENNA + pmc SLAVE lock (skip polling immediately if hw:RAVENNA is absent -> 0s overhead!)
    ptp_timed_out = False
    if ravenna_present:
        dev_ok, ptp_locked, ptp_state = wait_for_ptp_lock("hw:RAVENNA", timeout_s)
        st["ptp_locked"] = ptp_locked
        st["ptp_port_state"] = ptp_state
        if dev_ok and ptp_locked:
            st["active_source"] = "ptp-aes67"
            st["active_device"] = "hw:RAVENNA"
            st["active_card_name"] = "PTPv2 / AES67 Grandmaster"
            st["active_bus"] = "aoip"
            st["lab_certified"] = False
            st["certification_warning"] = UNCERTIFIED_PTP_MSG
            sys.stderr.write(f"[OLMS WARN] {UNCERTIFIED_PTP_MSG}\n")
            write_status_atomic(st)
            print(json.dumps(st, indent=2) if args.json else st["active_device"])
            return 0
        ptp_timed_out = True

    # 2) Explicit configured hw-bridge / word-clock device if present (and not RAVENNA)
    if (
        cfg_dev
        and validate_device(cfg_dev)
        and not device_matches_ravenna(cfg_dev, all_cards)
        and device_present_in_asound(cfg_dev)
    ):
        st["active_source"] = "hw-bridge"
        st["active_device"] = cfg_dev
        st["active_card_name"] = f"External hw-bridge ({cfg_dev})"
        st["active_bus"] = "external"
        st["fallback_active"] = ptp_timed_out
        st["fallback_reason"] = "ptp_lock_timeout" if ptp_timed_out else ""
        st["lab_certified"] = False
        st["certification_warning"] = UNCERTIFIED_EXT_MSG
        sys.stderr.write(f"[OLMS WARN] {UNCERTIFIED_EXT_MSG}\n")
        write_status_atomic(st)
        print(json.dumps(st, indent=2) if args.json else st["active_device"])
        return 0

    # 3) Primary local ALSA interface (USB / PCIe / FireWire)
    if not local_cards:
        st["fallback_reason"] = "no_local_card"
        write_status_atomic(st)
        sys.stderr.write("[OLMS ERROR] No supported local ALSA audio interface detected.\n")
        return 1

    reason = "ptp_lock_timeout" if ptp_timed_out else ""
    apply_local_card(st, local_cards[0], fallback_active=ptp_timed_out, reason=reason)
    if ptp_timed_out:
        sys.stderr.write(
            f"[OLMS WARN] FALLBACK -> LOCAL ({st['active_device']}): hw:RAVENNA present but PTP not locked "
            f"(state={st['ptp_port_state']}).\n"
        )
    elif not st["lab_certified"]:
        sys.stderr.write(f"[OLMS WARN] {st['certification_warning']}\n")
    write_status_atomic(st)
    print(json.dumps(st, indent=2) if args.json else st["active_device"])
    return 0


def cmd_status(args: argparse.Namespace) -> int:
    cfg = load_clock_config()
    sf = status_file_path()
    data: dict[str, Any] | None = None
    if sf.is_file():
        try:
            loaded = json.loads(sf.read_text(encoding="utf-8"))
            if isinstance(loaded, dict):
                data = loaded
        except (OSError, json.JSONDecodeError):
            data = None

    if data is None:
        data = base_status(cfg, 48000, float(cfg["timeout_s"]))
        data["active_source"] = "unknown"
        data["certification_warning"] = DEFAULT_UNINIT_MSG
    else:
        # Always expose latest configured values alongside active runtime snapshot
        data.setdefault("configured_source", cfg["source"])
        data.setdefault("configured_device", cfg["device"])
        data.setdefault("fallback_policy", cfg["fallback"])
        data.setdefault("lab_certified", False)
        data.setdefault("certification_warning", "")

    if args.json:
        print(json.dumps(data, indent=2))
        return 0

    cert_lbl = "LAB-CERTIFIED" if data.get("lab_certified") else "NOT LAB-CERTIFIED"
    print(
        f"OLMS Master Clock: active={data.get('active_source', 'unknown')} "
        f"({data.get('active_device') or 'none'}) [{cert_lbl}]"
    )
    print(f"  configured  : source={data.get('configured_source')} device={data.get('configured_device') or '<auto>'}")
    print(f"  policy      : fallback={data.get('fallback_policy')} timeout={data.get('timeout_s')}s sr={data.get('sample_rate')} Hz")
    print(f"  ptp         : ravenna_present={data.get('ravenna_present', False)} locked={data.get('ptp_locked', False)} state={data.get('ptp_port_state', 'NONE')}")
    if data.get("fallback_active"):
        print(f"  ALERT       : FALLBACK -> LOCAL (reason={data.get('fallback_reason') or 'unknown'})")
    if not data.get("lab_certified"):
        warn = data.get("certification_warning") or UNCERTIFIED_EXT_MSG
        print(f"  WARNING     : {warn}")
    if data.get("updated_at"):
        print(f"  updated_at  : {data.get('updated_at')}")
    return 0


def update_network_conf(updates: dict[str, str]) -> None:
    conf = network_conf_path()
    conf.parent.mkdir(parents=True, exist_ok=True)
    lines: list[str] = []
    if conf.is_file():
        lines = conf.read_text(encoding="utf-8", errors="ignore").splitlines()

    remaining = dict(updates)
    out_lines: list[str] = []
    for line in lines:
        stripped = line.strip()
        if not stripped.startswith("#") and "=" in stripped:
            key = stripped.split("=", 1)[0].strip()
            if key in remaining:
                out_lines.append(f'{key}="{remaining.pop(key)}"')
                continue
        out_lines.append(line)

    if remaining:
        if out_lines and out_lines[-1].strip():
            out_lines.append("")
        out_lines.append("# Unified Master Clock Source selector (CONFIG MODE only; P3-01)")
        for key, val in remaining.items():
            out_lines.append(f'{key}="{val}"')

    fd, tmp_name = tempfile.mkstemp(dir=str(conf.parent), prefix=f".{conf.name}.")
    with os.fdopen(fd, "w", encoding="utf-8") as fh:
        fh.write("\n".join(out_lines) + "\n")
    os.chmod(tmp_name, 0o644)
    os.replace(tmp_name, conf)


def cmd_set(args: argparse.Namespace) -> int:
    source = args.source
    if source not in VALID_SOURCES:
        sys.stderr.write(f"[OLMS ERROR] Invalid source '{source}' (expected {'|'.join(VALID_SOURCES)}).\n")
        return 1

    cfg = load_clock_config()
    updates: dict[str, str] = {"OLMS_MASTER_CLOCK_SOURCE": source}

    if args.device is not None:
        dev = args.device.strip()
        if dev and not validate_device(dev):
            sys.stderr.write(
                f"[OLMS ERROR] Invalid ALSA clock device '{dev}' (expected ^hw:[A-Za-z0-9_]+(,[0-9]+)?$).\n"
            )
            return 1
        updates["OLMS_MASTER_CLOCK_DEVICE"] = dev
        effective_dev = dev
    else:
        effective_dev = cfg["device"]

    if source in ("word-clock", "hw-bridge") and not effective_dev:
        sys.stderr.write(
            f"[OLMS ERROR] Source '{source}' requires --device <hw:CARD[,DEV]>.\n"
        )
        return 1

    if args.timeout is not None:
        if not (MIN_SET_TIMEOUT_S <= args.timeout <= MAX_SET_TIMEOUT_S):
            sys.stderr.write(
                f"[OLMS ERROR] Timeout must be an integer between {MIN_SET_TIMEOUT_S} and {MAX_SET_TIMEOUT_S} s.\n"
            )
            return 1
        updates["OLMS_MASTER_CLOCK_TIMEOUT_S"] = str(args.timeout)

    if args.fallback is not None:
        if args.fallback not in VALID_FALLBACKS:
            sys.stderr.write(f"[OLMS ERROR] Invalid fallback '{args.fallback}' (expected local|strict).\n")
            return 1
        updates["OLMS_MASTER_CLOCK_FALLBACK"] = args.fallback

    try:
        update_network_conf(updates)
    except OSError as exc:
        sys.stderr.write(f"[OLMS ERROR] Failed to update {network_conf_path()}: {exc}\n")
        return 1

    print(
        f"Saved Master Clock config to {network_conf_path()}: "
        f"source={source} device={effective_dev or '<auto>'} "
        f"timeout={updates.get('OLMS_MASTER_CLOCK_TIMEOUT_S', cfg['timeout_s'])}s "
        f"fallback={updates.get('OLMS_MASTER_CLOCK_FALLBACK', cfg['fallback'])}"
    )
    if source in ("ptp-aes67", "word-clock", "hw-bridge"):
        sys.stderr.write(f"[OLMS WARN] {UNCERTIFIED_PTP_MSG if source == 'ptp-aes67' else UNCERTIFIED_EXT_MSG}\n")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="OLMS Unified Master Clock Source selector (P3-01)")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_list = sub.add_parser("list", help="List detected Master Clock candidate sources")
    p_list.add_argument("--json", action="store_true")

    p_res = sub.add_parser("resolve", help="Resolve active Master Clock ALSA device & write /run/olms/clock.json")
    p_res.add_argument("--timeout", type=float, default=None)
    p_res.add_argument("--sample-rate", type=int, default=48000)
    p_res.add_argument("--override-device", default=None)
    p_res.add_argument("--json", action="store_true")

    p_st = sub.add_parser("status", help="Show current /run/olms/clock.json status")
    p_st.add_argument("--json", action="store_true")

    p_set = sub.add_parser("set", help="Persist Master Clock settings to /etc/olms/network.conf")
    p_set.add_argument("source")
    p_set.add_argument("--device", default=None)
    p_set.add_argument("--timeout", type=int, default=None)
    p_set.add_argument("--fallback", default=None)

    return parser


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    if args.cmd == "list":
        return cmd_list(args)
    if args.cmd == "resolve":
        return cmd_resolve(args)
    if args.cmd == "status":
        return cmd_status(args)
    if args.cmd == "set":
        return cmd_set(args)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

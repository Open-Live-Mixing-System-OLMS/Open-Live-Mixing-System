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

"""Generalized ALSA pro-audio detector for USB, native PCIe, and FireWire (IEEE 1394).

IMPORTANT — LAB CERTIFICATION STATUS:
  - USB Audio (UAC Class-Compliant): Lab-verified on real hardware (certified).
  - Native PCIe Pro Audio & FireWire (TI OHCI 0x104c): Physical hardware is NOT
    available in the current OLMS lab, so these code paths are verified via
    isolated /tmp/ simulations ONLY and are NOT lab-certified yet. Validation on
    1-2 real PCIe/FireWire interfaces is required before X-OLMS certification.

Supports environment overrides for isolated /tmp/ testing:
  - OLMS_PROC_ROOT          (default: /proc)
  - OLMS_SYS_ROOT           (default: /sys)
  - OLMS_PATH_DIRS          (optional ':'-separated PATH override for ctl-service lookup)
  - OLMS_SYSTEMD_UNIT_DIRS  (default: /usr/lib/systemd/system:/etc/systemd/system)
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from pathlib import Path
from typing import Any

TI_PCI_VENDOR = "104c"

IGNORED_EXACT_DRIVERS = {
    # Virtual / loopback
    "snd_aloop",
    "snd_dummy",
    "snd_virmidi",
    "snd_pcsp",
    "snd_seq_dummy",
    # Consumer onboard / GPU audio
    "snd_hda_intel",
    "snd_intel8x0",
    "snd_ca0106",
    "snd_ens1370",
    "snd_ens1371",
    "snd_via82xx",
    "snd_cmipci",
    "snd_cs4281",
    "snd_es1968",
    "snd_maestro3",
    "snd_trident",
    "snd_ymfpci",
    "snd_ali5451",
    "snd_atiixp",
    "snd_azx",
}

IGNORED_PREFIX_DRIVERS = (
    "snd_soc_",
    "snd_sof_",
    "snd_ac97",
)

FIREWIRE_DRIVERS = {
    "snd_dice",
    "snd_fireface",
    "snd_bebob",
    "snd_fireworks",
    "snd_oxfw",
    "snd_firewire_motu",
    "snd_firewire_tascam",
    "snd_firewire_digi00x",
}

PCIE_PRO_DRIVERS = {
    "snd_hdspm",
    "snd_hdsp",
    "snd_rme9652",
    "snd_rme96",
    "snd_rme32",
    "snd_ice1712",
    "snd_ice1724",
    "snd_oxygen",
    "snd_virtuoso",
    "snd_pcxhr",
    "snd_lola",
    "snd_mixart",
    "snd_asihpi",
    "snd_vx222",
    "snd_emu10k1",
    "snd_echo3g",
    "snd_layla24",
    "snd_layla20",
    "snd_gina24",
    "snd_gina20",
    "snd_mia",
    "snd_mona",
    "snd_darla24",
    "snd_darla20",
    "snd_indigo",
    "snd_indigoio",
    "snd_indigoiox",
    "snd_indigodj",
    "snd_indigodjx",
    "mergingravennaalsa",
}

FIREWIRE_CTL_BINARIES = (
    "snd-firewire-ctl-service",
    "snd-dice-ctl-service",
    "snd-motu-ctl-service",
    "snd-fireface-ctl-service",
    "snd-bebob-ctl-service",
    "snd-fireworks-ctl-service",
    "snd-oxfw-ctl-service",
    "snd-tascam-ctl-service",
    "snd-digi00x-ctl-service",
)

UNCERTIFIED_MSG = (
    "NOT lab-certified: physical PCIe/FireWire hardware is unavailable in the lab; "
    "validated via isolated simulation tests only. Validate on 1-2 real interfaces "
    "before X-OLMS certification."
)

NON_TI_OHCI_MSG = (
    "FireWire OHCI controller is NOT Texas Instruments (vendor 0x104c). "
    "Recommend a TI PCIe OHCI controller for reliable isochronous audio; "
    "passive USB->FireWire cables and Thunderbolt audio interfaces are unsupported."
)

MISSING_FW_CTL_MSG = (
    "Optional snd-firewire-ctl-services not installed. ALSA/JACK audio uses mainline "
    "kernel drivers and continues normally; install snd-firewire-ctl-services only if "
    "hardware mixer/clock control is required."
)


def norm_driver(name: str) -> str:
    return name.strip().lower().replace("-", "_")


def proc_root() -> Path:
    return Path(os.environ.get("OLMS_PROC_ROOT", "/proc"))


def sys_root() -> Path:
    return Path(os.environ.get("OLMS_SYS_ROOT", "/sys"))


def read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="ignore").strip()
    except OSError:
        return ""


def norm_hex_id(raw: str) -> str:
    val = raw.strip().lower()
    if val.startswith("0x"):
        val = val[2:]
    return val


def safe_resolve_sysfs(path: Path, root: Path) -> Path:
    """Resolve symlinks while keeping absolute symlink targets anchored inside sys_root."""
    root_resolved = root.resolve(strict=False)
    cur = path
    seen = 0
    while seen < 24:
        seen += 1
        if cur.is_symlink():
            target = os.readlink(cur)
            if os.path.isabs(target):
                if target.startswith("/sys/"):
                    cur = root_resolved / target[len("/sys/"):]
                elif target == "/sys":
                    cur = root_resolved
                else:
                    cur = Path(target)
            else:
                cur = cur.parent / target
            cur = Path(os.path.normpath(str(cur)))
        else:
            break
    # Also resolve any symlinked parent components relative to root
    if str(cur).startswith(str(root_resolved)):
        rel = os.path.relpath(str(cur), str(root_resolved))
        return Path(os.path.normpath(str(root_resolved / rel)))
    return Path(os.path.normpath(str(cur)))


def is_ignored_driver(drv: str) -> bool:
    d = norm_driver(drv)
    if not d:
        return False
    if d in IGNORED_EXACT_DRIVERS:
        return True
    return any(d.startswith(p) for p in IGNORED_PREFIX_DRIVERS)


def detect_driver_for_dir(dev_dir: Path, root: Path) -> str:
    drv_link = dev_dir / "driver"
    if drv_link.exists() or drv_link.is_symlink():
        resolved = safe_resolve_sysfs(drv_link, root)
        if resolved.name:
            return norm_driver(resolved.name)
    uevent = read_text(dev_dir / "uevent")
    for line in uevent.splitlines():
        if line.startswith("DRIVER="):
            return norm_driver(line.split("=", 1)[1])
    return ""


def parse_stream0(proc_card_dir: Path) -> tuple[int, int, list[int]]:
    """Parse /proc/asound/card<N>/stream0 without opening or perturbing the device."""
    stream_file = proc_card_dir / "stream0"
    cap_ch = 0
    play_ch = 0
    depths_set: set[int] = set()
    if not stream_file.is_file():
        return cap_ch, play_ch, []
    section = None
    for raw in stream_file.read_text(encoding="utf-8", errors="ignore").splitlines():
        line = raw.strip()
        if line.startswith("Playback:"):
            section = "playback"
            continue
        if line.startswith("Capture:"):
            section = "capture"
            continue
        if line.startswith("Channels:"):
            m = re.search(r"Channels:\s*(\d+)", line)
            if m:
                ch = int(m.group(1))
                if section == "playback":
                    play_ch = max(play_ch, ch)
                elif section == "capture":
                    cap_ch = max(cap_ch, ch)
        elif line.startswith("Format:") or line.startswith("Bits:"):
            if re.search(r"S32_|FLOAT_|Bits:\s*32\b", line):
                depths_set.add(32)
            elif re.search(r"S24_|Bits:\s*24\b", line):
                depths_set.add(24)
            elif re.search(r"S16_|Bits:\s*16\b", line):
                depths_set.add(16)
    return cap_ch, play_ch, sorted(depths_set, reverse=True)


def infer_pcm_presence(proc_card_dir: Path, sys_card_dir: Path) -> tuple[int, int]:
    """Infer capture/playback presence from pcm* entries when stream0 is absent."""
    has_cap = False
    has_play = False
    for base in (proc_card_dir, sys_card_dir):
        if not base.is_dir():
            continue
        for entry in base.iterdir():
            name = entry.name
            if re.match(r"pcm\d+c$", name) or re.match(r"pcmC\d+D\d+c$", name):
                has_cap = True
            elif re.match(r"pcm\d+p$", name) or re.match(r"pcmC\d+D\d+p$", name):
                has_play = True
    return (2 if has_cap else 0, 2 if has_play else 0)


def check_firewire_ctl_service() -> dict[str, Any]:
    path_env = os.environ.get("OLMS_PATH_DIRS")
    if path_env is None:
        search_dirs = [p for p in os.environ.get("PATH", "/usr/local/sbin:/usr/local/bin:/usr/bin").split(":") if p]
    else:
        search_dirs = [p for p in path_env.split(":") if p]

    unit_env = os.environ.get("OLMS_SYSTEMD_UNIT_DIRS", "/usr/lib/systemd/system:/etc/systemd/system")
    unit_dirs = [p for p in unit_env.split(":") if p]

    found_bins: list[str] = []
    for name in FIREWIRE_CTL_BINARIES:
        for d in search_dirs:
            cand = Path(d) / name
            if cand.is_file() and os.access(cand, os.X_OK):
                found_bins.append(str(cand))
                break

    found_units: list[str] = []
    for d in unit_dirs:
        p = Path(d)
        if not p.is_dir():
            continue
        for entry in sorted(p.iterdir()):
            low = entry.name.lower()
            if low.endswith(".service") and "firewire" in low and "ctl" in low:
                found_units.append(entry.name)
            elif low.endswith(".service") and re.match(r"snd-(dice|motu|fireface|bebob|fireworks|oxfw|tascam|digi00x)-ctl", low):
                found_units.append(entry.name)

    return {
        "installed": bool(found_bins or found_units),
        "binaries": sorted(set(found_bins)),
        "units": sorted(set(found_units)),
    }


def read_irq_file(dev_dir: Path) -> int | None:
    raw = read_text(dev_dir / "irq")
    if raw.isdigit():
        irq = int(raw)
        if irq > 0:
            return irq
    return None


def is_ohci_pci_dir(dev_dir: Path, root: Path) -> bool:
    drv = detect_driver_for_dir(dev_dir, root)
    if drv == "firewire_ohci":
        return True
    cls = read_text(dev_dir / "class").lower()
    if cls.startswith("0x0c0010"):
        return True
    return False


def find_parent_ohci(start_dir: Path, root: Path) -> Path | None:
    root_resolved = root.resolve(strict=False)
    cur = start_dir
    for _ in range(10):
        if is_ohci_pci_dir(cur, root):
            return cur
        if cur == root_resolved or cur.parent == cur:
            break
        cur = cur.parent
    return None


def find_parent_usb_vid_pid(start_dir: Path, root: Path) -> str:
    root_resolved = root.resolve(strict=False)
    cur = start_dir
    for _ in range(8):
        vid = norm_hex_id(read_text(cur / "idVendor"))
        pid = norm_hex_id(read_text(cur / "idProduct"))
        if vid and pid:
            return f"{vid}:{pid}"
        if cur == root_resolved or cur.parent == cur:
            break
        cur = cur.parent
    return ""


def find_parent_fw_guid(start_dir: Path, root: Path) -> str:
    root_resolved = root.resolve(strict=False)
    cur = start_dir
    for _ in range(6):
        guid = norm_hex_id(read_text(cur / "guid"))
        if guid:
            return guid
        if cur == root_resolved or cur.parent == cur:
            break
        cur = cur.parent
    return ""


def discover_card_nums(p_root: Path, s_root: Path) -> list[int]:
    nums: set[int] = set()
    asound = p_root / "asound"
    if asound.is_dir():
        for d in asound.glob("card*"):
            m = re.match(r"^card(\d+)$", d.name)
            if m and d.is_dir():
                nums.add(int(m.group(1)))
    sys_sound = s_root / "class" / "sound"
    if sys_sound.is_dir():
        for d in sys_sound.glob("card*"):
            m = re.match(r"^card(\d+)$", d.name)
            if m:
                nums.add(int(m.group(1)))
    return sorted(nums)


def detect_cards(bus_filter: str = "all") -> list[dict[str, Any]]:
    p_root = proc_root()
    s_root = sys_root()
    fw_ctl_cache: dict[str, Any] | None = None
    cards: list[dict[str, Any]] = []

    for card_num in discover_card_nums(p_root, s_root):
        proc_card = p_root / "asound" / f"card{card_num}"
        sys_card = s_root / "class" / "sound" / f"card{card_num}"

        name = read_text(proc_card / "id") or read_text(sys_card / "id") or f"card{card_num}"
        dev_link = sys_card / "device"
        has_dev = dev_link.exists() or dev_link.is_symlink()
        dev_dir = safe_resolve_sysfs(dev_link, s_root) if has_dev else Path()
        dev_path_str = str(dev_dir).lower() if has_dev else ""

        drv = detect_driver_for_dir(dev_dir, s_root) if has_dev else ""
        if is_ignored_driver(drv):
            continue

        usbid_file = proc_card / "usbid"
        has_usbid = usbid_file.is_file()

        bus = ""
        if has_usbid or drv == "snd_usb_audio" or "/usb" in dev_path_str:
            bus = "usb"
        elif drv in FIREWIRE_DRIVERS or "/firewire" in dev_path_str:
            bus = "firewire"
        elif drv in PCIE_PRO_DRIVERS:
            bus = "pcie"
        else:
            continue

        if bus_filter != "all" and bus != bus_filter:
            continue

        warnings: list[dict[str, str]] = []
        entry: dict[str, Any] = {
            "card": card_num,
            "bus": bus,
            "name": name,
            "driver": drv or ("snd_usb_audio" if bus == "usb" else "unknown"),
        }

        if bus == "usb":
            vid_pid = read_text(usbid_file).lower() if has_usbid else ""
            if not vid_pid and has_dev:
                vid_pid = find_parent_usb_vid_pid(dev_dir, s_root)
            cap_ch, play_ch, depths = parse_stream0(proc_card)
            entry.update({
                "id": vid_pid or f"usb:{entry['driver']}:{name}",
                "vid_pid": vid_pid,
                "capture_ch": cap_ch,
                "playback_ch": play_ch,
                "bit_depths": depths,
                "recommended_bit_depth": depths[0] if depths else 16,
                "certified_in_lab": True,
                "warnings": warnings,
            })
        elif bus == "firewire":
            if fw_ctl_cache is None:
                fw_ctl_cache = check_firewire_ctl_service()
            ohci_dir = find_parent_ohci(dev_dir, s_root) if has_dev else None
            ohci_vendor = norm_hex_id(read_text(ohci_dir / "vendor")) if ohci_dir else ""
            ohci_device = norm_hex_id(read_text(ohci_dir / "device")) if ohci_dir else ""
            ohci_slot = ohci_dir.name if ohci_dir else ""
            ohci_irq = read_irq_file(ohci_dir) if ohci_dir else None
            ti_verified = ohci_vendor == TI_PCI_VENDOR
            guid = find_parent_fw_guid(dev_dir, s_root) if has_dev else ""
            cap_ch, play_ch = infer_pcm_presence(proc_card, sys_card)

            warnings.append({"code": "uncertified_lab_hardware", "message": UNCERTIFIED_MSG})
            if not ti_verified:
                warnings.append({"code": "non_ti_firewire_ohci", "message": NON_TI_OHCI_MSG})
            if not fw_ctl_cache["installed"]:
                warnings.append({"code": "missing_firewire_ctl_services", "message": MISSING_FW_CTL_MSG})

            entry.update({
                "id": guid or f"fw:{entry['driver']}:{name}",
                "guid": guid,
                "capture_ch": cap_ch,
                "playback_ch": play_ch,
                "bit_depths": [32, 24],
                "recommended_bit_depth": 32,
                "pci_slot": ohci_slot,
                "irq": ohci_irq,
                "ohci_vendor": ohci_vendor,
                "ohci_device": ohci_device,
                "ti_ohci_verified": ti_verified,
                "firewire_ctl_service": fw_ctl_cache,
                "certified_in_lab": False,
                "warnings": warnings,
            })
        elif bus == "pcie":
            vendor = norm_hex_id(read_text(dev_dir / "vendor")) if has_dev else ""
            device = norm_hex_id(read_text(dev_dir / "device")) if has_dev else ""
            pci_slot = dev_dir.name if has_dev else ""
            irq = read_irq_file(dev_dir) if has_dev else None
            cap_ch, play_ch = infer_pcm_presence(proc_card, sys_card)
            dev_id = f"{vendor}:{device}" if (vendor and device) else f"pcie:{entry['driver']}:{name}"

            warnings.append({"code": "uncertified_lab_hardware", "message": UNCERTIFIED_MSG})

            entry.update({
                "id": dev_id,
                "pci_vendor": vendor,
                "pci_device": device,
                "pci_slot": pci_slot,
                "irq": irq,
                "capture_ch": cap_ch,
                "playback_ch": play_ch,
                "bit_depths": [32, 24],
                "recommended_bit_depth": 32,
                "certified_in_lab": False,
                "warnings": warnings,
            })

        cards.append(entry)

    cards.sort(key=lambda c: c["card"])
    return cards


def detect_fw_status() -> dict[str, Any]:
    s_root = sys_root()
    pci_dir = s_root / "bus" / "pci" / "devices"
    controllers: list[dict[str, Any]] = []
    if pci_dir.is_dir():
        for entry in sorted(pci_dir.iterdir()):
            resolved = safe_resolve_sysfs(entry, s_root)
            if not is_ohci_pci_dir(resolved, s_root):
                continue
            vendor = norm_hex_id(read_text(resolved / "vendor"))
            device = norm_hex_id(read_text(resolved / "device"))
            irq = read_irq_file(resolved)
            controllers.append({
                "pci_slot": entry.name,
                "vendor": vendor,
                "device": device,
                "driver": detect_driver_for_dir(resolved, s_root) or "unknown",
                "irq": irq,
                "ti_ohci_verified": vendor == TI_PCI_VENDOR,
            })

    fw_ctl = check_firewire_ctl_service()
    warnings: list[dict[str, str]] = [
        {"code": "uncertified_lab_hardware", "message": UNCERTIFIED_MSG}
    ]
    if any(not c["ti_ohci_verified"] for c in controllers):
        warnings.append({"code": "non_ti_firewire_ohci", "message": NON_TI_OHCI_MSG})
    if controllers and not fw_ctl["installed"]:
        warnings.append({"code": "missing_firewire_ctl_services", "message": MISSING_FW_CTL_MSG})

    return {
        "lab_certified": False,
        "controllers": controllers,
        "ti_ohci_present": any(c["ti_ohci_verified"] for c in controllers),
        "firewire_ctl_service": fw_ctl,
        "warnings": warnings,
    }


def detect_irq_targets() -> dict[str, list[dict[str, Any]]]:
    p_root = proc_root()
    pcie_seen: dict[int, str] = {}
    fw_seen: dict[int, str] = {}

    for c in detect_cards("all"):
        irq = c.get("irq")
        if not isinstance(irq, int) or irq <= 0:
            continue
        if c["bus"] == "pcie":
            pcie_seen.setdefault(irq, f"{c['driver']}:{c['name']}")
        elif c["bus"] == "firewire":
            fw_seen.setdefault(irq, f"firewire_ohci:{c.get('pci_slot') or c['name']}")

    interrupts_file = p_root / "interrupts"
    if interrupts_file.is_file():
        pcie_tokens = sorted(PCIE_PRO_DRIVERS)
        for line in interrupts_file.read_text(encoding="utf-8", errors="ignore").splitlines():
            if ":" not in line:
                continue
            head, tail = line.split(":", 1)
            head = head.strip()
            if not head.isdigit():
                continue
            irq = int(head)
            low_tail = tail.lower().replace("-", "_")
            if "snd_hda_intel" in low_tail:
                continue
            if "firewire_ohci" in low_tail:
                fw_seen.setdefault(irq, "firewire_ohci")
            else:
                for tok in pcie_tokens:
                    if re.search(rf"(^|[^a-z0-9_]){re.escape(tok)}([^a-z0-9_]|$)", low_tail):
                        pcie_seen.setdefault(irq, tok)
                        break

    return {
        "pcie": [{"irq": i, "source": pcie_seen[i]} for i in sorted(pcie_seen)],
        "firewire": [{"irq": i, "source": fw_seen[i]} for i in sorted(fw_seen)],
    }


def check_expected(profile_path: Path) -> str:
    cards = detect_cards("all")
    if not profile_path.is_file():
        return "OK" if cards else "MISSING:any-audio-device"

    try:
        data = json.loads(profile_path.read_text(encoding="utf-8"))
    except Exception:
        return "OK" if cards else "MISSING:any-audio-device"

    expected_audio = data.get("expected_audio") or []
    if expected_audio:
        present_keys: set[tuple[str, str]] = set()
        present_ids: set[str] = set()
        present_vids: set[str] = set()
        for c in cards:
            cid = str(c.get("id", "")).lower()
            bus = str(c.get("bus", "")).lower()
            if cid:
                present_keys.add((bus, cid))
                present_ids.add(cid)
            vp = str(c.get("vid_pid", "")).lower()
            if vp:
                present_keys.add((bus, vp))
                present_vids.add(vp)
        missing: list[str] = []
        for item in expected_audio:
            item_bus = str(item.get("bus", "")).lower()
            item_id = str(item.get("id") or item.get("vid_pid") or "").lower()
            if not item_id:
                continue
            matched = (
                (item_bus and (item_bus, item_id) in present_keys)
                or (not item_bus and (item_id in present_ids or item_id in present_vids))
            )
            if not matched:
                label = item.get("name") or item_id
                missing.append(f"{label} ({item_bus}:{item_id})" if item_bus else f"{label} ({item_id})")
        return "MISSING:" + ",".join(missing) if missing else "OK"

    expected_usb = data.get("expected_usb") or []
    if expected_usb:
        present_usb = {
            str(c.get("vid_pid", "")).lower()
            for c in cards
            if c.get("bus") == "usb" and c.get("vid_pid")
        }
        missing_usb: list[str] = []
        for item in expected_usb:
            vp = str(item.get("vid_pid", "")).lower()
            if vp and vp not in present_usb:
                label = item.get("name") or vp
                missing_usb.append(f"{label} ({vp})")
        return "MISSING:" + ",".join(missing_usb) if missing_usb else "OK"

    return "OK" if cards else "MISSING:any-audio-device"


def print_cards_human(cards: list[dict[str, Any]]) -> None:
    if not cards:
        print("No supported ALSA audio interfaces detected (USB/PCIe/FireWire).")
        return
    print(f"Detected {len(cards)} supported ALSA audio interface(s):")
    for c in cards:
        depths = ",".join(str(x) for x in c["bit_depths"]) or "unknown"
        cert = "LAB-CERTIFIED" if c.get("certified_in_lab") else "NOT LAB-CERTIFIED"
        extra = ""
        if c["bus"] == "firewire":
            ti_lbl = "TI 0x104c OK" if c.get("ti_ohci_verified") else f"NON-TI OHCI ({c.get('ohci_vendor') or 'unknown'})"
            ctl_lbl = "ctl-svc=installed" if c.get("firewire_ctl_service", {}).get("installed") else "ctl-svc=missing(optional)"
            extra = f" | {ti_lbl} | {ctl_lbl}"
        elif c["bus"] == "pcie":
            extra = f" | slot={c.get('pci_slot') or '?'} irq={c.get('irq') or '?'}"
        print(
            f"  card {c['card']}: [{c['bus'].upper()}] {c['name']} ({c['id']}, drv={c['driver']}) "
            f"| IN={c['capture_ch']} OUT={c['playback_ch']} | bit_depths=[{depths}] "
            f"(recommended={c['recommended_bit_depth']}) | {cert}{extra}"
        )
        for w in c.get("warnings", []):
            print(f"    [WARN:{w['code']}] {w['message']}")


def main() -> int:
    parser = argparse.ArgumentParser(description="OLMS generalized ALSA audio detector (USB/PCIe/FireWire)")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_list = sub.add_parser("list", help="List detected pro audio cards")
    p_list.add_argument("--bus", choices=("all", "usb", "pcie", "firewire"), default="all")
    p_list.add_argument("--json", action="store_true")

    p_first = sub.add_parser("first-card", help="Print first detected card number")
    p_first.add_argument("--bus", choices=("all", "usb", "pcie", "firewire"), default="all")

    p_nums = sub.add_parser("card-numbers", help="Print detected card numbers, one per line")
    p_nums.add_argument("--bus", choices=("all", "usb", "pcie", "firewire"), default="all")

    p_irq = sub.add_parser("irq-targets", help="List Pro PCIe and FireWire OHCI IRQ targets")
    p_irq.add_argument("--json", action="store_true")

    p_chk = sub.add_parser("check-expected", help="Verify hardware-profile.json expected audio devices")
    p_chk.add_argument("profile", type=Path)

    p_fw = sub.add_parser("fw-status", help="Inspect FireWire OHCI controllers & snd-firewire-ctl-services")
    p_fw.add_argument("--json", action="store_true")

    args = parser.parse_args()

    if args.cmd == "list":
        cards = detect_cards(args.bus)
        if args.json:
            print(json.dumps(cards, indent=2))
        else:
            print_cards_human(cards)
        return 0

    if args.cmd == "first-card":
        cards = detect_cards(args.bus)
        if not cards:
            return 1
        print(cards[0]["card"])
        return 0

    if args.cmd == "card-numbers":
        for c in detect_cards(args.bus):
            print(c["card"])
        return 0

    if args.cmd == "irq-targets":
        targets = detect_irq_targets()
        if args.json:
            print(json.dumps(targets, indent=2))
        else:
            for bus in ("pcie", "firewire"):
                for item in targets[bus]:
                    print(f"{bus} {item['irq']} {item['source']}")
        return 0

    if args.cmd == "check-expected":
        print(check_expected(args.profile))
        return 0

    if args.cmd == "fw-status":
        status = detect_fw_status()
        if args.json:
            print(json.dumps(status, indent=2))
        else:
            print("FireWire Pro Rescue status [NOT LAB-CERTIFIED]:")
            if not status["controllers"]:
                print("  OHCI controllers: none detected")
            else:
                for ctrl in status["controllers"]:
                    lbl = "TI 0x104c OK" if ctrl["ti_ohci_verified"] else f"NON-TI ({ctrl['vendor']})"
                    print(f"  OHCI {ctrl['pci_slot']}: {ctrl['vendor']}:{ctrl['device']} drv={ctrl['driver']} irq={ctrl['irq']} [{lbl}]")
            ctl = status["firewire_ctl_service"]
            print(f"  snd-firewire-ctl-services: {'installed' if ctl['installed'] else 'not installed (optional)'}")
            for w in status["warnings"]:
                print(f"  [WARN:{w['code']}] {w['message']}")
        return 0

    return 1


if __name__ == "__main__":
    raise SystemExit(main())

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

"""Isolated /tmp/ simulation tests for P3-01 Step 5A (USB/PCIe/FireWire ALSA & IRQ pinning).

NOTE: Physical PCIe and FireWire interfaces are NOT available in the current lab.
These tests validate detection, TI 0x104c checks, snd-firewire-ctl-services probing,
manifest compatibility, and Core 1 IRQ pinning logic in /tmp/ ONLY.
They do NOT constitute physical lab certification for PCIe or FireWire hardware.
"""

from __future__ import annotations

import json
import os
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
AUDIO_DETECT = REPO_ROOT / "lib" / "olms" / "audio-detect.py"
IRQ_PINNING = REPO_ROOT / "lib" / "olms" / "irq-pinning.sh"


def write_file(path: Path, content: str, executable: bool = False) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    if executable:
        path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def symlink_to(link: Path, target: Path) -> None:
    link.parent.mkdir(parents=True, exist_ok=True)
    link.symlink_to(target)


def run_detect(env: dict[str, str], *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(AUDIO_DETECT), *args],
        env=env,
        text=True,
        capture_output=True,
        check=True,
    )


def make_base_env(root: Path, path_dirs: str = "", unit_dirs: str = "") -> dict[str, str]:
    env = os.environ.copy()
    env["OLMS_PROC_ROOT"] = str(root / "proc")
    env["OLMS_SYS_ROOT"] = str(root / "sys")
    env["OLMS_PATH_DIRS"] = path_dirs
    env["OLMS_SYSTEMD_UNIT_DIRS"] = unit_dirs or str(root / "units")
    env["OLMS_NET_AOIP_ACTIVE"] = "0"
    env["OLMS_AOIP_ACTIVE"] = "0"
    (root / "units").mkdir(parents=True, exist_ok=True)
    return env


def setup_irq_files(root: Path, irqs: list[int], interrupts_text: str) -> None:
    write_file(root / "proc" / "interrupts", interrupts_text)
    for irq in irqs:
        write_file(root / "proc" / "irq" / str(irq) / "smp_affinity", "f\n")


def setup_usb_um2(root: Path, card_num: int = 1) -> None:
    write_file(root / "proc" / "asound" / f"card{card_num}" / "id", "CODEC\n")
    write_file(root / "proc" / "asound" / f"card{card_num}" / "usbid", "08bb:2902\n")
    write_file(
        root / "proc" / "asound" / f"card{card_num}" / "stream0",
        "Playback:\n  Channels: 2\n  Format: S16_LE\nCapture:\n  Channels: 2\n  Format: S16_LE\n",
    )
    drv_dir = root / "sys" / "bus" / "usb" / "drivers" / "snd-usb-audio"
    drv_dir.mkdir(parents=True, exist_ok=True)
    dev_dir = root / "sys" / "devices" / "pci0000:00" / "0000:00:14.0" / "usb1" / "1-1" / "1-1:1.0"
    dev_dir.mkdir(parents=True, exist_ok=True)
    symlink_to(dev_dir / "driver", drv_dir)
    sys_card = root / "sys" / "class" / "sound" / f"card{card_num}"
    symlink_to(sys_card / "device", dev_dir)


def setup_loopback(root: Path, card_num: int = 0) -> None:
    write_file(root / "proc" / "asound" / f"card{card_num}" / "id", "Loopback\n")
    drv_dir = root / "sys" / "bus" / "platform" / "drivers" / "snd_aloop"
    drv_dir.mkdir(parents=True, exist_ok=True)
    dev_dir = root / "sys" / "devices" / "platform" / "snd_aloop.0"
    dev_dir.mkdir(parents=True, exist_ok=True)
    symlink_to(dev_dir / "driver", drv_dir)
    sys_card = root / "sys" / "class" / "sound" / f"card{card_num}"
    symlink_to(sys_card / "device", dev_dir)


def setup_pcie_hdspm(root: Path, card_num: int = 2, irq: int = 48) -> None:
    write_file(root / "proc" / "asound" / f"card{card_num}" / "id", "HDSPMx579bcc\n")
    write_file(root / "proc" / "asound" / f"card{card_num}" / "pcm0c", "")
    write_file(root / "proc" / "asound" / f"card{card_num}" / "pcm0p", "")
    drv_dir = root / "sys" / "bus" / "pci" / "drivers" / "snd_hdspm"
    drv_dir.mkdir(parents=True, exist_ok=True)
    dev_dir = root / "sys" / "devices" / "pci0000:00" / "0000:03:00.0"
    write_file(dev_dir / "vendor", "0x10ee\n")
    write_file(dev_dir / "device", "0x3fc6\n")
    write_file(dev_dir / "irq", f"{irq}\n")
    symlink_to(dev_dir / "driver", drv_dir)
    symlink_to(root / "sys" / "bus" / "pci" / "devices" / "0000:03:00.0", dev_dir)
    symlink_to(root / "sys" / "class" / "sound" / f"card{card_num}" / "device", dev_dir)


def setup_onboard_hda(root: Path, card_num: int = 3, irq: int = 49) -> None:
    write_file(root / "proc" / "asound" / f"card{card_num}" / "id", "PCH\n")
    write_file(root / "proc" / "asound" / f"card{card_num}" / "pcm0p", "")
    drv_dir = root / "sys" / "bus" / "pci" / "drivers" / "snd_hda_intel"
    drv_dir.mkdir(parents=True, exist_ok=True)
    dev_dir = root / "sys" / "devices" / "pci0000:00" / "0000:00:1f.3"
    write_file(dev_dir / "vendor", "0x8086\n")
    write_file(dev_dir / "device", "0xa2f0\n")
    write_file(dev_dir / "irq", f"{irq}\n")
    symlink_to(dev_dir / "driver", drv_dir)
    symlink_to(root / "sys" / "bus" / "pci" / "devices" / "0000:00:1f.3", dev_dir)
    symlink_to(root / "sys" / "class" / "sound" / f"card{card_num}" / "device", dev_dir)


def setup_firewire_card(
    root: Path,
    card_num: int,
    name: str,
    drv_name: str,
    ohci_slot: str,
    ohci_vendor: str,
    ohci_device: str,
    ohci_irq: int,
    guid: str,
) -> None:
    write_file(root / "proc" / "asound" / f"card{card_num}" / "id", f"{name}\n")
    write_file(root / "proc" / "asound" / f"card{card_num}" / "pcm0c", "")
    write_file(root / "proc" / "asound" / f"card{card_num}" / "pcm0p", "")

    ohci_drv = root / "sys" / "bus" / "pci" / "drivers" / "firewire_ohci"
    ohci_drv.mkdir(parents=True, exist_ok=True)
    ohci_dir = root / "sys" / "devices" / "pci0000:00" / ohci_slot
    write_file(ohci_dir / "vendor", f"0x{ohci_vendor}\n")
    write_file(ohci_dir / "device", f"0x{ohci_device}\n")
    write_file(ohci_dir / "class", "0x0c0010\n")
    write_file(ohci_dir / "irq", f"{ohci_irq}\n")
    symlink_to(ohci_dir / "driver", ohci_drv)
    symlink_to(root / "sys" / "bus" / "pci" / "devices" / ohci_slot, ohci_dir)

    fw_drv = root / "sys" / "bus" / "firewire" / "drivers" / drv_name
    fw_drv.mkdir(parents=True, exist_ok=True)
    fw_node = ohci_dir / "fw1"
    write_file(fw_node / "guid", f"0x{guid}\n")
    fw_unit = fw_node / "fw1.0"
    fw_unit.mkdir(parents=True, exist_ok=True)
    symlink_to(fw_unit / "driver", fw_drv)
    symlink_to(root / "sys" / "class" / "sound" / f"card{card_num}" / "device", fw_unit)


def run_irq_pinning(env: dict[str, str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["bash", str(IRQ_PINNING)],
        env=env,
        text=True,
        capture_output=True,
        check=True,
    )


def test_usb_regression() -> None:
    with tempfile.TemporaryDirectory(prefix="olms-p3-5a-usb-") as tmp:
        root = Path(tmp)
        env = make_base_env(root)
        setup_loopback(root, 0)
        setup_usb_um2(root, 1)
        setup_irq_files(
            root,
            [122],
            " 122:   100   200   0   0  PCI-MSI-0000:00:14.0  0-edge  xhci_hcd\n",
        )
        cards = json.loads(run_detect(env, "list", "--bus", "all", "--json").stdout)
        assert len(cards) == 1, cards
        assert cards[0]["bus"] == "usb" and cards[0]["vid_pid"] == "08bb:2902"
        assert cards[0]["certified_in_lab"] is True

        legacy_profile = root / "hw.json"
        legacy_profile.write_text(
            json.dumps({"role": "console", "expected_usb": [{"vid_pid": "08bb:2902", "name": "CODEC"}]}),
            encoding="utf-8",
        )
        assert run_detect(env, "check-expected", str(legacy_profile)).stdout.strip() == "OK"

        res = run_irq_pinning(env)
        assert "USB=1, PCIe=0, FW=0, NIC=0" in res.stdout, res.stdout
        assert (root / "proc" / "irq" / "122" / "smp_affinity").read_text().strip() == "2"
    print("[PASS] 1. USB-only regression & legacy expected_usb manifest")


def test_pcie_hdspm_and_hda_exclusion() -> None:
    with tempfile.TemporaryDirectory(prefix="olms-p3-5a-pcie-") as tmp:
        root = Path(tmp)
        env = make_base_env(root)
        setup_pcie_hdspm(root, 2, irq=48)
        setup_onboard_hda(root, 3, irq=49)
        setup_irq_files(
            root,
            [48, 49],
            "  48:   50   0   0   0  PCI-MSI-0000:03:00.0  0-edge  snd_hdspm\n"
            "  49:   10   0   0   0  PCI-MSI-0000:00:1f.3  0-edge  snd_hda_intel:card3\n",
        )
        cards = json.loads(run_detect(env, "list", "--bus", "all", "--json").stdout)
        assert len(cards) == 1, cards
        c = cards[0]
        assert c["bus"] == "pcie" and c["id"] == "10ee:3fc6"
        assert c["certified_in_lab"] is False
        assert any(w["code"] == "uncertified_lab_hardware" for w in c["warnings"])

        res = run_irq_pinning(env)
        assert "USB=0, PCIe=1, FW=0, NIC=0" in res.stdout, res.stdout
        assert (root / "proc" / "irq" / "48" / "smp_affinity").read_text().strip() == "2"
        assert (root / "proc" / "irq" / "49" / "smp_affinity").read_text().strip() == "f"
    print("[PASS] 2. Native PCIe (snd_hdspm) detection, snd_hda_intel excluded & IRQ pinned")


def test_firewire_ti_and_ctl_service() -> None:
    with tempfile.TemporaryDirectory(prefix="olms-p3-5a-fw-ti-") as tmp:
        root = Path(tmp)
        env = make_base_env(root, path_dirs=str(root / "empty-bin"))
        setup_firewire_card(
            root, 2, "SaffirePRO40", "snd-dice",
            "0000:04:00.0", "104c", "823f", 52, "00130e0401800001",
        )
        setup_irq_files(
            root,
            [52],
            "  52:   25   0   0   0  PCI-MSI-0000:04:00.0  0-edge  firewire_ohci\n",
        )
        cards = json.loads(run_detect(env, "list", "--bus", "all", "--json").stdout)
        assert len(cards) == 1, cards
        c = cards[0]
        assert c["bus"] == "firewire"
        assert c["ti_ohci_verified"] is True
        assert c["certified_in_lab"] is False
        assert c["firewire_ctl_service"]["installed"] is False
        codes = {w["code"] for w in c["warnings"]}
        assert "uncertified_lab_hardware" in codes
        assert "missing_firewire_ctl_services" in codes
        assert "non_ti_firewire_ohci" not in codes

        # Add mock snd-dice-ctl-service binary and re-check
        mock_bin = root / "mock-bin"
        write_file(mock_bin / "snd-dice-ctl-service", "#!/bin/sh\nexit 0\n", executable=True)
        env_ctl = make_base_env(root, path_dirs=str(mock_bin))
        cards_ctl = json.loads(run_detect(env_ctl, "list", "--bus", "firewire", "--json").stdout)
        assert cards_ctl[0]["firewire_ctl_service"]["installed"] is True
        assert not any(w["code"] == "missing_firewire_ctl_services" for w in cards_ctl[0]["warnings"])

        res = run_irq_pinning(env)
        assert "USB=0, PCIe=0, FW=1, NIC=0" in res.stdout, res.stdout
        assert (root / "proc" / "irq" / "52" / "smp_affinity").read_text().strip() == "2"
    print("[PASS] 3. FireWire TI 0x104c OHCI, snd-firewire-ctl-services probe & IRQ pinned")


def test_firewire_non_ti_warning() -> None:
    with tempfile.TemporaryDirectory(prefix="olms-p3-5a-fw-nonti-") as tmp:
        root = Path(tmp)
        env = make_base_env(root)
        setup_firewire_card(
            root, 2, "UltraLite", "snd-firewire-motu",
            "0000:05:00.0", "1106", "3044", 53, "0001f200000abcde",
        )
        cards = json.loads(run_detect(env, "list", "--bus", "firewire", "--json").stdout)
        assert len(cards) == 1, cards
        c = cards[0]
        assert c["ti_ohci_verified"] is False
        assert c["certified_in_lab"] is False
        codes = {w["code"] for w in c["warnings"]}
        assert "non_ti_firewire_ohci" in codes
        assert "uncertified_lab_hardware" in codes

        fw_stat = json.loads(run_detect(env, "fw-status", "--json").stdout)
        assert fw_stat["lab_certified"] is False
        assert fw_stat["ti_ohci_present"] is False
        assert any(w["code"] == "non_ti_firewire_ohci" for w in fw_stat["warnings"])
    print("[PASS] 4. FireWire non-TI OHCI warning & fw-status lab_certified=false")


def test_expected_audio_manifest() -> None:
    with tempfile.TemporaryDirectory(prefix="olms-p3-5a-manifest-") as tmp:
        root = Path(tmp)
        env = make_base_env(root)
        setup_pcie_hdspm(root, 2, irq=48)
        profile = root / "hw.json"
        profile.write_text(
            json.dumps({
                "role": "console",
                "expected_audio": [{"bus": "pcie", "id": "10ee:3fc6", "name": "HDSPMx579bcc"}],
            }),
            encoding="utf-8",
        )
        assert run_detect(env, "check-expected", str(profile)).stdout.strip() == "OK"

        profile.write_text(
            json.dumps({
                "role": "console",
                "expected_audio": [
                    {"bus": "pcie", "id": "10ee:3fc6", "name": "HDSPMx579bcc"},
                    {"bus": "firewire", "id": "00130e0401800001", "name": "SaffirePRO40"},
                ],
            }),
            encoding="utf-8",
        )
        out = run_detect(env, "check-expected", str(profile)).stdout.strip()
        assert out.startswith("MISSING:SaffirePRO40"), out
    print("[PASS] 5. expected_audio manifest matching (present OK / missing PCIe+FW)")


def main() -> int:
    print("=== OLMS P3-01 Step 5A Simulation Tests (/tmp/ only — NOT lab certification) ===")
    test_usb_regression()
    test_pcie_hdspm_and_hda_exclusion()
    test_firewire_ti_and_ctl_service()
    test_firewire_non_ti_warning()
    test_expected_audio_manifest()
    print("=== ALL 5 SIMULATION TESTS PASSED (PCIe/FireWire remain NOT lab-certified) ===")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

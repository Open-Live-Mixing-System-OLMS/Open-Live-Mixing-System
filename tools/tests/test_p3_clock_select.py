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

"""Isolated /tmp/ unit tests for lib/olms/clock-select.py (P3-01)."""

from __future__ import annotations

import json
import os
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
CLOCK_SELECT = REPO_ROOT / "lib" / "olms" / "clock-select.py"
AUDIO_DETECT = REPO_ROOT / "lib" / "olms" / "audio-detect.py"


def make_mock_pmc(bin_path: Path, state: str, rc: int = 0) -> None:
    script = f"""#!/usr/bin/env python3
import sys
if {rc} != 0:
    sys.stderr.write("pmc mock error\\n")
    sys.exit({rc})
print("sending: GET PORT_DATA_SET")
print("\\t001122.fffe.334455-1 seq 0 RESPONSE MANAGEMENT PORT_DATA_SET")
print("\\t\\tportIdentity            001122.fffe.334455-1")
print("\\t\\tportState               {state}")
"""
    bin_path.write_text(script, encoding="utf-8")
    bin_path.chmod(bin_path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def setup_mock_tree(
    root: Path,
    *,
    include_usb: bool = True,
    include_ravenna: bool = False,
    include_bridge_card2: bool = False,
) -> tuple[Path, Path]:
    proc = root / "proc"
    sysfs = root / "sys"
    asound = proc / "asound"
    asound.mkdir(parents=True, exist_ok=True)
    (sysfs / "class" / "sound").mkdir(parents=True, exist_ok=True)

    cards_lines: list[str] = []
    if include_usb:
        c0 = asound / "card0"
        c0.mkdir(parents=True, exist_ok=True)
        (c0 / "id").write_text("CODEC\n", encoding="utf-8")
        (c0 / "usbid").write_text("08bb:2902\n", encoding="utf-8")
        (c0 / "stream0").write_text(
            "Playback:\n  Status: Stop\n  Interface 1\n    Format: S16_LE\n    Channels: 2\n"
            "Capture:\n  Status: Stop\n  Interface 2\n    Format: S16_LE\n    Channels: 2\n",
            encoding="utf-8",
        )
        cards_lines.append(" 0 [CODEC          ]: USB-Audio - USB Audio CODEC")
        cards_lines.append("                      Burr-Brown USB Audio CODEC")

    if include_ravenna:
        c1 = asound / "card1"
        c1.mkdir(parents=True, exist_ok=True)
        (c1 / "id").write_text("RAVENNA\n", encoding="utf-8")
        (asound / "RAVENNA").symlink_to(c1)
        cards_lines.append(" 1 [RAVENNA        ]: MergingRavennaA - Merging RAVENNA")
        cards_lines.append("                      Merging RAVENNA/AES67")

    if include_bridge_card2:
        c2 = asound / "card2"
        c2.mkdir(parents=True, exist_ok=True)
        (c2 / "id").write_text("BRIDGE\n", encoding="utf-8")
        cards_lines.append(" 2 [BRIDGE         ]: ExtBridge - External Clock Bridge")
        cards_lines.append("                      External Word/AVB Bridge")

    (asound / "cards").write_text("\n".join(cards_lines) + "\n", encoding="utf-8")
    return proc, sysfs


class TestClockSelect(unittest.TestCase):
    def run_cli(
        self,
        args: list[str],
        *,
        proc: Path,
        sysfs: Path,
        conf: Path,
        status: Path,
        pmc: Path,
        extra_env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        env = {
            "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
            "OLMS_PROC_ROOT": str(proc),
            "OLMS_SYS_ROOT": str(sysfs),
            "OLMS_NETWORK_CONF": str(conf),
            "OLMS_CLOCK_STATUS_FILE": str(status),
            "OLMS_PMC_BIN": str(pmc),
            "OLMS_AUDIO_DETECT_BIN": str(AUDIO_DETECT),
        }
        if extra_env:
            env.update(extra_env)
        return subprocess.run(
            [sys.executable, str(CLOCK_SELECT), *args],
            env=env,
            capture_output=True,
            text=True,
            timeout=10.0,
            check=False,
        )

    def test_1_auto_ravenna_ptp_locked(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_clk1_") as td:
            root = Path(td)
            proc, sysfs = setup_mock_tree(root, include_usb=True, include_ravenna=True)
            pmc = root / "pmc"
            make_mock_pmc(pmc, "SLAVE")
            conf = root / "network.conf"
            conf.write_text('OLMS_MASTER_CLOCK_SOURCE="auto"\nOLMS_MASTER_CLOCK_TIMEOUT_S="2"\n', encoding="utf-8")
            status = root / "clock.json"

            res = self.run_cli(["resolve", "--json"], proc=proc, sysfs=sysfs, conf=conf, status=status, pmc=pmc)
            self.assertEqual(res.returncode, 0, res.stderr)
            data = json.loads(status.read_text(encoding="utf-8"))
            self.assertEqual(data["active_source"], "ptp-aes67")
            self.assertEqual(data["active_device"], "hw:RAVENNA")
            self.assertTrue(data["ptp_locked"])
            self.assertFalse(data["fallback_active"])
            self.assertFalse(data["lab_certified"])
            self.assertIn("NOT LAB-CERTIFIED", data["certification_warning"])

    def test_2_auto_ravenna_ptp_unlocked_falls_back_to_local(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_clk2_") as td:
            root = Path(td)
            proc, sysfs = setup_mock_tree(root, include_usb=True, include_ravenna=True)
            pmc = root / "pmc"
            make_mock_pmc(pmc, "LISTENING")
            conf = root / "network.conf"
            conf.write_text('OLMS_MASTER_CLOCK_SOURCE="auto"\n', encoding="utf-8")
            status = root / "clock.json"

            t0 = time.monotonic()
            res = self.run_cli(
                ["resolve", "--timeout", "1", "--json"],
                proc=proc,
                sysfs=sysfs,
                conf=conf,
                status=status,
                pmc=pmc,
            )
            elapsed = time.monotonic() - t0
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertLess(elapsed, 3.0)
            data = json.loads(status.read_text(encoding="utf-8"))
            self.assertEqual(data["active_source"], "local")
            self.assertEqual(data["active_device"], "hw:0,0")
            self.assertNotIn("RAVENNA", data["active_device"])
            self.assertFalse(data["ptp_locked"])
            self.assertTrue(data["fallback_active"])
            self.assertEqual(data["fallback_reason"], "ptp_lock_timeout")

    def test_3_auto_without_ravenna_picks_configured_bridge(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_clk3_") as td:
            root = Path(td)
            proc, sysfs = setup_mock_tree(root, include_usb=True, include_ravenna=False, include_bridge_card2=True)
            pmc = root / "pmc"
            make_mock_pmc(pmc, "SLAVE")
            conf = root / "network.conf"
            conf.write_text(
                'OLMS_MASTER_CLOCK_SOURCE="auto"\nOLMS_MASTER_CLOCK_DEVICE="hw:2,0"\n',
                encoding="utf-8",
            )
            status = root / "clock.json"

            res = self.run_cli(["resolve", "--json"], proc=proc, sysfs=sysfs, conf=conf, status=status, pmc=pmc)
            self.assertEqual(res.returncode, 0, res.stderr)
            data = json.loads(status.read_text(encoding="utf-8"))
            self.assertEqual(data["active_source"], "hw-bridge")
            self.assertEqual(data["active_device"], "hw:2,0")
            self.assertFalse(data["fallback_active"])
            self.assertFalse(data["lab_certified"])
            self.assertIn("NOT LAB-CERTIFIED", data["certification_warning"])

    def test_4_auto_usb_only_instant_no_fallback(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_clk4_") as td:
            root = Path(td)
            proc, sysfs = setup_mock_tree(root, include_usb=True)
            pmc = root / "pmc"
            make_mock_pmc(pmc, "LISTENING")
            conf = root / "network.conf"
            conf.write_text('OLMS_MASTER_CLOCK_SOURCE="auto"\nOLMS_MASTER_CLOCK_TIMEOUT_S="8"\n', encoding="utf-8")
            status = root / "clock.json"

            t0 = time.monotonic()
            res = self.run_cli(["resolve", "--json"], proc=proc, sysfs=sysfs, conf=conf, status=status, pmc=pmc)
            elapsed = time.monotonic() - t0
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertLess(elapsed, 1.0)
            data = json.loads(status.read_text(encoding="utf-8"))
            self.assertEqual(data["active_source"], "local")
            self.assertEqual(data["active_device"], "hw:0,0")
            self.assertFalse(data["fallback_active"])
            self.assertTrue(data["lab_certified"])

    def test_5_local_explicit_ignores_ptp(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_clk5_") as td:
            root = Path(td)
            proc, sysfs = setup_mock_tree(root, include_usb=True, include_ravenna=True)
            pmc = root / "pmc"
            make_mock_pmc(pmc, "SLAVE")
            conf = root / "network.conf"
            conf.write_text('OLMS_MASTER_CLOCK_SOURCE="local"\n', encoding="utf-8")
            status = root / "clock.json"

            res = self.run_cli(["resolve"], proc=proc, sysfs=sysfs, conf=conf, status=status, pmc=pmc)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stdout.strip(), "hw:0,0")
            data = json.loads(status.read_text(encoding="utf-8"))
            self.assertEqual(data["active_source"], "local")
            self.assertTrue(data["lab_certified"])

    def test_6_ptp_strict_timeout_exits_1(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_clk6_") as td:
            root = Path(td)
            proc, sysfs = setup_mock_tree(root, include_usb=True, include_ravenna=True)
            pmc = root / "pmc"
            make_mock_pmc(pmc, "LISTENING")
            conf = root / "network.conf"
            conf.write_text(
                'OLMS_MASTER_CLOCK_SOURCE="ptp-aes67"\nOLMS_MASTER_CLOCK_FALLBACK="strict"\n',
                encoding="utf-8",
            )
            status = root / "clock.json"

            res = self.run_cli(
                ["resolve", "--timeout", "1", "--json"],
                proc=proc,
                sysfs=sysfs,
                conf=conf,
                status=status,
                pmc=pmc,
            )
            self.assertEqual(res.returncode, 1)
            data = json.loads(status.read_text(encoding="utf-8"))
            self.assertEqual(data["active_source"], "none")
            self.assertEqual(data["fallback_reason"], "ptp_lock_timeout")

    def test_7_set_validation_and_conf_preservation(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_clk7_") as td:
            root = Path(td)
            proc, sysfs = setup_mock_tree(root, include_usb=True)
            pmc = root / "pmc"
            make_mock_pmc(pmc, "LISTENING")
            conf = root / "network.conf"
            conf.write_text('OLMS_NET_TOPOLOGY="B"\nOLMS_NET_AOIP_ACTIVE="1"\n', encoding="utf-8")
            status = root / "clock.json"

            for bad_dev in ("hw:1;rm -rf", "hw:1,0 && id", "plughw:0", "hw:bad/dev"):
                res = self.run_cli(
                    ["set", "hw-bridge", "--device", bad_dev],
                    proc=proc,
                    sysfs=sysfs,
                    conf=conf,
                    status=status,
                    pmc=pmc,
                )
                self.assertNotEqual(res.returncode, 0, f"should reject {bad_dev}")

            res_src = self.run_cli(["set", "dante"], proc=proc, sysfs=sysfs, conf=conf, status=status, pmc=pmc)
            self.assertNotEqual(res_src.returncode, 0)

            res_ok = self.run_cli(
                ["set", "hw-bridge", "--device", "hw:2,0", "--timeout", "5", "--fallback", "strict"],
                proc=proc,
                sysfs=sysfs,
                conf=conf,
                status=status,
                pmc=pmc,
            )
            self.assertEqual(res_ok.returncode, 0, res_ok.stderr)
            text = conf.read_text(encoding="utf-8")
            self.assertIn('OLMS_NET_TOPOLOGY="B"', text)
            self.assertIn('OLMS_NET_AOIP_ACTIVE="1"', text)
            self.assertIn('OLMS_MASTER_CLOCK_SOURCE="hw-bridge"', text)
            self.assertIn('OLMS_MASTER_CLOCK_DEVICE="hw:2,0"', text)
            self.assertIn('OLMS_MASTER_CLOCK_TIMEOUT_S="5"', text)
            self.assertIn('OLMS_MASTER_CLOCK_FALLBACK="strict"', text)

    def test_8_list_and_status_json_certification_flags(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_clk8_") as td:
            root = Path(td)
            proc, sysfs = setup_mock_tree(root, include_usb=True, include_ravenna=True, include_bridge_card2=True)
            pmc = root / "pmc"
            make_mock_pmc(pmc, "LISTENING")
            conf = root / "network.conf"
            conf.write_text('OLMS_MASTER_CLOCK_SOURCE="hw-bridge"\nOLMS_MASTER_CLOCK_DEVICE="hw:2,0"\n', encoding="utf-8")
            status = root / "clock.json"

            r_list = self.run_cli(["list", "--json"], proc=proc, sysfs=sysfs, conf=conf, status=status, pmc=pmc)
            self.assertEqual(r_list.returncode, 0, r_list.stderr)
            items = json.loads(r_list.stdout)
            by_src = {x["source"]: x for x in items}
            self.assertTrue(by_src["local"]["lab_certified"])
            self.assertFalse(by_src["ptp-aes67"]["lab_certified"])
            self.assertFalse(by_src["hw-bridge"]["lab_certified"])

            r_st = self.run_cli(["status", "--json"], proc=proc, sysfs=sysfs, conf=conf, status=status, pmc=pmc)
            self.assertEqual(r_st.returncode, 0, r_st.stderr)
            st = json.loads(r_st.stdout)
            self.assertEqual(st["configured_source"], "hw-bridge")
            self.assertFalse(st["lab_certified"])
            self.assertIn("NOT LAB-CERTIFIED", st["certification_warning"])


if __name__ == "__main__":
    unittest.main(verbosity=2)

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

"""Isolated /tmp/ unit tests for lib/olms/usb-auth-reset.py (Option A)."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
HELPER = REPO_ROOT / "lib" / "olms" / "usb-auth-reset.py"
VALIDATOR = REPO_ROOT / "tools" / "olms-auth-validate.py"


def write_auth(path: Path, master_pin: str) -> None:
    data = {
        "version": 1,
        "users": {
            "admin": {
                "label": "Master",
                "role": "master",
                "passcode": master_pin,
                "enabled": True,
                "aux_sends": [],
            }
        },
    }
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def run_helper(
    scan_dir: Path,
    auth_file: Path,
    status_file: Path,
    notice_file: Path,
    mode: str,
) -> subprocess.CompletedProcess:
    return subprocess.run(
        [
            sys.executable,
            str(HELPER),
            "--scan-dir",
            str(scan_dir),
            "--mode",
            mode,
            "--auth-file",
            str(auth_file),
            "--status-file",
            str(status_file),
            "--notice-file",
            str(notice_file),
            "--validator",
            str(VALIDATOR),
        ],
        capture_output=True,
        text=True,
        timeout=15,
        check=False,
    )


class TestUsbAuthReset(unittest.TestCase):
    def test_boot_reset_consumes_marker_and_creates_backup_and_notice(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_usb_reset_") as td:
            root = Path(td)
            usb = root / "usb"
            usb.mkdir()
            marker = usb / "OLMS-AUTH-RESET"
            marker.write_text("", encoding="utf-8")
            auth = root / "auth.json"
            status = root / "status.json"
            notice = root / "notice.json"
            write_auth(auth, "9876")

            res = run_helper(usb, auth, status, notice, "boot")
            self.assertEqual(res.returncode, 0, res.stderr + res.stdout)

            updated = json.loads(auth.read_text(encoding="utf-8"))
            self.assertEqual(updated["users"]["admin"]["passcode"], "0000")
            self.assertEqual(updated["users"]["foh"]["passcode"], "1000")
            self.assertEqual(updated["users"]["monitor"]["passcode"], "2000")
            self.assertEqual(len(updated["users"]), 4)

            backups = list(root.glob("auth.json.bak.*"))
            self.assertEqual(len(backups), 1)
            self.assertFalse(marker.exists())
            done = usb / "OLMS-AUTH-RESET.done"
            self.assertTrue(done.is_file())
            self.assertIn("consumed_at=", done.read_text(encoding="utf-8"))

            notice_data = json.loads(notice.read_text(encoding="utf-8"))
            self.assertEqual(notice_data["source"], "usb")
            self.assertEqual(notice_data["mode"], "boot")
            self.assertTrue(notice_data["reset_at"])

    def test_idempotent_second_boot_with_done_marker_only(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_usb_reset_") as td:
            root = Path(td)
            usb = root / "usb"
            usb.mkdir()
            (usb / "OLMS-AUTH-RESET.done").write_text("consumed_at=prev\n", encoding="utf-8")
            auth = root / "auth.json"
            status = root / "status.json"
            notice = root / "notice.json"
            write_auth(auth, "7777")

            res = run_helper(usb, auth, status, notice, "boot")
            self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
            updated = json.loads(auth.read_text(encoding="utf-8"))
            self.assertEqual(updated["users"]["admin"]["passcode"], "7777")
            self.assertFalse(notice.exists())

    def test_hotplug_allowed_in_config_mode(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_usb_reset_") as td:
            root = Path(td)
            usb = root / "usb"
            usb.mkdir()
            (usb / "OLMS-AUTH-RESET").write_text("", encoding="utf-8")
            auth = root / "auth.json"
            status = root / "status.json"
            notice = root / "notice.json"
            write_auth(auth, "4321")
            status.write_text(json.dumps({"op_state": "config", "ready": True}), encoding="utf-8")

            res = run_helper(usb, auth, status, notice, "hotplug")
            self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
            updated = json.loads(auth.read_text(encoding="utf-8"))
            self.assertEqual(updated["users"]["admin"]["passcode"], "0000")
            self.assertTrue((usb / "OLMS-AUTH-RESET.done").is_file())
            self.assertTrue(notice.is_file())

    def test_hotplug_blocked_in_show_mode(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_usb_reset_") as td:
            root = Path(td)
            usb = root / "usb"
            usb.mkdir()
            marker = usb / "OLMS-AUTH-RESET"
            marker.write_text("", encoding="utf-8")
            auth = root / "auth.json"
            status = root / "status.json"
            notice = root / "notice.json"
            write_auth(auth, "5555")
            status.write_text(json.dumps({"op_state": "show", "ready": True}), encoding="utf-8")

            res = run_helper(usb, auth, status, notice, "hotplug")
            self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
            updated = json.loads(auth.read_text(encoding="utf-8"))
            self.assertEqual(updated["users"]["admin"]["passcode"], "5555")
            self.assertTrue(marker.is_file())
            self.assertFalse(notice.exists())

    def test_boot_blocked_when_live_show_already_ready(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_usb_reset_") as td:
            root = Path(td)
            usb = root / "usb"
            usb.mkdir()
            marker = usb / "OLMS-AUTH-RESET"
            marker.write_text("", encoding="utf-8")
            auth = root / "auth.json"
            status = root / "status.json"
            notice = root / "notice.json"
            write_auth(auth, "6666")
            status.write_text(json.dumps({"op_state": "show", "ready": True}), encoding="utf-8")

            res = run_helper(usb, auth, status, notice, "boot")
            self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
            updated = json.loads(auth.read_text(encoding="utf-8"))
            self.assertEqual(updated["users"]["admin"]["passcode"], "6666")
            self.assertTrue(marker.is_file())
            self.assertFalse(notice.exists())

    def test_rejects_symlink_and_oversized_marker(self) -> None:
        with tempfile.TemporaryDirectory(prefix="olms_usb_reset_") as td:
            root = Path(td)
            usb = root / "usb"
            usb.mkdir()
            target = root / "real.txt"
            target.write_text("", encoding="utf-8")
            marker = usb / "OLMS-AUTH-RESET"
            os.symlink(target, marker)

            auth = root / "auth.json"
            status = root / "status.json"
            notice = root / "notice.json"
            write_auth(auth, "8888")

            res = run_helper(usb, auth, status, notice, "boot")
            self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
            self.assertEqual(json.loads(auth.read_text(encoding="utf-8"))["users"]["admin"]["passcode"], "8888")
            self.assertTrue(os.path.islink(marker))
            self.assertFalse(notice.exists())

            marker.unlink()
            marker.write_bytes(b"x" * 5000)
            res2 = run_helper(usb, auth, status, notice, "boot")
            self.assertEqual(res2.returncode, 0, res2.stderr + res2.stdout)
            self.assertEqual(json.loads(auth.read_text(encoding="utf-8"))["users"]["admin"]["passcode"], "8888")
            self.assertTrue(marker.is_file())
            self.assertFalse(notice.exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)

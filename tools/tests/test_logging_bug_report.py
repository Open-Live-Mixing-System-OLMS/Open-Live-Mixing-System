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

"""Isolated /tmp/ test suite for FlightRecorder, crash-recorder.sh, and olms-bug-report.sh."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "lib" / "olms"))

from flight_recorder import FlightRecorder, restore_crash_state_if_pending  # noqa: E402


class TestLoggingAndBugReport(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="olms_log_test_"))
        self.etc = self.tmp / "etc"
        self.run = self.tmp / "run"
        self.reports = self.tmp / "reports"
        self.etc.mkdir(parents=True)
        self.run.mkdir(parents=True)
        (self.reports / "crashes").mkdir(parents=True)
        (self.reports / "bundles").mkdir(parents=True)
        (self.etc / "tls").mkdir(parents=True)

        self.secret_pw = "SuperSecretStagePass99!"
        self.secret_tok = "tok_ultra_private_abc123"
        self.secret_pin = "847291"
        self.secret_psk = "WifiTopSecretPassphrase2027"
        self.secret_key_marker = "BEGIN RSA PRIVATE KEY"

        (self.etc / "auth.json").write_text(json.dumps({
            "users": {
                "admin": {"password": self.secret_pw, "role": "master", "token": self.secret_tok},
                "mus": {"password": f"pw_{self.secret_pin}", "pin": self.secret_pin, "role": "musician", "aux_sends": [1]},
            }
        }), encoding="utf-8")
        (self.etc / "media-gateway.conf").write_text(
            f'OLMS_MG_PORT=8081\nOLMS_MG_SECRET="{self.secret_psk}"\nOLMS_KEY_LABEL="OLMS-KEY"\n',
            encoding="utf-8",
        )
        (self.etc / "wpa_supplicant.conf").write_text(f'psk="{self.secret_psk}"\n', encoding="utf-8")
        (self.etc / "tls" / "server.key").write_text(f"-----{self.secret_key_marker}-----\nFAKEKEYDATA\n", encoding="utf-8")
        (self.etc / "certified-versions.env").write_text("OLMS_TEST_VER=2.0\n", encoding="utf-8")
        (self.etc / "song.wav").write_bytes(b"RIFFWAVEFAKE")
        (self.reports / "crashes" / "take.rf64").write_bytes(b"RF64FAKE")
        (self.reports / "crashes" / "track.mp3").write_bytes(b"ID3FAKE")

        (self.run / "control-hub.json").write_text(json.dumps({
            "connected": True,
            "cpu_load_pct": 14.5,
            "cb_max_us_window": 182.4,
            "cb_spike_count": 0,
            "xrun_count": 0,
            "sandbox_fault_mask": 0,
            "sandbox_fault_count": 0,
            "sandbox_restart_count": 0,
            "stalled": False,
            "ws_clients": 3,
        }), encoding="utf-8")
        (self.run / "status.json").write_text(json.dumps({"mode": "prod", "op_state": "config", "ready": True}), encoding="utf-8")

        self.env = os.environ.copy()
        self.env.update({
            "OLMS_ETC_DIR": str(self.etc),
            "OLMS_RUN_DIR": str(self.run),
            "OLMS_REPORTS_DIR": str(self.reports),
            "OLMS_CRASH_STATE_FILE": str(self.run / "crash-state.json"),
            "OLMS_HEALTH_PID_FILE": str(self.run / "nonexistent.pid"),
            "OLMS_SKIP_SYSTEMCTL": "1",
            "OLMS_SKIP_JOURNALCTL": "1",
            "OLMS_SKIP_HW_PROBES": "1",
        })

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_1_flight_recorder_ring_wrap_and_zero_steady_disk_write(self):
        fr = FlightRecorder(capacity=900, run_dir=self.run, reports_dir=self.reports)
        for i in range(950):
            s = fr.collect_sample(cpu_temp_c=45 + (i % 10), now_ts=1000.0 + i, usb_audio_ok=True, nic_carrier=True)
            res = fr.record(s, allow_auto_flush=True)
            self.assertIsNone(res)
        self.assertFalse(fr.output_path.exists())
        self.assertEqual(len(fr.samples), 900)
        self.assertEqual(fr.samples[0]["ts"], 1050.0)
        self.assertEqual(fr.samples[-1]["ts"], 1949.0)
        spike = fr.collect_sample(cpu_temp_c=60, now_ts=2000.0, usb_audio_ok=True, nic_carrier=True)
        spike["xruns"] = 1
        reason = fr.record(spike, allow_auto_flush=True)
        self.assertEqual(reason, "xrun_spike")
        self.assertTrue(fr.output_path.is_file())
        flushed = json.loads(fr.output_path.read_text(encoding="utf-8"))
        self.assertEqual(flushed["sample_count"], 900)
        self.assertEqual(flushed["capacity"], 900)

    def test_2_crash_recorder_raise_restore_ack_and_prune_10(self):
        cr = str(REPO_ROOT / "lib" / "olms" / "crash-recorder.sh")
        for i in range(13):
            r = subprocess.run([cr, "record", f"olms-test-{i}.service"], env=self.env, capture_output=True, text=True, check=True)
            state = json.loads(r.stdout)
            self.assertTrue(state["unclean_exit"])
            self.assertFalse(state["acknowledged"])

        json_summaries = list((self.reports / "crashes").glob("crash-*.json"))
        self.assertLessEqual(len(json_summaries), 10)

        (self.run / "crash-state.json").unlink()
        restored = restore_crash_state_if_pending(self.run, self.reports)
        self.assertTrue(restored)
        cur = json.loads((self.run / "crash-state.json").read_text(encoding="utf-8"))
        self.assertTrue(cur["unclean_exit"])

        r_ack = subprocess.run([cr, "ack"], env=self.env, capture_output=True, text=True, check=True)
        acked = json.loads(r_ack.stdout)
        self.assertFalse(acked["unclean_exit"])
        self.assertTrue(acked["acknowledged"])

    def test_3_bug_report_preview_creates_no_archive(self):
        br = str(REPO_ROOT / "tools" / "olms-bug-report.sh")
        r = subprocess.run([br, "--preview", "--json"], env=self.env, capture_output=True, text=True, check=True)
        data = json.loads(r.stdout)
        self.assertTrue(data["preview"])
        self.assertGreater(data["file_count"], 0)
        self.assertGreater(data["redactions_applied"], 0)
        self.assertEqual(list((self.reports / "bundles").glob("*.tar.gz")), [])

    def test_4_bug_report_redacts_secrets_excludes_keys_and_audio(self):
        br = str(REPO_ROOT / "tools" / "olms-bug-report.sh")
        ce_file = self.tmp / "client-errors.json"
        ce_file.write_text(json.dumps({"count": 1, "errors": [{"message": f"oops token={self.secret_tok}"}]}), encoding="utf-8")
        env = dict(self.env, OLMS_CLIENT_ERRORS_FILE=str(ce_file))

        out_arc = self.tmp / "export.tar.gz"
        r = subprocess.run(
            [br, "--out", str(out_arc), "--category", "audio", "--note", f"test leak {self.secret_pw}", "--json"],
            env=env, capture_output=True, text=True, check=True,
        )
        meta = json.loads(r.stdout)
        self.assertTrue(meta["ok"])
        self.assertTrue(out_arc.is_file())

        forbidden_vals = [self.secret_pw, self.secret_tok, self.secret_pin, self.secret_psk, self.secret_key_marker, "FAKEKEYDATA"]
        with tarfile.open(out_arc, "r:gz") as tf:
            names = tf.getnames()
            for name in names:
                self.assertFalse(name.endswith((".key", ".wav", ".rf64", ".mp3")), f"forbidden file leaked: {name}")
                self.assertNotIn("wpa_supplicant", name)
                member = tf.extractfile(name)
                if member is None:
                    continue
                content = member.read().decode("utf-8", errors="replace")
                for secret in forbidden_vals:
                    self.assertNotIn(secret, content, f"secret leaked inside {name}")
            self.assertIn("olms-bug-report/config/auth.json", names)
            auth_txt = tf.extractfile("olms-bug-report/config/auth.json").read().decode("utf-8")
            self.assertIn("[REDACTED]", auth_txt)
            mg_txt = tf.extractfile("olms-bug-report/config/media-gateway.conf").read().decode("utf-8")
            self.assertIn('OLMS_KEY_LABEL="OLMS-KEY"', mg_txt)
            self.assertIn('OLMS_MG_SECRET="[REDACTED]"', mg_txt)

    def test_5_bug_report_prunes_bundles_to_5(self):
        br = str(REPO_ROOT / "tools" / "olms-bug-report.sh")
        for i in range(7):
            p = self.reports / "bundles" / f"olms-bug-report-20270101-00000{i}.tar.gz"
            p.write_bytes(b"fake")
            os.utime(p, (1000 + i, 1000 + i))
        subprocess.run([br, "--json"], env=self.env, capture_output=True, text=True, check=True)
        bundles = list((self.reports / "bundles").glob("olms-bug-report-*.tar.gz"))
        self.assertLessEqual(len(bundles), 5)


if __name__ == "__main__":
    unittest.main(verbosity=2)

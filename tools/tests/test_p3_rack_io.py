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

"""Isolated /tmp/ test suite for P3-01 Step 5G / ADR-016:
Analog Insert Hosting & Link-Aware Dynamic Hybrid / Replacement I/O on Slave Hosts.
"""

import json
import math
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
RACK_IO = REPO / "lib" / "olms" / "rack-io.py"
IRQ_PIN = REPO / "lib" / "olms" / "irq-pinning.sh"
MIRROR = REPO / "lib" / "olms" / "aoip-mirror.py"


def _make_fake_audio_detect(path: Path, cards):
    code = f"""#!/usr/bin/env python3
import json, sys
if len(sys.argv) >= 2 and sys.argv[1] == "list":
    print({json.dumps(json.dumps(cards))})
elif len(sys.argv) >= 2 and sys.argv[1] == "irq-targets":
    print("pcie 42 snd_hdsp")
else:
    print("[]")
"""
    path.write_text(code, encoding="utf-8")
    path.chmod(0o755)


class TestRackIoAdr016(unittest.TestCase):
    def _env(self, td: Path, carrier: str = "1", op_state: str = "config", cards=None, net_role: str = "plugin-rack", redundancy: str = "primary"):
        sys_root = td / "sys"
        nic_dir = sys_root / "class" / "net" / "enp1s0"
        nic_dir.mkdir(parents=True, exist_ok=True)
        (nic_dir / "carrier").write_text(carrier + "\n", encoding="utf-8")

        net_conf = td / "network.conf"
        net_conf.write_text(
            f'OLMS_NET_NODE_ROLE="{net_role}"\n'
            f'OLMS_NET_AUDIO_NIC="enp1s0"\n'
            f'OLMS_NET_AOIP_ACTIVE="1"\n'
            f'OLMS_NET_REDUNDANCY_MODE="{redundancy}"\n',
            encoding="utf-8",
        )
        olms_status = td / "status.json"
        olms_status.write_text(json.dumps({"op_state": op_state}), encoding="utf-8")

        ad_bin = td / "audio-detect.py"
        if cards is None:
            cards = [{
                "card": 1,
                "bus": "usb",
                "name": "Scarlett 2i2",
                "driver": "snd_usb_audio",
                "id": "1235:8210",
                "capture_ch": 2,
                "playback_ch": 2,
                "certified_in_lab": True,
                "warnings": [],
            }]
        _make_fake_audio_detect(ad_bin, cards)

        env = os.environ.copy()
        env.update({
            "OLMS_RACK_IO_CONF": str(td / "rack-io.json"),
            "OLMS_RACK_IO_STATUS": str(td / "rack-io-status.json"),
            "OLMS_NETWORK_CONF": str(net_conf),
            "OLMS_STATUS_FILE": str(olms_status),
            "OLMS_SYS_ROOT": str(sys_root),
            "OLMS_PROC_ROOT": str(td / "proc"),
            "OLMS_AUDIO_DETECT_BIN": str(ad_bin),
            "OLMS_RACK_OSC_PORT": "0",
        })
        return env

    def _run(self, env, *args):
        return subprocess.run([sys.executable, str(RACK_IO), *args], env=env, text=True, capture_output=True)

    def test_1_master_role_rejected(self):
        with tempfile.TemporaryDirectory() as d:
            td = Path(d)
            env = self._env(td, net_role="master")
            (td / "rack-io.json").write_text(json.dumps({"host_role": "master", "host_io_mode": "aoip_only"}), encoding="utf-8")
            r = self._run(env, "status", "--json")
            self.assertEqual(r.returncode, 2, r.stderr)
            self.assertIn("REJECTED_MASTER_ROLE", r.stderr)

    def test_2_uncabled_aoip_auto_fallback_local_and_demotes_redundancy(self):
        with tempfile.TemporaryDirectory() as d:
            td = Path(d)
            env = self._env(td, carrier="0", op_state="config", redundancy="primary")
            r = self._run(env, "status", "--json")
            self.assertEqual(r.returncode, 0, r.stderr)
            st = json.loads(r.stdout)
            self.assertEqual(st["active_mode"], "local_only")
            self.assertTrue(st["auto_fallback_local"])
            self.assertEqual(st["active_clock"]["owner"], "local")
            self.assertEqual(st["active_clock"]["sample_rate"], 48000)
            self.assertEqual(st["redundancy"]["effective_mode"], "state-primary")
            self.assertTrue(st["redundancy"]["demoted"])
            self.assertFalse(st["redundancy"]["audio_failover"])
            self.assertEqual(st["gate"], "YELLOW")

            rs = self._run(env, "resolve", "--json")
            self.assertEqual(rs.returncode, 0)
            rd = json.loads(rs.stdout)
            self.assertEqual(rd["backend"], "alsa")
            self.assertEqual(rd["device"], "hw:1,0")

    def test_3_cabled_aoip_hot_add_and_hybrid_modes(self):
        with tempfile.TemporaryDirectory() as d:
            td = Path(d)
            env = self._env(td, carrier="1", op_state="config", net_role="dsp-node", redundancy="standby")
            r = self._run(env, "status", "--json")
            self.assertEqual(r.returncode, 0, r.stderr)
            st = json.loads(r.stdout)
            self.assertEqual(st["active_mode"], "aoip_only")
            self.assertTrue(st["detected_local_devices"][0]["new_unassigned"])
            self.assertFalse(st["hotplug_suppressed"])
            self.assertEqual(st["redundancy"]["effective_mode"], "standby")
            self.assertTrue(st["redundancy"]["audio_failover"])

            # In SHOW MODE hot-plug banner MUST be suppressed!
            (td / "status.json").write_text(json.dumps({"op_state": "show"}), encoding="utf-8")
            rs = self._run(env, "status", "--json")
            st_show = json.loads(rs.stdout)
            self.assertFalse(st_show["detected_local_devices"][0]["new_unassigned"])
            self.assertTrue(st_show["hotplug_suppressed"])

            # Back to CONFIG MODE -> hybrid_aoip_primary exposes local ASRC
            (td / "status.json").write_text(json.dumps({"op_state": "config"}), encoding="utf-8")
            m1 = self._run(env, "mode", "hybrid-aoip", "--role", "dsp-node", "--integrate", "--device", "hw:1,0")
            self.assertEqual(m1.returncode, 0, m1.stderr)
            st_ha = json.loads(self._run(env, "status", "--json").stdout)
            self.assertEqual(st_ha["active_mode"], "hybrid_aoip_primary")
            self.assertEqual(len(st_ha["asrc_paths"]), 1)
            self.assertEqual(st_ha["redundancy"]["effective_mode"], "state-standby")

            # hybrid_local_primary on dsp-node auto-selects zita-njbridge (ADR-015)
            m2 = self._run(env, "mode", "hybrid-local", "--role", "dsp-node", "--integrate", "--device", "hw:1,0", "--sr", "96000")
            self.assertEqual(m2.returncode, 0, m2.stderr)
            st_hl = json.loads(self._run(env, "status", "--json").stdout)
            self.assertEqual(st_hl["active_mode"], "hybrid_local_primary")
            self.assertEqual(st_hl["active_clock"]["aoip_transport"], "zita-njbridge")
            self.assertEqual(st_hl["active_clock"]["sample_rate"], 96000)

    def test_4_replace_preserves_overflow_slots_and_revert_aoip(self):
        with tempfile.TemporaryDirectory() as d:
            td = Path(d)
            env = self._env(td, carrier="1", op_state="config")
            # Seed 6 AoIP slots
            for i in range(1, 7):
                r = self._run(env, "slot", str(i), "--transport", "aoip", "--insert-role", "serial_insert")
                self.assertEqual(r.returncode, 0, r.stderr)

            # Replace AoIP with 2-ch local card -> slots 3..6 become unpatched_overflow
            m = self._run(env, "mode", "local-only", "--replace", "--device", "hw:1,0", "--sr", "96000", "--profile-name", "club_2ch")
            self.assertEqual(m.returncode, 0, m.stderr)
            st = json.loads(self._run(env, "status", "--json").stdout)
            self.assertEqual(st["active_mode"], "local_only")
            self.assertEqual(st["active_clock"]["sample_rate"], 96000)
            self.assertEqual(st["unpatched_overflow_slots"], [3, 4, 5, 6])
            self.assertEqual(len(st["slots"]), 6)
            self.assertTrue(st["revert_aoip_available"])

            # 1-click revert-aoip restores all 6 AoIP slots
            rv = self._run(env, "revert-aoip")
            self.assertEqual(rv.returncode, 0, rv.stderr)
            st2 = json.loads(self._run(env, "status", "--json").stdout)
            self.assertEqual(st2["active_mode"], "aoip_only")
            self.assertEqual(st2["unpatched_overflow_slots"], [])
            self.assertEqual(len(st2["slots"]), 6)

    def test_5_show_mode_locks_structural_allows_live_safe(self):
        with tempfile.TemporaryDirectory() as d:
            td = Path(d)
            env = self._env(td, carrier="1", op_state="config")
            self._run(env, "slot", "1", "--transport", "aoip", "--insert-role", "serial_insert")
            (td / "status.json").write_text(json.dumps({"op_state": "show"}), encoding="utf-8")

            # Locked in SHOW MODE
            for cmd in (
                ("mode", "local-only"),
                ("revert-aoip",),
                ("calibrate-slot", "1"),
                ("slot", "1", "--transport", "local"),
            ):
                r = self._run(env, *cmd)
                self.assertEqual(r.returncode, 2, f"expected lock for {cmd}: {r.stdout} {r.stderr}")
                self.assertIn("LOCKED_IN_SHOW_MODE", r.stderr)

            # Live-safe trim / polarity / bypass allowed in SHOW MODE
            r_live = self._run(env, "slot", "1", "--in-trim", "3.5", "--out-trim", "-2.0", "--polarity", "on", "--bypass", "off")
            self.assertEqual(r_live.returncode, 0, r_live.stderr)
            slot = json.loads(r_live.stdout)["slot"]
            self.assertEqual(slot["in_trim_db"], 3.5)
            self.assertEqual(slot["out_trim_db"], -2.0)
            self.assertTrue(slot["polarity_invert"])
            self.assertFalse(slot["bypass"])

    def test_6_loopback_calibration_dsp_analyzer(self):
        with tempfile.TemporaryDirectory() as d:
            td = Path(d)
            env = self._env(td, carrier="0", op_state="config")
            self._run(env, "slot", "1", "--insert-role", "serial_insert")

            sr = 48000
            n = 256
            ref = [0.5 * math.sin(2.0 * math.pi * 1000.0 * i / sr) for i in range(n)]

            # Case A: -6 dB pad, 161 samples (~3.35 ms RTL), inverted polarity, clean silence
            lag = 161
            ret = [0.0] * lag + [-0.5 * x for x in ref] + [0.0] * 64
            sig_a = td / "sig_a.json"
            sig_a.write_text(json.dumps({
                "sample_rate": sr,
                "insert_role": "serial_insert",
                "ref_samples": ref,
                "ret_samples": ret,
                "silence_samples": [0.0] * 960,
            }), encoding="utf-8")
            ra = self._run(env, "calibrate-slot", "1", "--test-signal", str(sig_a), "--apply-unity")
            self.assertEqual(ra.returncode, 0, ra.stderr)
            cal = json.loads(ra.stdout)["calibration"]
            self.assertFalse(cal["tip_ring_swap_warning"])
            self.assertAlmostEqual(cal["unity_delta_db"], -6.02, delta=0.2)
            self.assertAlmostEqual(cal["recommended_out_trim_db"], 6.02, delta=0.2)
            self.assertTrue(cal["polarity_inverted_detected"])
            self.assertAlmostEqual(cal["measured_rtl_ms"], 3.354, delta=0.05)
            self.assertFalse(cal["latency_warning"])
            self.assertFalse(cal["hum_50_60hz_warning"])

            # Verify --apply-unity persisted out_trim_db into rack-io.json
            conf = json.loads((td / "rack-io.json").read_text(encoding="utf-8"))
            self.assertAlmostEqual(conf["slots"][0]["out_trim_db"], 6.02, delta=0.2)

            # Case B: open loop / swapped Tip-Ring + 50 Hz hum
            hum = [0.01 * math.sin(2.0 * math.pi * 50.0 * i / sr) for i in range(4800)]
            sig_b = td / "sig_b.json"
            sig_b.write_text(json.dumps({
                "sample_rate": sr,
                "insert_role": "serial_insert",
                "ref_samples": ref,
                "ret_samples": [0.0] * 512,
                "silence_samples": hum,
            }), encoding="utf-8")
            rb = self._run(env, "calibrate-slot", "1", "--test-signal", str(sig_b))
            cal_b = json.loads(rb.stdout)["calibration"]
            self.assertTrue(cal_b["tip_ring_swap_warning"])
            self.assertTrue(cal_b["hum_50_60hz_warning"])

            # Case C: 8.2 ms RTL flags warning on serial_insert, OK on parallel_fx
            lag_long = int(sr * 0.0082)
            ret_long = [0.0] * lag_long + ref + [0.0] * 64
            sig_c = td / "sig_c.json"
            sig_c.write_text(json.dumps({"sample_rate": sr, "insert_role": "serial_insert", "ref_samples": ref, "ret_samples": ret_long}), encoding="utf-8")
            self.assertTrue(json.loads(self._run(env, "calibrate-slot", "1", "--test-signal", str(sig_c)).stdout)["calibration"]["latency_warning"])
            sig_d = td / "sig_d.json"
            sig_d.write_text(json.dumps({"sample_rate": sr, "insert_role": "parallel_fx", "ref_samples": ref, "ret_samples": ret_long}), encoding="utf-8")
            self.assertFalse(json.loads(self._run(env, "calibrate-slot", "1", "--test-signal", str(sig_d)).stdout)["calibration"]["latency_warning"])

    def test_7_dual_irq_and_mirror_auto_demotion(self):
        with tempfile.TemporaryDirectory() as d:
            td = Path(d)
            # Simulate /proc/interrupts + smp_affinity for USB + NIC + PCIe
            proc_root = td / "proc"
            (proc_root / "irq" / "16").mkdir(parents=True)
            (proc_root / "irq" / "42").mkdir(parents=True)
            (proc_root / "irq" / "125").mkdir(parents=True)
            for num in ("16", "42", "125"):
                (proc_root / "irq" / num / "smp_affinity").write_text("0\n", encoding="utf-8")
            (proc_root / "interrupts").write_text(
                "  16:  0  0  IR-IO-APIC xhci_hcd:usb1\n"
                "  42:  0  0  PCI-MSI snd_hdsp\n"
                " 125:  0  0  PCI-MSI enp1s0\n",
                encoding="utf-8",
            )
            sys_root = td / "sys"
            (sys_root / "class" / "net" / "enp1s0").mkdir(parents=True)
            rio_conf = td / "rack-io.json"
            rio_conf.write_text(json.dumps({"host_role": "plugin-rack", "host_io_mode": "hybrid_local_primary"}), encoding="utf-8")

            env = os.environ.copy()
            env.update({
                "OLMS_PROC_ROOT": str(proc_root),
                "OLMS_SYS_ROOT": str(sys_root),
                "OLMS_RACK_IO_CONF": str(rio_conf),
                "OLMS_NET_AUDIO_NIC": "enp1s0",
                "OLMS_AOIP_ACTIVE": "0",
            })
            r = subprocess.run(["bash", str(IRQ_PIN)], env=env, text=True, capture_output=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("dual_irq=1", r.stdout + r.stderr)
            self.assertIn("NIC=1", r.stdout + r.stderr)
            self.assertIn("USB=1", r.stdout + r.stderr)

            # Verify aoip-mirror.py helper demotes Hot-Standby when local card is active
            sys.path.insert(0, str(REPO / "lib" / "olms"))
            import importlib.util
            spec = importlib.util.spec_from_file_location("aoip_mirror_mod", str(MIRROR))
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            os.environ["OLMS_RACK_IO_CONF"] = str(rio_conf)
            os.environ["OLMS_RACK_IO_STATUS"] = str(td / "no-status.json")
            self.assertTrue(mod._rack_io_has_active_local_card("plugin-rack"))
            self.assertTrue(mod._rack_io_has_active_local_card("dsp-node"))
            self.assertFalse(mod._rack_io_has_active_local_card("master"))


if __name__ == "__main__":
    unittest.main(verbosity=2)

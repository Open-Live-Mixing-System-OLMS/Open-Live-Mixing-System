#!/bin/bash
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

# Lightweight Core 0 health guard writing /run/olms/health.json periodically.
# Monitors CPU temperature, thermal throttling, / and /mnt/olms-rec space, AC/SMART status.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"

REC_MOUNT="/mnt/olms-rec"
DISK_WARN_PCT=20
DISK_CRIT_PCT=10
TEMP_WARN_C=75
TEMP_CRIT_C=85
INTERVAL_SEC="${OLMS_HEALTH_INTERVAL:-5}"

if [[ -f "${OLMS_STORAGE_CONF}" ]]; then
    # shellcheck disable=SC1090
    source "${OLMS_STORAGE_CONF}"
    REC_MOUNT="${OLMS_RECORDING_DIR:-${REC_MOUNT}}"
    DISK_WARN_PCT="${OLMS_DISK_WARN_PCT:-${DISK_WARN_PCT}}"
    DISK_CRIT_PCT="${OLMS_DISK_CRIT_PCT:-${DISK_CRIT_PCT}}"
    TEMP_WARN_C="${OLMS_TEMP_WARN_C:-${TEMP_WARN_C}}"
    TEMP_CRIT_C="${OLMS_TEMP_CRIT_C:-${TEMP_CRIT_C}}"
fi

exec python3 - "${OLMS_HEALTH_FILE}" "${REC_MOUNT}" "${DISK_WARN_PCT}" "${DISK_CRIT_PCT}" "${TEMP_WARN_C}" "${TEMP_CRIT_C}" "${INTERVAL_SEC}" <<'EOF_PY'
import datetime
import json
import os
import shutil
import signal
import sys
import tempfile
import time
from pathlib import Path

out_path = Path(sys.argv[1])
rec_mount = Path(sys.argv[2])
disk_warn = int(sys.argv[3])
disk_crit = int(sys.argv[4])
temp_warn = int(sys.argv[5])
temp_crit = int(sys.argv[6])
interval = max(1, int(sys.argv[7]))

stop_flag = False
prev_throttle = {}


def _handle(_s, _f):
    global stop_flag
    stop_flag = True


signal.signal(signal.SIGTERM, _handle)
signal.signal(signal.SIGINT, _handle)


def read_cpu_temp():
    temps = []
    for p in Path("/sys/class/hwmon").glob("hwmon*/temp*_input"):
        try:
            raw = int(p.read_text(encoding="utf-8").strip())
            if 0 < raw < 150000:
                temps.append(raw // 1000)
        except Exception:
            pass
    if not temps:
        for p in Path("/sys/class/thermal").glob("thermal_zone*/temp"):
            try:
                raw = int(p.read_text(encoding="utf-8").strip())
                if 0 < raw < 150000:
                    temps.append(raw // 1000)
            except Exception:
                pass
    return max(temps) if temps else None


def read_thermal_throttle():
    throttled = False
    for p in Path("/sys/devices/system/cpu").glob("cpu*/thermal_throttle/*_throttle_count"):
        try:
            val = int(p.read_text(encoding="utf-8").strip())
            key = str(p)
            if key in prev_throttle and val > prev_throttle[key]:
                throttled = True
            prev_throttle[key] = val
        except Exception:
            pass
    return throttled


def free_pct(path: Path):
    usage = shutil.disk_usage(str(path))
    if usage.total <= 0:
        return None
    return round((usage.free * 100.0) / usage.total, 1)


def read_ac_online():
    ps_root = Path("/sys/class/power_supply")
    if not ps_root.is_dir():
        return True
    mains = list(ps_root.glob("AC*/online")) + list(ps_root.glob("ADP*/online"))
    if not mains:
        return True
    for m in mains:
        try:
            if m.read_text(encoding="utf-8").strip() == "1":
                return True
        except Exception:
            pass
    return False


def read_smart_ok():
    bad_states = {"offline", "blocked", "transport-offline"}
    for pattern in ("sd*/device/state", "nvme*/device/state"):
        for state_file in Path("/sys/block").glob(pattern):
            try:
                st = state_file.read_text(encoding="utf-8").strip().lower()
                if st in bad_states:
                    return False
            except Exception:
                pass
    return True


while not stop_flag:
    cpu_temp = read_cpu_temp()
    throttle = read_thermal_throttle()
    root_free = free_pct(Path("/"))
    rec_mounted = rec_mount.is_dir() and os.path.ismount(str(rec_mount))
    rec_free = free_pct(rec_mount) if rec_mounted else None
    ac_online = read_ac_online()
    smart_ok = read_smart_ok()

    status = "ok"
    if (cpu_temp is not None and cpu_temp >= temp_crit) or throttle:
        status = "crit"
    elif root_free is not None and root_free <= disk_crit:
        status = "crit"
    elif rec_free is not None and rec_free <= disk_crit:
        status = "crit"
    elif (cpu_temp is not None and cpu_temp >= temp_warn) or not ac_online or not smart_ok:
        status = "warn"
    elif root_free is not None and root_free <= disk_warn:
        status = "warn"
    elif rec_free is not None and rec_free <= disk_warn:
        status = "warn"

    aoip_nodes = None
    nodes_path = Path("/run/olms/nodes.json")
    if nodes_path.is_file():
        try:
            nd = json.loads(nodes_path.read_text(encoding="utf-8"))
            age = time.time() - float(nd.get("updated_at", 0.0))
            if age < 5.0:
                peers = nd.get("nodes", [])
                online = sum(1 for n in peers if n.get("state") == "online")
                aoip_nodes = {
                    "count": len(peers),
                    "online": online,
                    "age_sec": round(max(0.0, age), 1),
                    "nodes": peers,
                }
        except Exception:
            aoip_nodes = None

    payload = {
        "cpu_temp_c": cpu_temp,
        "thermal_throttle": throttle,
        "status": status,
        "root_free_pct": root_free,
        "rec_mount": str(rec_mount),
        "rec_mounted": rec_mounted,
        "rec_free_pct": rec_free,
        "ac_online": ac_online,
        "smart_ok": smart_ok,
        "aoip_nodes": aoip_nodes,
        "updated_at": datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="seconds"),
    }

    try:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp_name = tempfile.mkstemp(dir=str(out_path.parent), prefix=f".{out_path.name}.")
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(payload, fh, indent=2)
            fh.write("\n")
        os.chmod(tmp_name, 0o664)
        os.replace(tmp_name, out_path)
    except Exception as exc:
        sys.stderr.write(f"[OLMS WARN] health-guard write failed: {exc}\n")

    for _ in range(interval):
        if stop_flag:
            break
        time.sleep(1)
EOF_PY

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

# Core 0 crash capture & /run/olms/crash-state.json manager.
# Subcommands: record <unit> | ack | status | restore

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"

ACTION="${1:-status}"
UNIT="${2:-unknown}"

exec python3 - "${ACTION}" "${UNIT}" "${OLMS_RUN_DIR}" "${OLMS_REPORTS_DIR}" "${OLMS_CRASH_STATE_FILE}" <<'EOF_PY'
import datetime
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

MAX_CRASH_SUMMARIES = 10
MAX_SANDBOX_LOG_BYTES = 512 * 1024

action = sys.argv[1]
unit = sys.argv[2]
run_dir = Path(sys.argv[3])
reports_dir = Path(sys.argv[4])
crash_state_path = Path(sys.argv[5])
crashes_dir = reports_dir / "crashes"
persist_state_path = reports_dir / "last-crash-state.json"
pid_file = Path(os.environ.get("OLMS_HEALTH_PID_FILE", str(run_dir / "health-guard.pid")))
skip_systemctl = os.environ.get("OLMS_SKIP_SYSTEMCTL", "0") == "1"
skip_journalctl = os.environ.get("OLMS_SKIP_JOURNALCTL", "0") == "1"

SECRET_LINE_RE = re.compile(
    r"((?:password|passwd|passphrase|pin|passcode|token|secret|psk|private_key)\s*[=:]\s*)(['\"]?)[^'\"\s,}]+(['\"]?)",
    re.IGNORECASE,
)


def redact_text(text: str) -> str:
    return SECRET_LINE_RE.sub(r"\1\2[REDACTED]\3", text)


def atomic_write_json(path: Path, data: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(dir=str(path.parent), prefix=f".{path.name}.")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(data, fh, indent=2)
            fh.write("\n")
        os.chmod(tmp_name, 0o664)
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def load_json(path: Path):
    try:
        if path.is_file():
            d = json.loads(path.read_text(encoding="utf-8"))
            return d if isinstance(d, dict) else None
    except Exception:
        pass
    return None


def trigger_flight_recorder_flush() -> bool:
    fr_path = reports_dir / "flight-recorder-latest.json"
    before_mtime = fr_path.stat().st_mtime if fr_path.is_file() else 0.0
    triggered = False
    flush_req_file = run_dir / "flight-recorder.flush"
    try:
        if run_dir.is_dir():
            flush_req_file.write_text(f"{time.time()}\n", encoding="utf-8")
            os.chmod(flush_req_file, 0o664)
            triggered = True
    except OSError:
        pass
    if pid_file.is_file():
        try:
            pid = int(pid_file.read_text(encoding="utf-8").strip())
            os.kill(pid, signal.SIGUSR1)
            triggered = True
        except Exception:
            pass
    if not triggered:
        return False
    deadline = time.monotonic() + 0.5
    while time.monotonic() < deadline:
        if fr_path.is_file() and fr_path.stat().st_mtime > before_mtime:
            return True
        time.sleep(0.05)
    return False


def query_unit_props(unit_name: str) -> dict:
    props = {"result": "unknown", "exit_code": "unknown", "exit_status": "unknown", "main_pid": 0}
    if skip_systemctl or not shutil.which("systemctl"):
        return props
    try:
        res = subprocess.run(
            ["systemctl", "show", unit_name, "-p", "Result,ExecMainCode,ExecMainStatus,ExecMainPID"],
            capture_output=True, text=True, timeout=3, check=False,
        )
        for line in res.stdout.splitlines():
            if "=" not in line:
                continue
            k, v = line.split("=", 1)
            if k == "Result":
                props["result"] = v
            elif k == "ExecMainCode":
                props["exit_code"] = v
            elif k == "ExecMainStatus":
                props["exit_status"] = v
            elif k == "ExecMainPID":
                try:
                    props["main_pid"] = int(v)
                except ValueError:
                    props["main_pid"] = 0
    except Exception:
        pass
    return props


def query_journal_tail(unit_name: str, lines: int = 80) -> list:
    if skip_journalctl or not shutil.which("journalctl"):
        return []
    try:
        res = subprocess.run(
            ["journalctl", "-u", unit_name, "-n", str(lines), "--no-pager", "-o", "short-iso"],
            capture_output=True, text=True, timeout=4, check=False,
        )
        return [redact_text(ln) for ln in res.stdout.splitlines()[-lines:]]
    except Exception:
        return []


def collect_recent_native_backtrace() -> dict:
    if not crashes_dir.is_dir():
        return {}
    cutoff = time.time() - 30.0
    candidates = []
    for p in crashes_dir.glob("crash-*.txt"):
        try:
            st = p.stat()
            if st.st_mtime >= cutoff:
                candidates.append((st.st_mtime, p))
        except OSError:
            pass
    if not candidates:
        return {}
    candidates.sort(reverse=True)
    bt_file = candidates[0][1]
    raw_lines = bt_file.read_text(encoding="utf-8", errors="replace").splitlines()
    symbolized = []
    addr2line = shutil.which("addr2line")
    if addr2line:
        frame_re = re.compile(r"^([^\(\s]+)\(([^)]*)\)\s+\[0x([0-9a-fA-F]+)\]")
        for ln in raw_lines[:40]:
            m = frame_re.match(ln.strip())
            if m and Path(m.group(1)).is_file():
                binary, _sym, addr = m.group(1), m.group(2), m.group(3)
                try:
                    r = subprocess.run(
                        [addr2line, "-Cf", "-e", binary, addr],
                        capture_output=True, text=True, timeout=1, check=False,
                    )
                    out = " @ ".join(x.strip() for x in r.stdout.splitlines() if x.strip() and x.strip() != "??")
                    if out:
                        symbolized.append(f"{ln} -> {out}")
                        continue
                except Exception:
                    pass
            symbolized.append(ln)
    else:
        symbolized = raw_lines[:40]
    return {"file": bt_file.name, "lines": symbolized[:40]}


def prune_crashes_dir() -> None:
    if not crashes_dir.is_dir():
        return
    json_files = sorted(crashes_dir.glob("crash-*.json"), key=lambda p: p.stat().st_mtime, reverse=True)
    txt_files = sorted(crashes_dir.glob("crash-*.txt"), key=lambda p: p.stat().st_mtime, reverse=True)
    for old in json_files[MAX_CRASH_SUMMARIES:]:
        try:
            old.unlink()
        except OSError:
            pass
    for old in txt_files[MAX_CRASH_SUMMARIES:]:
        try:
            old.unlink()
        except OSError:
            pass
    sbx_log = crashes_dir / "sandbox-events.jsonl"
    try:
        if sbx_log.is_file() and sbx_log.stat().st_size > MAX_SANDBOX_LOG_BYTES:
            rot = crashes_dir / "sandbox-events.jsonl.1"
            os.replace(sbx_log, rot)
    except OSError:
        pass


if action == "record":
    crashes_dir.mkdir(parents=True, exist_ok=True)
    flushed = trigger_flight_recorder_flush()
    now_iso = datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="seconds")
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    safe_unit = re.sub(r"[^A-Za-z0-9._@-]", "_", unit)

    props = query_unit_props(unit)
    jtail = query_journal_tail(unit, lines=80)
    bt = collect_recent_native_backtrace()

    summary_name = f"crash-{safe_unit}-{stamp}.json"
    summary_path = crashes_dir / summary_name
    idx = 1
    while summary_path.exists():
        summary_name = f"crash-{safe_unit}-{stamp}-{idx}.json"
        summary_path = crashes_dir / summary_name
        idx += 1

    summary = {
        "recorded_at": now_iso,
        "unit": unit,
        "result": props["result"],
        "exit_code": props["exit_code"],
        "exit_status": props["exit_status"],
        "main_pid": props["main_pid"],
        "flight_recorder_flushed": flushed,
        "native_backtrace": bt,
        "journal_tail": jtail,
    }
    atomic_write_json(summary_path, summary)
    prune_crashes_dir()

    prev = load_json(crash_state_path) or load_json(persist_state_path) or {}
    crash_count = int(prev.get("crash_count", 0) or 0) + 1
    state = {
        "unclean_exit": True,
        "acknowledged": False,
        "last_crash_at": now_iso,
        "failed_unit": unit,
        "result": props["result"],
        "exit_code": props["exit_code"],
        "exit_status": props["exit_status"],
        "summary_file": summary_name,
        "crash_count": crash_count,
    }
    atomic_write_json(crash_state_path, state)
    atomic_write_json(persist_state_path, state)
    print(json.dumps(state))

elif action == "ack":
    now_iso = datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="seconds")
    cur = load_json(crash_state_path) or load_json(persist_state_path) or {}
    state = {
        "unclean_exit": False,
        "acknowledged": True,
        "acknowledged_at": now_iso,
        "last_crash_at": cur.get("last_crash_at"),
        "failed_unit": cur.get("failed_unit"),
        "result": cur.get("result"),
        "exit_code": cur.get("exit_code"),
        "exit_status": cur.get("exit_status"),
        "summary_file": cur.get("summary_file"),
        "crash_count": int(cur.get("crash_count", 0) or 0),
    }
    atomic_write_json(crash_state_path, state)
    atomic_write_json(persist_state_path, state)
    print(json.dumps(state))

elif action == "restore":
    if crash_state_path.is_file():
        print(json.dumps(load_json(crash_state_path) or {}))
    else:
        p = load_json(persist_state_path)
        if p and p.get("unclean_exit") and not p.get("acknowledged"):
            atomic_write_json(crash_state_path, p)
            print(json.dumps(p))
        else:
            print(json.dumps({"unclean_exit": False, "acknowledged": True}))

elif action == "status":
    st = load_json(crash_state_path) or load_json(persist_state_path) or {
        "unclean_exit": False,
        "acknowledged": True,
        "crash_count": 0,
    }
    print(json.dumps(st, indent=2))

else:
    sys.stderr.write("Usage: crash-recorder.sh {record <unit>|ack|status|restore}\n")
    sys.exit(2)
EOF_PY

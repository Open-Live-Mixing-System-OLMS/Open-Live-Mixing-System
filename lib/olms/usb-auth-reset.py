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

"""Headless USB OLMS-AUTH-RESET factory passcode recovery helper (Core 0).

Inspects removable USB FAT32/exFAT/ext4 partitions for a regular, non-symlink
root marker file named `OLMS-AUTH-RESET` (<= 4096 bytes). Strictly hard-blocked
in SHOW MODE (zero mount, read, or RT jitter risk). On valid match, invokes
`olms-auth-validate.py --file <auth> --reset`, consumes the marker atomically
as `OLMS-AUTH-RESET.done`, and emits a non-sensitive notice JSON file.
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

MARKER_NAME = "OLMS-AUTH-RESET"
DONE_MARKER_NAME = "OLMS-AUTH-RESET.done"
MAX_MARKER_BYTES = 4096
ALLOWED_FSTYPES = {"vfat", "exfat", "ext4"}
PROTECTED_MOUNTS = {"/", "/boot", "/boot/efi", "/home", "/var"}


def log_info(msg: str) -> None:
    print(f"[OLMS AUTH-RESET] {msg}", flush=True)


def log_warn(msg: str) -> None:
    print(f"[OLMS AUTH-RESET WARN] {msg}", file=sys.stderr, flush=True)


def read_status(status_file: Path) -> dict:
    if not status_file.is_file():
        return {}
    try:
        data = json.loads(status_file.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except Exception:
        return {}


def is_reset_allowed(mode: str, status_file: Path) -> tuple[bool, str]:
    """Fail-safe SHOW MODE guard evaluated before any mount or disk access."""
    data = read_status(status_file)
    if not data:
        return True, "no status file (early boot or uninitialized)"

    op_state = str(data.get("op_state", "")).strip().lower()
    run_mode = str(data.get("mode", "")).strip().lower()
    ready = bool(data.get("ready", False))

    if op_state == "show":
        if mode == "hotplug":
            return False, "hard-blocked in SHOW MODE (hotplug)"
        if ready:
            return False, "hard-blocked in SHOW MODE (live engine already ready)"
        return True, "early boot before engine ready"

    if mode == "hotplug":
        if op_state in ("config", "") or run_mode in ("idle", "setup", ""):
            return True, f"allowed in hotplug (op_state={op_state!r}, mode={run_mode!r})"
        return False, f"ignored in hotplug (op_state={op_state!r}, mode={run_mode!r})"

    return True, f"allowed in boot (op_state={op_state!r}, mode={run_mode!r})"


def parse_proc_mounts() -> dict[str, str]:
    mounts: dict[str, str] = {}
    try:
        with open("/proc/mounts", "r", encoding="utf-8") as fh:
            for line in fh:
                parts = line.split()
                if len(parts) >= 2:
                    dev = parts[0]
                    mnt = parts[1].replace("\\040", " ")
                    mounts[dev] = mnt
    except OSError:
        pass
    return mounts


def _walk_lsblk(nodes: list[dict], parent_tran: str, parent_rm: bool, out: list[dict]) -> None:
    for node in nodes:
        tran = str(node.get("tran") or parent_tran or "").lower()
        rm_raw = node.get("rm")
        rm = bool(rm_raw) if rm_raw is not None else parent_rm
        ntype = str(node.get("type") or "").lower()
        fstype = str(node.get("fstype") or "").lower()
        path = str(node.get("path") or "")
        mountpoint = str(node.get("mountpoint") or "")

        if ntype == "part" and fstype in ALLOWED_FSTYPES and path:
            is_usb = (tran == "usb") or (rm and parent_tran == "usb")
            if is_usb and mountpoint not in PROTECTED_MOUNTS:
                out.append({
                    "path": path,
                    "fstype": fstype,
                    "mountpoint": mountpoint,
                })

        children = node.get("children")
        if isinstance(children, list) and children:
            _walk_lsblk(children, tran, rm, out)


def discover_usb_partitions() -> list[dict]:
    try:
        res = subprocess.run(
            ["lsblk", "-J", "-o", "NAME,PATH,RM,TRAN,TYPE,FSTYPE,MOUNTPOINT"],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
    except Exception as exc:
        log_warn(f"lsblk unavailable: {exc}")
        return []
    if res.returncode != 0:
        log_warn(f"lsblk failed (rc={res.returncode}): {res.stderr.strip()}")
        return []
    try:
        payload = json.loads(res.stdout)
    except json.JSONDecodeError as exc:
        log_warn(f"invalid lsblk JSON: {exc}")
        return []
    devs = payload.get("blockdevices")
    if not isinstance(devs, list):
        return []
    found: list[dict] = []
    _walk_lsblk(devs, "", False, found)
    return found


def write_atomic_json(path: Path, data: dict, mode: int = 0o644) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.", dir=str(path.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(data, fh, indent=2)
            fh.write("\n")
            fh.flush()
            os.fsync(fh.fileno())
        os.chmod(tmp_name, mode)
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def validate_marker(root: Path) -> Path | None:
    marker = root / MARKER_NAME
    if not os.path.lexists(marker):
        return None
    if os.path.islink(marker):
        log_warn(f"skipping symlink marker {marker}")
        return None
    if not os.path.isfile(marker):
        log_warn(f"skipping non-regular marker {marker}")
        return None
    try:
        st = os.lstat(marker)
    except OSError as exc:
        log_warn(f"cannot stat marker {marker}: {exc}")
        return None
    if st.st_size > MAX_MARKER_BYTES:
        log_warn(f"skipping oversized marker {marker} ({st.st_size} bytes > {MAX_MARKER_BYTES})")
        return None
    return marker


def consume_marker(marker: Path, ts: str, backup: str) -> None:
    done = marker.parent / DONE_MARKER_NAME
    os.replace(marker, done)
    note = f"consumed_at={ts}\nbackup={backup}\n"
    try:
        with open(done, "w", encoding="utf-8") as fh:
            fh.write(note)
            fh.flush()
            os.fsync(fh.fileno())
    except OSError as exc:
        log_warn(f"could not write completion note to {done}: {exc}")
    try:
        os.sync()
    except OSError:
        pass


def parse_backup_path(output: str) -> str:
    m = re.search(r"backup:\s*([^\s\)]+)", output)
    return m.group(1) if m else ""


def run_reset(
    root: Path,
    target_label: str,
    mode: str,
    auth_file: Path,
    notice_file: Path,
    validator: Path,
) -> bool:
    marker = validate_marker(root)
    if marker is None:
        return False

    if not validator.is_file():
        log_warn(f"validator not found: {validator}")
        return False

    cmd = [sys.executable, str(validator), "--file", str(auth_file), "--reset"]
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=15, check=False)
    combined = (res.stdout or "") + "\n" + (res.stderr or "")
    if res.returncode != 0:
        log_warn(f"auth-reset failed (rc={res.returncode}): {combined.strip()}")
        return False

    ts = datetime.now(timezone.utc).isoformat()
    backup = parse_backup_path(combined)
    consume_marker(marker, ts, backup)
    write_atomic_json(
        notice_file,
        {
            "reset_at": ts,
            "source": "usb",
            "mode": mode,
            "target": target_label,
            "backup": backup,
        },
        mode=0o644,
    )
    log_info(f"factory passcode reset completed via {target_label} (mode={mode}, backup={backup or 'none'})")
    return True


def inspect_block_device(
    dev_path: str,
    mode: str,
    auth_file: Path,
    notice_file: Path,
    validator: Path,
    known_mount: str = "",
) -> bool:
    if not dev_path.startswith("/dev/"):
        log_warn(f"ignoring unexpected device path: {dev_path}")
        return False

    mounts = parse_proc_mounts()
    mnt_str = known_mount or mounts.get(dev_path, "")
    if mnt_str in PROTECTED_MOUNTS:
        log_warn(f"ignoring protected mountpoint {mnt_str} for {dev_path}")
        return False

    if mnt_str:
        return run_reset(Path(mnt_str), dev_path, mode, auth_file, notice_file, validator)

    tmp_base = "/run/olms" if os.path.isdir("/run/olms") else tempfile.gettempdir()
    tmp_mnt = tempfile.mkdtemp(prefix="usb-auth-reset-", dir=tmp_base)
    mounted = False
    try:
        mres = subprocess.run(
            ["mount", "-o", "rw,nosuid,nodev,noexec,sync", dev_path, tmp_mnt],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        if mres.returncode != 0:
            log_warn(f"mount failed for {dev_path}: {mres.stderr.strip()}")
            return False
        mounted = True
        return run_reset(Path(tmp_mnt), dev_path, mode, auth_file, notice_file, validator)
    finally:
        if mounted:
            subprocess.run(["umount", tmp_mnt], capture_output=True, text=True, timeout=10, check=False)
        try:
            os.rmdir(tmp_mnt)
        except OSError:
            pass


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="OLMS headless USB factory passcode reset helper.")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--boot", action="store_true", help="Scan attached USB partitions (early boot).")
    group.add_argument("--device", help="Inspect a single USB block partition (udev hot-plug).")
    group.add_argument("--scan-dir", help="Inspect a directory directly (hermetic testing).")
    parser.add_argument("--mode", choices=("boot", "hotplug"), default=None)
    parser.add_argument("--auth-file", default="/etc/olms/auth.json")
    parser.add_argument("--status-file", default="/run/olms/status.json")
    parser.add_argument("--notice-file", default="/run/olms/auth-reset-notice.json")
    parser.add_argument("--validator", default="/usr/share/olms/tools/olms-auth-validate.py")
    args = parser.parse_args(argv)

    if args.mode:
        mode = args.mode
    elif args.boot:
        mode = "boot"
    else:
        mode = "hotplug"

    status_file = Path(args.status_file)
    allowed, reason = is_reset_allowed(mode, status_file)
    if not allowed:
        log_info(f"skipping reset: {reason}")
        return 0

    auth_file = Path(args.auth_file)
    notice_file = Path(args.notice_file)
    validator = Path(args.validator)

    if args.scan_dir:
        scan_path = Path(args.scan_dir)
        run_reset(scan_path, str(scan_path), mode, auth_file, notice_file, validator)
        return 0

    if args.device:
        inspect_block_device(args.device, mode, auth_file, notice_file, validator)
        return 0

    for part in discover_usb_partitions():
        if inspect_block_device(
            part["path"],
            mode,
            auth_file,
            notice_file,
            validator,
            known_mount=part.get("mountpoint", ""),
        ):
            break
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

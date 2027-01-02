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

"""Validate and reset /etc/olms/auth.json schema using Python 3 stdlib (zero jq).

Enforces osc-lua-api.md §3 single-field passcode login:
  - One unique non-empty passcode across all enabled profiles
  - Transitional read compatibility for legacy `password` field
  - 4 roles: master, foh, monitor, musician (zero active default musicians)
  - Soft warning (non-blocking) when master still uses default passcode "0000"
  - Preserves unknown extra fields cleanly for forward compatibility with X-OLMS
"""

import argparse
import datetime
import json
import os
import shutil
import sys
import tempfile
from pathlib import Path

VALID_ROLES = {"master", "musician", "foh", "monitor"}
MAX_USERS = 20
MAX_AUX = 16
MAX_CHANNELS = 48
DEFAULT_MASTER_PASSCODE = "0000"


def _is_strict_int(val):
    return isinstance(val, int) and not isinstance(val, bool)


def default_auth_data():
    return {
        "users": {
            "admin": {
                "label": "Master",
                "passcode": "0000",
                "role": "master",
                "enabled": True,
                "token": "tok_olms_master_default",
            },
            "foh": {
                "label": "FOH",
                "passcode": "1000",
                "role": "foh",
                "enabled": True,
                "token": "tok_olms_foh_default",
            },
            "monitor": {
                "label": "Monitor",
                "passcode": "2000",
                "role": "monitor",
                "enabled": True,
                "token": "tok_olms_monitor_default",
            },
            "user_1": {
                "label": "Aux 1 (Example)",
                "passcode": "",
                "role": "musician",
                "enabled": False,
                "aux_sends": [1, 2],
                "visible_channels": [1, 2, 5, 6],
                "token": "tok_olms_musician_1",
            },
        },
        "roles": {
            "master": [
                "full_ui_access",
                "all_aux_sends",
                "routing_control",
                "supervisor_switch_desk",
            ],
            "foh": ["foh_desk_only", "shared_adc_readout"],
            "monitor": [
                "monitor_desk_only",
                "shared_adc_readout",
                "monitor_b_comms",
            ],
            "musician": ["monitor_mix_only"],
        },
    }


def _effective_passcode(uobj):
    if "passcode" in uobj and uobj["passcode"] is not None:
        return uobj["passcode"]
    if "password" in uobj and uobj["password"] is not None:
        return uobj["password"]
    return None


def validate_auth_data(data):
    """Returns (errors, warnings, default_master_passcode)."""
    errors = []
    warnings = []
    default_master = False

    if not isinstance(data, dict):
        return ["Root JSON value must be an object."], warnings, False

    users = data.get("users")
    if not isinstance(users, dict):
        errors.append("Field 'users' is required and must be an object.")
        users = {}
    elif len(users) < 1 or len(users) > MAX_USERS:
        errors.append(
            f"Field 'users' must contain between 1 and {MAX_USERS} entries (found {len(users)})."
        )

    roles = data.get("roles")
    if not isinstance(roles, dict):
        errors.append("Field 'roles' is required and must be an object.")

    seen_tokens = {}
    seen_passcodes = {}
    enabled_masters = 0

    for uname, uobj in users.items():
        prefix = f"users.{uname}"
        if not isinstance(uname, str) or not uname.strip():
            errors.append(f"{prefix}: user key must be a non-empty string.")
        if not isinstance(uobj, dict):
            errors.append(f"{prefix}: entry must be an object.")
            continue

        enabled = uobj.get("enabled", True)
        if not isinstance(enabled, bool):
            errors.append(f"{prefix}.enabled: must be a boolean when present.")
            enabled = True

        label = uobj.get("label")
        if label is not None and (not isinstance(label, str) or not label.strip()):
            errors.append(f"{prefix}.label: must be a non-empty string when present.")

        pc = _effective_passcode(uobj)
        pc_field = "passcode" if ("passcode" in uobj and uobj["passcode"] is not None) else "password"
        if pc is None or not isinstance(pc, str):
            errors.append(f"{prefix}.passcode: must be a string (or transitional 'password').")
        elif enabled:
            if not pc:
                errors.append(f"{prefix}.{pc_field}: enabled profile must have a non-empty passcode.")
            elif pc in seen_passcodes:
                errors.append(
                    f"{prefix}.{pc_field}: duplicate passcode also used by active profile '{seen_passcodes[pc]}'."
                )
            else:
                seen_passcodes[pc] = uname
        # Disabled entries may safely keep passcode == ""

        tok = uobj.get("token")
        if not isinstance(tok, str) or not tok:
            errors.append(f"{prefix}.token: must be a non-empty string.")
        elif tok in seen_tokens:
            errors.append(f"{prefix}.token: duplicate token also used by '{seen_tokens[tok]}'.")
        else:
            seen_tokens[tok] = uname

        role = uobj.get("role")
        if role not in VALID_ROLES:
            errors.append(f"{prefix}.role: must be one of {sorted(VALID_ROLES)} (got {role!r}).")
            continue

        if role == "master" and enabled:
            enabled_masters += 1
            if isinstance(pc, str) and pc == DEFAULT_MASTER_PASSCODE:
                default_master = True

        if role == "musician":
            aux = uobj.get("aux_sends")
            if not isinstance(aux, list) or len(aux) == 0:
                errors.append(
                    f"{prefix}.aux_sends: musician must have a non-empty list of ints (1..{MAX_AUX})."
                )
            else:
                seen_aux = set()
                for item in aux:
                    if not _is_strict_int(item) or item < 1 or item > MAX_AUX:
                        errors.append(
                            f"{prefix}.aux_sends: invalid Aux ID {item!r} (expected int 1..{MAX_AUX})."
                        )
                    elif item in seen_aux:
                        errors.append(f"{prefix}.aux_sends: duplicate Aux ID {item}.")
                    seen_aux.add(item)

            vis = uobj.get("visible_channels")
            if vis is not None:
                if not isinstance(vis, list):
                    errors.append(
                        f"{prefix}.visible_channels: must be a list of ints (1..{MAX_CHANNELS}) when present."
                    )
                else:
                    seen_ch = set()
                    for item in vis:
                        if not _is_strict_int(item) or item < 1 or item > MAX_CHANNELS:
                            errors.append(
                                f"{prefix}.visible_channels: invalid channel ID {item!r} (expected int 1..{MAX_CHANNELS})."
                            )
                        elif item in seen_ch:
                            errors.append(f"{prefix}.visible_channels: duplicate channel ID {item}.")
                        seen_ch.add(item)

    if enabled_masters == 0 and isinstance(users, dict) and users:
        errors.append("At least one enabled 'master' profile is required.")

    if default_master:
        warnings.append(
            "Master profile is using the default passcode '0000'. Consider customizing it in Settings."
        )

    return errors, warnings, default_master


def reset_auth_file(target: Path):
    """Backup existing file (if present) and atomically write canonical defaults (0644)."""
    backup_path = None
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.is_file():
        stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
        backup_path = target.with_name(f"{target.name}.bak.{stamp}")
        shutil.copy2(target, backup_path)

    payload = json.dumps(default_auth_data(), indent=2) + "\n"
    fd, tmp_name = tempfile.mkstemp(prefix=f".{target.name}.", dir=str(target.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(payload)
            fh.flush()
            os.fsync(fh.fileno())
        os.chmod(tmp_name, 0o644)
        os.replace(tmp_name, target)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise
    return backup_path


def main():
    parser = argparse.ArgumentParser(description="Validate or reset OLMS auth.json schema")
    parser.add_argument("path", nargs="?", default="/etc/olms/auth.json", help="Path to auth.json")
    parser.add_argument("--file", dest="file_opt", default=None, help="Path to auth.json")
    parser.add_argument("--reset", action="store_true", help="Reset auth.json to canonical defaults (with backup)")
    parser.add_argument("--json", action="store_true", help="Output result as JSON")
    args = parser.parse_args()

    target = Path(args.file_opt if args.file_opt else args.path)
    backup_path = None
    errors = []
    warnings = []
    default_master = False
    user_count = 0

    if args.reset:
        try:
            backup_path = reset_auth_file(target)
        except Exception as exc:
            errors.append(f"Failed to reset {target}: {exc}")

    if not errors:
        if not target.is_file():
            errors.append(f"File not found: {target}")
        else:
            try:
                data = json.loads(target.read_text(encoding="utf-8"))
            except Exception as exc:
                errors.append(f"Invalid JSON in {target}: {exc}")
                data = None
            if data is not None:
                errors, warnings, default_master = validate_auth_data(data)
                if isinstance(data, dict) and isinstance(data.get("users"), dict):
                    user_count = len(data["users"])

    ok = len(errors) == 0
    if args.json:
        out = {
            "ok": ok,
            "path": str(target),
            "user_count": user_count,
            "default_master_passcode": default_master,
            "warnings": warnings,
            "errors": errors,
        }
        if args.reset:
            out["reset"] = ok
            out["backup"] = str(backup_path) if backup_path else None
        print(json.dumps(out, indent=2))
    elif ok:
        if args.reset:
            bmsg = f" (backup: {backup_path})" if backup_path else ""
            print(f"[OLMS OK] Reset {target} to default 4-role schema{bmsg}.")
        print(f"[OLMS OK] {target} is valid ({user_count} users).")
        for w in warnings:
            print(f"[OLMS WARN] {w}")
    else:
        print(f"[OLMS ERROR] {target} validation failed:", file=sys.stderr)
        for err in errors:
            print(f"  - {err}", file=sys.stderr)

    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()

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

"""Validate /etc/olms/auth.json schema using Python 3 stdlib (zero jq).

Preserves unknown extra fields cleanly for forward compatibility with
X-OLMS (P4-01) extensions (e.g., personal monitor FX / MFX permissions).
"""

import argparse
import json
import sys
from pathlib import Path

VALID_ROLES = {"master", "musician", "foh", "monitor"}
MAX_USERS = 20
MAX_AUX = 16
MAX_CHANNELS = 48


def _is_strict_int(val):
    return isinstance(val, int) and not isinstance(val, bool)


def validate_auth_data(data):
    errors = []
    if not isinstance(data, dict):
        return ["Root JSON value must be an object."]

    users = data.get("users")
    if not isinstance(users, dict):
        errors.append("Field 'users' is required and must be an object.")
        users = {}
    elif len(users) < 1 or len(users) > MAX_USERS:
        errors.append(f"Field 'users' must contain between 1 and {MAX_USERS} entries (found {len(users)}).")

    roles = data.get("roles")
    if not isinstance(roles, dict):
        errors.append("Field 'roles' is required and must be an object.")

    seen_tokens = {}
    for uname, uobj in users.items():
        prefix = f"users.{uname}"
        if not isinstance(uname, str) or not uname.strip():
            errors.append(f"{prefix}: username must be a non-empty string.")
        if not isinstance(uobj, dict):
            errors.append(f"{prefix}: entry must be an object.")
            continue

        pw = uobj.get("password")
        if not isinstance(pw, str) or not pw:
            errors.append(f"{prefix}.password: must be a non-empty string.")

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

        if role == "musician":
            aux = uobj.get("aux_sends")
            if not isinstance(aux, list) or len(aux) == 0:
                errors.append(f"{prefix}.aux_sends: musician must have a non-empty list of ints (1..{MAX_AUX}).")
            else:
                seen_aux = set()
                for item in aux:
                    if not _is_strict_int(item) or item < 1 or item > MAX_AUX:
                        errors.append(f"{prefix}.aux_sends: invalid Aux ID {item!r} (expected int 1..{MAX_AUX}).")
                    elif item in seen_aux:
                        errors.append(f"{prefix}.aux_sends: duplicate Aux ID {item}.")
                    seen_aux.add(item)

            vis = uobj.get("visible_channels")
            if vis is not None:
                if not isinstance(vis, list):
                    errors.append(f"{prefix}.visible_channels: must be a list of ints (1..{MAX_CHANNELS}) when present.")
                else:
                    seen_ch = set()
                    for item in vis:
                        if not _is_strict_int(item) or item < 1 or item > MAX_CHANNELS:
                            errors.append(f"{prefix}.visible_channels: invalid channel ID {item!r} (expected int 1..{MAX_CHANNELS}).")
                        elif item in seen_ch:
                            errors.append(f"{prefix}.visible_channels: duplicate channel ID {item}.")
                        seen_ch.add(item)

    return errors


def main():
    parser = argparse.ArgumentParser(description="Validate OLMS auth.json schema")
    parser.add_argument("path", nargs="?", default="/etc/olms/auth.json", help="Path to auth.json")
    parser.add_argument("--file", dest="file_opt", default=None, help="Path to auth.json")
    parser.add_argument("--json", action="store_true", help="Output result as JSON")
    args = parser.parse_args()

    target = Path(args.file_opt if args.file_opt else args.path)
    errors = []
    user_count = 0

    if not target.is_file():
        errors.append(f"File not found: {target}")
    else:
        try:
            data = json.loads(target.read_text(encoding="utf-8"))
        except Exception as exc:
            errors.append(f"Invalid JSON in {target}: {exc}")
            data = None
        if data is not None:
            errors = validate_auth_data(data)
            if isinstance(data, dict) and isinstance(data.get("users"), dict):
                user_count = len(data["users"])

    ok = len(errors) == 0
    if args.json:
        print(json.dumps({"ok": ok, "path": str(target), "user_count": user_count, "errors": errors}, indent=2))
    elif ok:
        print(f"[OLMS OK] {target} is valid ({user_count} users).")
    else:
        print(f"[OLMS ERROR] {target} validation failed:", file=sys.stderr)
        for err in errors:
            print(f"  - {err}", file=sys.stderr)

    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()

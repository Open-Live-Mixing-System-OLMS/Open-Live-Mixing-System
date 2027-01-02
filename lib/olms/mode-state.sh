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

# Status JSON helpers, SHOW/CONFIG mode state, converter-nearest ALSA mute/unity,
# and lightweight python3 stdlib OSC UDP probe (zero jq dependency).

# Update /run/olms/status.json merging fields with existing state atomically.
# Usage: olms_update_status key=value ...
# Special keys: ready=true|false, missing_usb=comma,separated,list, osc_port=3819
olms_update_status() {
    python3 - "${OLMS_STATUS_FILE}" "${OLMS_OSC_PORT}" "$@" <<'EOF_PY'
import datetime
import grp
import json
import os
import sys
import tempfile
from pathlib import Path

target = Path(sys.argv[1])
default_port = int(sys.argv[2])
pairs = sys.argv[3:]

state = {
    "mode": "idle",
    "op_state": "show",
    "phase": "idle",
    "ready": False,
    "missing_usb": [],
    "missing_audio": [],
    "message": "",
    "osc_port": default_port,
    "updated_at": "",
}
if target.is_file():
    try:
        loaded = json.loads(target.read_text(encoding="utf-8"))
        if isinstance(loaded, dict):
            state.update(loaded)
    except Exception:
        pass

for item in pairs:
    if "=" not in item:
        continue
    k, v = item.split("=", 1)
    if k == "ready":
        state[k] = v.lower() in ("1", "true", "yes")
    elif k == "osc_port":
        state[k] = int(v)
    elif k in ("missing_usb", "missing_audio"):
        state[k] = [x for x in v.split(",") if x]
    else:
        state[k] = v

state["updated_at"] = datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="seconds")

try:
    target.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(dir=str(target.parent), prefix=f".{target.name}.")
    with os.fdopen(fd, "w", encoding="utf-8") as fh:
        json.dump(state, fh, indent=2)
        fh.write("\n")
    os.chmod(tmp_name, 0o664)
    if os.geteuid() == 0:
        try:
            audio_gid = grp.getgrnam("audio").gr_gid
            os.chown(tmp_name, -1, audio_gid)
        except (KeyError, OSError):
            pass
    os.replace(tmp_name, target)
except PermissionError:
    sys.stderr.write(f"[OLMS WARN] Cannot write {target} (permission denied).\n")
EOF_PY
}

olms_get_status_field() {
    local field="$1"
    local default_val="${2:-}"
    python3 - "${OLMS_STATUS_FILE}" "${field}" "${default_val}" <<'EOF_PY'
import json
import sys
from pathlib import Path

p = Path(sys.argv[1])
field, default_val = sys.argv[2], sys.argv[3]
if p.is_file():
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
        val = data.get(field, default_val)
        if isinstance(val, bool):
            print("true" if val else "false")
        elif val is None:
            print(default_val)
        else:
            print(val)
        raise SystemExit(0)
    except Exception:
        pass
print(default_val)
EOF_PY
}

# List attached USB ALSA card numbers (skips Loopback and internal HDA cards)
olms_list_usb_cards() {
    local d card_num
    for d in /proc/asound/card*; do
        [[ -d "${d}" && -f "${d}/usbid" ]] || continue
        card_num="${d##*/card}"
        [[ "${card_num}" =~ ^[0-9]+$ ]] && echo "${card_num}"
    done | sort -n
}

# List supported ALSA audio card numbers (USB, native pro PCIe, FireWire).
# NOTE: PCIe & FireWire paths are NOT lab-certified yet (simulation-tested only).
olms_list_audio_cards() {
    local detector=""
    local ms_dir
    ms_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    if [[ -f "${ms_dir}/audio-detect.py" ]]; then
        detector="${ms_dir}/audio-detect.py"
    elif [[ -f "/usr/lib/olms/audio-detect.py" ]]; then
        detector="/usr/lib/olms/audio-detect.py"
    fi
    if [[ -n "${detector}" ]] && command -v python3 >/dev/null 2>&1; then
        python3 "${detector}" card-numbers --bus all 2>/dev/null && return 0
    fi
    olms_list_usb_cards
}

olms_alsa_find_audio_card() {
    local preferred="${1:-}"
    if [[ -n "${preferred}" ]]; then
        if [[ "${preferred}" =~ ^hw:([0-9]+) ]]; then
            echo "${BASH_REMATCH[1]}"
            return 0
        fi
        if [[ "${preferred}" =~ ^[0-9]+$ ]]; then
            echo "${preferred}"
            return 0
        fi
    fi
    local first
    first="$(olms_list_audio_cards | head -n 1 || true)"
    if [[ -n "${first}" ]]; then
        echo "${first}"
        return 0
    fi
    return 1
}

# Backward-compatible alias (returns USB, pro PCIe, or FireWire card number).
olms_alsa_find_usb_card() {
    olms_alsa_find_audio_card "$@"
}

# Converter-nearest ALSA playback mute + 100% (0 dB) unity gain.
# Eliminates startup/teardown pops and legacy 70%/100% tug-of-war.
olms_alsa_mute_and_unity() {
    local card="$1"
    command -v amixer >/dev/null 2>&1 || return 0
    local ctrl
    while IFS= read -r ctrl; do
        [[ -n "${ctrl}" ]] || continue
        case "${ctrl}" in
            PCM|Master|Speaker|DAC|Headphone|Line|Front)
                amixer -q -c "${card}" sset "${ctrl}" 100% mute 2>/dev/null \
                    || amixer -q -c "${card}" sset "${ctrl}" mute 2>/dev/null \
                    || true
                ;;
        esac
    done < <(amixer -c "${card}" scontrols 2>/dev/null | sed -n "s/^Simple mixer control '\([^']*\)'.*/\1/p")
}

olms_alsa_unmute() {
    local card="$1"
    command -v amixer >/dev/null 2>&1 || return 0
    local ctrl
    while IFS= read -r ctrl; do
        [[ -n "${ctrl}" ]] || continue
        case "${ctrl}" in
            PCM|Master|Speaker|DAC|Headphone|Line|Front)
                amixer -q -c "${card}" sset "${ctrl}" 100% unmute 2>/dev/null \
                    || amixer -q -c "${card}" sset "${ctrl}" unmute 2>/dev/null \
                    || true
                ;;
        esac
    done < <(amixer -c "${card}" scontrols 2>/dev/null | sed -n "s/^Simple mixer control '\([^']*\)'.*/\1/p")
}

# Lightweight Python stdlib OSC 1.0 UDP sender/probe.
# Usage: olms_osc_cmd probe | mute | unmute | quit
olms_osc_cmd() {
    local action="$1"
    local port="${2:-${OLMS_OSC_PORT}}"
    local timeout="${3:-2.0}"
    python3 - "${action}" "${port}" "${timeout}" <<'EOF_PY'
import socket
import struct
import sys

def pad4(b: bytes) -> bytes:
    rem = len(b) % 4
    return b if rem == 0 else b + (b"\x00" * (4 - rem))

def osc_msg(address: str, *args) -> bytes:
    parts = [pad4(address.encode("ascii") + b"\x00")]
    typetag = ","
    payload = b""
    for a in args:
        if isinstance(a, int):
            typetag += "i"
            payload += struct.pack(">i", a)
        elif isinstance(a, float):
            typetag += "f"
            payload += struct.pack(">f", a)
        elif isinstance(a, str):
            typetag += "s"
            payload += pad4(a.encode("utf-8") + b"\x00")
    parts.append(pad4(typetag.encode("ascii") + b"\x00"))
    parts.append(payload)
    return b"".join(parts)

action = sys.argv[1]
port = int(sys.argv[2])
timeout = float(sys.argv[3])

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.settimeout(timeout)
sock.bind(("127.0.0.1", 0))
addr = ("127.0.0.1", port)

try:
    if action == "probe":
        my_port = sock.getsockname()[1]
        # Ardour 9 requires /set_surface with explicit reply port before /strip/list replies reach caller
        sock.sendto(osc_msg("/set_surface", 8, 159, 0, 0, 0, 0, my_port), addr)
        sock.sendto(osc_msg("/strip/list"), addr)
        data, _ = sock.recvfrom(4096)
        if not data:
            raise RuntimeError("empty OSC reply")
    elif action == "mute":
        sock.sendto(osc_msg("/master/mute", 1), addr)
    elif action == "unmute":
        sock.sendto(osc_msg("/master/mute", 0), addr)
    elif action == "quit":
        sock.sendto(osc_msg("/quit"), addr)
    else:
        raise ValueError(f"unknown action: {action}")
finally:
    sock.close()
EOF_PY
}

olms_set_op_state() {
    local target_state="$1"
    local card
    case "${target_state}" in
        config)
            card="$(olms_alsa_find_usb_card || true)"
            [[ -n "${card}" ]] && olms_alsa_mute_and_unity "${card}"
            olms_osc_cmd mute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true
            olms_update_status op_state=config message="CONFIG MODE active — physical I/O muted for safe edits."
            log_info "Switched to CONFIG MODE (physical I/O muted)."
            ;;
        show)
            olms_update_status op_state=show message="SHOW MODE active — live configuration locked."
            if [[ "$(olms_get_status_field ready false)" == "true" ]]; then
                card="$(olms_alsa_find_usb_card || true)"
                [[ -n "${card}" ]] && olms_alsa_unmute "${card}"
                olms_osc_cmd unmute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true
            fi
            log_info "Switched to SHOW MODE (live edits locked)."
            ;;
        *)
            log_err "Invalid op_state '${target_state}' (expected show|config)."
            return 1
            ;;
    esac
}

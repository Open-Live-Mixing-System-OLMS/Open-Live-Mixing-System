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

# Modernized OLMS Round-Trip Latency Analyzer (v2.0).
# - Username-agnostic, zero sudo -u, uses JACK_PROMISCUOUS_SERVER=audio
# - Safe CONFIG MODE handling: unmutes ONLY the measured path briefly, EXIT trap restores mute
# - Emits machine-readable JSON to /run/olms/latency-test.json (zero jq)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -f "${SCRIPT_DIR}/../lib/olms/common.sh" ]]; then
    # shellcheck source=../lib/olms/common.sh
    source "${SCRIPT_DIR}/../lib/olms/common.sh"
    # shellcheck source=../lib/olms/mode-state.sh
    source "${SCRIPT_DIR}/../lib/olms/mode-state.sh"
else
    # shellcheck source=/usr/lib/olms/common.sh
    source /usr/lib/olms/common.sh
    # shellcheck source=/usr/lib/olms/mode-state.sh
    source /usr/lib/olms/mode-state.sh
fi

export JACK_DEFAULT_SERVER="${JACK_DEFAULT_SERVER:-olms}"
export JACK_PROMISCUOUS_SERVER="${JACK_PROMISCUOUS_SERVER:-audio}"
export JACK_NO_START_SERVER="1"

JSON_OUT="${OLMS_LATENCY_FILE:-/run/olms/latency-test.json}"
DO_SW=1
DO_HW=1
DURATION=4

while [[ $# -gt 0 ]]; do
    case "$1" in
        --software-only) DO_HW=0; shift ;;
        --hardware-only) DO_SW=0; shift ;;
        --json)          JSON_OUT="$2"; shift 2 ;;
        --duration)      DURATION="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $(basename "$0") [--software-only|--hardware-only] [--duration SEC] [--json PATH]"
            exit 0
            ;;
        *)
            echo "[OLMS ERROR] Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

TEST_MODE="full"
if (( DO_SW && ! DO_HW )); then
    TEST_MODE="software-only"
elif (( ! DO_SW && DO_HW )); then
    TEST_MODE="hardware-only"
fi

if ! command -v jack_delay >/dev/null 2>&1; then
    echo "[OLMS ERROR] jack_delay not found. Install jack-example-tools." >&2
    exit 1
fi

if ! jack_wait -s "${JACK_DEFAULT_SERVER}" -c -t 2 2>/dev/null | grep -qx "running"; then
    echo "[OLMS ERROR] JACK server '${JACK_DEFAULT_SERVER}' is not running." >&2
    exit 1
fi

RATE="$(jack_samplerate 2>/dev/null || echo 48000)"
BUF="$(jack_bufsize 2>/dev/null || echo 64)"

WAS_CONFIG="$(olms_get_status_field op_state show)"
USB_CARD="$(olms_alsa_find_usb_card || true)"

restore_config_mute() {
    if [[ "${WAS_CONFIG}" == "config" ]]; then
        olms_osc_cmd mute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true
        [[ -n "${USB_CARD}" ]] && olms_alsa_mute_and_unity "${USB_CARD}"
    fi
}
trap restore_config_mute EXIT

if [[ "${WAS_CONFIG}" == "config" ]]; then
    restore_config_mute
fi

measure_pair() {
    local out_port="$1"
    local in_port="$2"
    local logfile
    logfile="$(mktemp -t olms-lat.XXXXXX)"
    jack_delay -O "${out_port}" -I "${in_port}" >"${logfile}" 2>&1 &
    local pid=$!
    sleep "${DURATION}"
    kill -TERM "${pid}" 2>/dev/null || true
    wait "${pid}" 2>/dev/null || true

    local ms=""
    ms="$(grep -E 'frames.*ms' "${logfile}" | tail -n 1 | awk '{for(i=1;i<=NF;i++) if($i=="ms") print $(i-1)}' || true)"
    rm -f "${logfile}"
    echo "${ms}"
}

SW_MS=""
HW_MS=""

if (( DO_SW )); then
    ENG_IN=""
    ENG_OUT=""
    if jack_lsp 2>/dev/null | grep -Fqx "olms-engine:master_L"; then
        ENG_OUT="olms-engine:master_L"
        for candidate in "olms-engine:media_a_in_L" "olms-engine:ch_01"; do
            if jack_lsp 2>/dev/null | grep -Fqx "${candidate}"; then
                ENG_IN="${candidate}"
                break
            fi
        done
    else
        ENG_OUT="ardour:Master/audio_out 1"
        for candidate in "ardour:Main Mix/audio_in 1" "ardour:Ch 01/audio_in 1" "ardour:CH 01/audio_in 1" "ardour:Audio 1/audio_in 1"; do
            if jack_lsp 2>/dev/null | grep -Fqx "${candidate}"; then
                ENG_IN="${candidate}"
                break
            fi
        done
    fi
    if [[ -n "${ENG_IN}" ]] && jack_lsp 2>/dev/null | grep -Fqx "${ENG_OUT}"; then
        echo "[OLMS] Measuring software RTL (${ENG_IN} -> ${ENG_OUT})..."
        if [[ "${WAS_CONFIG}" == "config" ]]; then
            # Keep ALSA physical DAC MUTED while briefly unmuting engine Master for internal SW loop
            [[ -n "${USB_CARD}" ]] && olms_alsa_mute_and_unity "${USB_CARD}"
            olms_osc_cmd unmute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true
            sleep 0.2
        fi
        SW_MS="$(measure_pair "${ENG_IN}" "${ENG_OUT}")"
        if [[ "${WAS_CONFIG}" == "config" ]]; then
            olms_osc_cmd mute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true
        fi
        echo "[OLMS] Software RTL: ${SW_MS:-n/a} ms"
    else
        echo "[OLMS WARN] Engine input/Master ports not found; skipping software RTL." >&2
    fi
fi

if (( DO_HW )); then
    if jack_lsp 2>/dev/null | grep -Fqx "system:playback_1" && jack_lsp 2>/dev/null | grep -Fqx "system:capture_1"; then
        echo "[OLMS] Measuring hardware loopback RTL (system:playback_1 -> physical cable -> system:capture_1)..."
        if [[ "${WAS_CONFIG}" == "config" ]]; then
            # Keep Ardour Master MUTED while briefly unmuting ALSA hardware for OUT1->IN1 loopback cable
            olms_osc_cmd mute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true
            [[ -n "${USB_CARD}" ]] && olms_alsa_unmute "${USB_CARD}"
            sleep 0.2
        fi
        HW_MS="$(measure_pair "system:playback_1" "system:capture_1")"
        if [[ "${WAS_CONFIG}" == "config" ]]; then
            [[ -n "${USB_CARD}" ]] && olms_alsa_mute_and_unity "${USB_CARD}"
        fi
        echo "[OLMS] Hardware RTL: ${HW_MS:-n/a} ms"
    else
        echo "[OLMS WARN] system:playback_1/capture_1 not found; skipping hardware RTL." >&2
    fi
fi

python3 - "${JSON_OUT}" "${RATE}" "${BUF}" "${SW_MS}" "${HW_MS}" "${TEST_MODE}" "${DO_SW}" "${DO_HW}" <<'EOF_PY'
import datetime
import grp
import json
import os
import sys
import tempfile
from pathlib import Path

out_path = Path(sys.argv[1])
rate = int(sys.argv[2])
buf = int(sys.argv[3])
sw_raw, hw_raw = sys.argv[4], sys.argv[5]
mode = sys.argv[6]
do_sw = sys.argv[7] == "1"
do_hw = sys.argv[8] == "1"

def parse_float(s):
    try:
        return round(float(s), 3)
    except Exception:
        return None

sw_val = parse_float(sw_raw)
hw_val = parse_float(hw_raw)

ok_sw = (not do_sw) or (sw_val is not None)
ok_hw = (not do_hw) or (hw_val is not None)
if ok_sw and ok_hw:
    status = "ok"
    message = "RTL measurement complete."
elif sw_val is not None or hw_val is not None:
    status = "partial"
    message = "Partial RTL result (check OUT1->IN1 loopback cable for hardware RTL)."
else:
    status = "no_loopback"
    message = "No loopback signal detected (verify ports and OUT1->IN1 cable)."

payload = {
    "backend": "olms",
    "mode": mode,
    "status": status,
    "message": message,
    "buffer": f"{buf}",
    "sample_rate": rate,
    "software_rtl_ms": sw_val,
    "hardware_rtl_ms": hw_val,
    "measured_at": datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="seconds"),
}

out_path.parent.mkdir(parents=True, exist_ok=True)
try:
    fd, tmp_name = tempfile.mkstemp(dir=str(out_path.parent), prefix=f".{out_path.name}.")
    with os.fdopen(fd, "w", encoding="utf-8") as fh:
        json.dump(payload, fh, indent=2)
        fh.write("\n")
    os.chmod(tmp_name, 0o664)
    if os.geteuid() == 0:
        try:
            audio_gid = grp.getgrnam("audio").gr_gid
            os.chown(tmp_name, -1, audio_gid)
        except (KeyError, OSError):
            pass
    os.replace(tmp_name, out_path)
    print(f"[OLMS] Wrote latency report: {out_path}")
except PermissionError:
    print(json.dumps(payload, indent=2))
EOF_PY

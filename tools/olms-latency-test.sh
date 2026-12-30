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
# - Emits machine-readable JSON to /run/olms/latency-test.json (zero jq)

set -euo pipefail

export JACK_DEFAULT_SERVER="${JACK_DEFAULT_SERVER:-olms}"
export JACK_PROMISCUOUS_SERVER="${JACK_PROMISCUOUS_SERVER:-audio}"
export JACK_NO_START_SERVER="1"

JSON_OUT="/run/olms/latency-test.json"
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
    ARD_IN=""
    for candidate in "ardour:Main Mix/audio_in 1" "ardour:Ch 01/audio_in 1" "ardour:CH 01/audio_in 1" "ardour:Audio 1/audio_in 1"; do
        if jack_lsp 2>/dev/null | grep -Fqx "${candidate}"; then
            ARD_IN="${candidate}"
            break
        fi
    done
    ARD_OUT="ardour:Master/audio_out 1"
    if [[ -n "${ARD_IN}" ]] && jack_lsp 2>/dev/null | grep -Fqx "${ARD_OUT}"; then
        echo "[OLMS] Measuring software RTL (${ARD_IN} -> ${ARD_OUT})..."
        SW_MS="$(measure_pair "${ARD_IN}" "${ARD_OUT}")"
        echo "[OLMS] Software RTL: ${SW_MS:-n/a} ms"
    else
        echo "[OLMS WARN] Ardour input/Master ports not found; skipping software RTL." >&2
    fi
fi

if (( DO_HW )); then
    if jack_lsp 2>/dev/null | grep -Fqx "system:playback_1" && jack_lsp 2>/dev/null | grep -Fqx "system:capture_1"; then
        echo "[OLMS] Measuring hardware loopback RTL (system:playback_1 -> physical cable -> system:capture_1)..."
        HW_MS="$(measure_pair "system:playback_1" "system:capture_1")"
        echo "[OLMS] Hardware RTL: ${HW_MS:-n/a} ms"
    else
        echo "[OLMS WARN] system:playback_1/capture_1 not found; skipping hardware RTL." >&2
    fi
fi

python3 - "${JSON_OUT}" "${RATE}" "${BUF}" "${SW_MS}" "${HW_MS}" <<'EOF_PY'
import datetime
import json
import os
import tempfile
from pathlib import Path
import sys

out_path = Path(sys.argv[1])
rate = int(sys.argv[2])
buf = int(sys.argv[3])
sw_raw, hw_raw = sys.argv[4], sys.argv[5]

def parse_float(s):
    try:
        return round(float(s), 3)
    except Exception:
        return None

payload = {
    "backend": "olms",
    "buffer": f"{buf}",
    "sample_rate": rate,
    "software_rtl_ms": parse_float(sw_raw),
    "hardware_rtl_ms": parse_float(hw_raw),
    "measured_at": datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="seconds"),
}

out_path.parent.mkdir(parents=True, exist_ok=True)
try:
    fd, tmp_name = tempfile.mkstemp(dir=str(out_path.parent), prefix=f".{out_path.name}.")
    with os.fdopen(fd, "w", encoding="utf-8") as fh:
        json.dump(payload, fh, indent=2)
        fh.write("\n")
    os.chmod(tmp_name, 0o664)
    os.replace(tmp_name, out_path)
    print(f"[OLMS] Wrote latency report: {out_path}")
except PermissionError:
    print(json.dumps(payload, indent=2))
EOF_PY

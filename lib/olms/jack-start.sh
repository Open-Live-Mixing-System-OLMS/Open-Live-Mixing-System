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

# Modular JACK2 launcher for OLMS Core v2.0 (runs as User=olms, Group=audio).
# Supports backends: alsa, dummy, aloop (future: net for P3-01 DSP nodes).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

BACKEND="${1:-alsa}"

# Read defaults from /etc/olms/hardware-profile.json if available
read_active_cfg() {
    python3 - "${OLMS_HW_PROFILE_FILE}" <<'EOF_PY'
import json, sys
from pathlib import Path
p = Path(sys.argv[1])
buf, rate, depth = "64:3", "48000", "16"
if p.is_file():
    try:
        prof = json.loads(p.read_text(encoding="utf-8")).get("active_profile", {})
        buf = str(prof.get("buffer", buf))
        rate = str(prof.get("sample_rate", rate))
        depth = str(prof.get("bit_depth", depth))
    except Exception:
        pass
print(f"{buf} {rate} {depth}")
EOF_PY
}

read -r CFG_BUFFER CFG_RATE CFG_DEPTH < <(read_active_cfg)

BUFFER_CFG="${OLMS_BUFFER_CONFIG:-${CFG_BUFFER}}"
SAMPLE_RATE="${OLMS_SAMPLE_RATE:-${CFG_RATE}}"
BIT_DEPTH="${OLMS_BIT_DEPTH:-${CFG_DEPTH}}"
FRAMES="${BUFFER_CFG%%:*}"
PERIODS="${BUFFER_CFG##*:}"

export JACK_DEFAULT_SERVER="olms"
export JACK_PROMISCUOUS_SERVER="audio"
export JACK_NO_AUDIO_RESERVATION="1"

olms_update_status phase=03 ready=false message="Starting JACK server (${BACKEND}, ${FRAMES}:${PERIODS} @ ${SAMPLE_RATE} Hz)..."

JACK_CMD=(/usr/bin/jackd -R -P 80 -n olms)

case "${BACKEND}" in
    alsa)
        DEVICE="${OLMS_AUDIO_DEVICE:-}"
        if [[ -z "${DEVICE}" ]]; then
            CARD="$(olms_alsa_find_usb_card || true)"
            if [[ -z "${CARD}" ]]; then
                log_err "No USB ALSA audio device found for backend 'alsa'."
                exit 1
            fi
            DEVICE="hw:${CARD},0"
        fi
        JACK_CMD+=(-d alsa -d "${DEVICE}" -r "${SAMPLE_RATE}" -p "${FRAMES}" -n "${PERIODS}")
        if [[ "${BIT_DEPTH}" == "16" ]]; then
            JACK_CMD+=(-S)
        fi
        ;;
    aloop)
        JACK_CMD+=(-d alsa -d hw:Loopback,0 -r "${SAMPLE_RATE}" -p "${FRAMES}" -n "${PERIODS}")
        ;;
    dummy)
        JACK_CMD+=(-d dummy -r "${SAMPLE_RATE}" -p "${FRAMES}")
        ;;
    net)
        JACK_CMD+=(-d net)
        ;;
    *)
        log_err "Unsupported JACK backend: ${BACKEND} (expected alsa|aloop|dummy|net)"
        exit 1
        ;;
esac

log_info "Launching: ${JACK_CMD[*]}"
exec "${JACK_CMD[@]}"

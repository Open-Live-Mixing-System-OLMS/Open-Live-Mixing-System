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
case "${SAMPLE_RATE}" in
    44100|48000|88200|96000) ;;
    *) log_warn "Unsupported sample rate '${SAMPLE_RATE}'; defaulting to 48000 Hz."; SAMPLE_RATE=48000 ;;
esac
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
        olms_load_network_conf
        CLOCK_SELECT=""
        if [[ -f "${SCRIPT_DIR}/clock-select.py" ]]; then
            CLOCK_SELECT="${SCRIPT_DIR}/clock-select.py"
        elif [[ -f "/usr/lib/olms/clock-select.py" ]]; then
            CLOCK_SELECT="/usr/lib/olms/clock-select.py"
        fi
        DEVICE="${OLMS_AUDIO_DEVICE:-}"
        if [[ -n "${DEVICE}" ]]; then
            if [[ -n "${CLOCK_SELECT}" ]]; then
                python3 "${CLOCK_SELECT}" resolve --override-device "${DEVICE}" --sample-rate "${SAMPLE_RATE}" >/dev/null || true
            fi
        elif [[ -n "${CLOCK_SELECT}" ]]; then
            if ! DEVICE="$(python3 "${CLOCK_SELECT}" resolve --sample-rate "${SAMPLE_RATE}")"; then
                log_err "Master Clock resolver failed to select an ALSA audio device."
                exit 1
            fi
        else
            CARD="$(olms_alsa_find_audio_card || true)"
            if [[ -z "${CARD}" ]]; then
                log_err "No supported ALSA audio device (USB/PCIe/FireWire) found for backend 'alsa'."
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
        olms_load_network_conf
        MASTER_IP="${OLMS_NET_MASTER_IP:-}"
        if [[ -z "${MASTER_IP}" ]]; then
            log_info "Discovering OLMS master IP via Avahi (_olms._tcp) on ${OLMS_NET_AUDIO_NIC:-any}..."
            MASTER_IP="$(python3 - "${OLMS_NET_AUDIO_NIC:-}" <<'EOF_AV'
import subprocess, sys, time
nic = sys.argv[1]
deadline = time.monotonic() + 30.0
while time.monotonic() < deadline:
    try:
        out = subprocess.check_output(
            ["avahi-browse", "-r", "-p", "-t", "_olms._tcp"],
            stderr=subprocess.DEVNULL, text=True, timeout=5
        )
        for line in out.splitlines():
            if not line.startswith("="):
                continue
            parts = line.split(";")
            if len(parts) < 10 or parts[2] != "IPv4":
                continue
            iface, ip, txt = parts[1], parts[7], parts[9]
            if nic and iface != nic:
                continue
            if "role=master" in txt:
                print(ip)
                sys.exit(0)
    except Exception:
        pass
    time.sleep(1.0)
sys.exit(1)
EOF_AV
)" || true
        fi
        if [[ -z "${MASTER_IP}" ]]; then
            log_err "Could not discover OLMS Master unicast IP via Avahi (set OLMS_NET_MASTER_IP or start Master)."
            exit 1
        fi
        NJ_PORT="${OLMS_NET_NETJACK_PORT:-19000}"
        NJ_LAT="${OLMS_NET_NETJACK_LATENCY:-1}"
        NJ_CH="${OLMS_NET_NETJACK_CHANNELS:-8}"
        NODE_NAME="$(uname -n 2>/dev/null || echo olms-dsp-node)"
        NODE_NAME="${NODE_NAME%%.*}"
        JACK_CMD+=(-d net -a "${MASTER_IP}" -p "${NJ_PORT}" -C "${NJ_CH}" -P "${NJ_CH}" -l "${NJ_LAT}" -n "${NODE_NAME}")
        ;;
    *)
        log_err "Unsupported JACK backend: ${BACKEND} (expected alsa|aloop|dummy|net)"
        exit 1
        ;;
esac

log_info "Launching: ${JACK_CMD[*]}"
exec "${JACK_CMD[@]}"

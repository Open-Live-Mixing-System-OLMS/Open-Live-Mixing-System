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

# Standalone OLMS Live Rack (--plugin-rack) launcher for third-party consoles.
# Auto-follows external clock across 44.1 / 48 / 88.2 / 96 kHz (zero ASRC).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

olms_load_network_conf

BIN="$(resolve_olms_dsp_node_bin)" || {
    log_err "Could not locate olms-dsp-node binary (/usr/lib/olms/olms-dsp-node or build-release)."
    exit 1
}
SANDBOX_BIN="$(resolve_olms_sandbox_bin || true)"

SLOTS="${OLMS_RACK_SLOTS:-8}"
OSC_PORT="${OLMS_RACK_OSC_PORT:-8098}"
CPU_CEILING="${OLMS_RACK_CPU_CEILING:-70}"
STATE_DIR="${OLMS_RACK_STATE_DIR:-/var/lib/olms/rack}"
get_cpu_topology
CB_CORE="${OLMS_AUDIO_CPUS%%-*}"
[[ -z "${CB_CORE}" ]] && CB_CORE=2
IO_CORE="${OLMS_SYSTEM_CPUS%%,*}"
[[ -z "${IO_CORE}" ]] && IO_CORE=0

mkdir -p "${STATE_DIR}/states" "${STATE_DIR}/scenes" 2>/dev/null || true

EXTRA_ARGS=()
if [[ -n "${SANDBOX_BIN}" ]]; then
    EXTRA_ARGS+=(--sandbox-bin "${SANDBOX_BIN}")
fi
if [[ -n "${OLMS_RACK_HEARTBEAT_TARGET:-}" ]]; then
    EXTRA_ARGS+=(--heartbeat-target "${OLMS_RACK_HEARTBEAT_TARGET}")
fi
RACK_IO_CONF="${OLMS_RACK_IO_CONF:-/etc/olms/rack-io.json}"
if [[ -f "${SCRIPT_DIR}/rack-io.py" ]]; then
    python3 "${SCRIPT_DIR}/rack-io.py" resolve >/dev/null 2>&1 || true
fi
if [[ -f "${RACK_IO_CONF}" ]]; then
    EXTRA_ARGS+=(--rack-io-conf "${RACK_IO_CONF}")
fi

export JACK_DEFAULT_SERVER="olms"
export JACK_NO_AUDIO_RESERVATION="1"

olms_update_status mode=plugin-rack engine=plugin-rack phase=06 ready=true message="READY — OLMS Live Rack active (${SLOTS} stereo slots, auto-SR 44.1–96 kHz)."
log_info "Launching Live Rack ${BIN} (slots=${SLOTS}, osc=${OSC_PORT}, ceiling=${CPU_CEILING}%, cb_core=${CB_CORE})"

exec "${BIN}" \
    --mode plugin-rack \
    --server olms \
    --client-name olms-plugin-rack \
    --slots "${SLOTS}" \
    --cb-core "${CB_CORE}" \
    --io-core "${IO_CORE}" \
    --cpu-ceiling "${CPU_CEILING}" \
    --state-dir "${STATE_DIR}" \
    --osc-port "${OSC_PORT}" \
    --status-file /run/olms/plugin-rack.json \
    --auto-connect \
    "${EXTRA_ARGS[@]}"

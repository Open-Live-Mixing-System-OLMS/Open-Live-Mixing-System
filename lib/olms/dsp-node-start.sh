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

# Lean headless --dsp-node remote insert worker launcher (zero Ardour, zero USB).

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

SLOTS="${OLMS_NET_INSERT_SLOTS:-4}"
get_cpu_topology
CB_CORE="${OLMS_AUDIO_CPUS%%-*}"
[[ -z "${CB_CORE}" ]] && CB_CORE=2
IO_CORE="${OLMS_SYSTEM_CPUS%%,*}"
[[ -z "${IO_CORE}" ]] && IO_CORE=0

EXTRA_ARGS=()
if [[ -n "${SANDBOX_BIN}" ]]; then
    EXTRA_ARGS+=(--sandbox-bin "${SANDBOX_BIN}")
fi
RACK_IO_CONF="${OLMS_RACK_IO_CONF:-/etc/olms/rack-io.json}"
if [[ -f "${SCRIPT_DIR}/rack-io.py" ]]; then
    python3 "${SCRIPT_DIR}/rack-io.py" resolve >/dev/null 2>&1 || true
fi
if [[ -f "${RACK_IO_CONF}" ]]; then
    EXTRA_ARGS+=(--rack-io-conf "${RACK_IO_CONF}")
fi

export JACK_DEFAULT_SERVER="olms"
export JACK_PROMISCUOUS_SERVER="audio"
export JACK_NO_AUDIO_RESERVATION="1"

olms_update_status mode=dsp-node engine=dsp-node phase=06 ready=true message="READY — OLMS DSP Farm node active (${SLOTS} stereo slots)."
log_info "Launching ${BIN} (slots=${SLOTS}, cb_core=${CB_CORE}, io_core=${IO_CORE})"

exec "${BIN}" \
    --server olms \
    --client-name olms-dsp-node \
    --slots "${SLOTS}" \
    --cb-core "${CB_CORE}" \
    --io-core "${IO_CORE}" \
    --status-file /run/olms/dsp-node.json \
    "${EXTRA_ARGS[@]}"

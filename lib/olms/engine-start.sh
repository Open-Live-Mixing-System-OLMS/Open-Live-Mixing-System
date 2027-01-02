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

# Native olms-engine lifecycle wrapper for OLMS Core v2.0.
# Subcommands: start | post-start | pre-stop

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

ACTION="${1:-start}"

cmd_start() {
    local engine_bin sandbox_bin
    engine_bin="$(resolve_olms_engine_bin)" || {
        log_err "Could not locate olms-engine binary (/usr/lib/olms/olms-engine or build-release)."
        exit 1
    }
    sandbox_bin="$(resolve_olms_sandbox_bin || true)"

    local tier op_state cur_mode
    tier="$(olms_get_active_tier)"
    op_state="$(olms_get_status_field op_state show)"
    cur_mode="$(olms_get_status_field mode idle)"

    if [[ "${op_state}" != "config" ]]; then
        op_state="show"
    fi

    get_cpu_topology
    local cpu_args=()
    if (( OLMS_AUDIO_CORE_COUNT >= 2 )); then
        cpu_args=(--dual-core --cb-core 2 --worker-core 3 --worker-prio 70 --io-core 0)
    else
        cpu_args=(--single-thread --cb-core "${OLMS_AUDIO_CPUS%%-*}" --io-core "${OLMS_SYSTEM_CPUS}")
    fi

    local extra_args=()
    if [[ -n "${sandbox_bin}" ]]; then
        extra_args+=(--sandbox-bin "${sandbox_bin}")
    fi
    olms_load_network_conf
    if [[ "${OLMS_NET_AOIP_ACTIVE}" == "1" && "${OLMS_NET_NODE_ROLE}" == "master" && "${OLMS_NET_INSERT_SLOTS:-0}" -gt 0 ]]; then
        extra_args+=(--net-inserts "${OLMS_NET_INSERT_SLOTS}")
    fi
    if [[ "${OLMS_NET_AOIP_ACTIVE}" == "1" && "${OLMS_NET_NODE_ROLE}" == "slave-stagebox" && "${OLMS_NET_ZITA_CHANNELS_UP:-0}" -gt 0 ]]; then
        extra_args+=(--slave-taps "${OLMS_NET_ZITA_CHANNELS_UP}")
    fi

    export JACK_DEFAULT_SERVER="olms"
    export JACK_PROMISCUOUS_SERVER="audio"
    export JACK_NO_AUDIO_RESERVATION="1"

    if [[ "${cur_mode}" == "idle" ]]; then
        olms_update_status mode=prod engine=native phase=05 ready=false message="Starting native olms-engine (${tier}ch)..."
    else
        olms_update_status engine=native phase=05 ready=false message="Starting native olms-engine (${tier}ch)..."
    fi

    log_info "Launching ${engine_bin} (tier=${tier}ch, mode=${op_state}, audio_cores=${OLMS_AUDIO_CPUS}, io_core=${OLMS_SYSTEM_CPUS})"
    exec "${engine_bin}" \
        --jack --server olms --duration 0 --max-block 256 \
        --tier "${tier}" --auto-connect --start-muted \
        --mode "${op_state}" \
        "${cpu_args[@]}" \
        --osc-port "${OLMS_OSC_PORT}" \
        --control-sock "${OLMS_CONTROL_SOCK}" \
        --meter-shm "${OLMS_METER_SHM}" \
        "${extra_args[@]}"
}

cmd_post_start() {
    local deadline=$((SECONDS + 15))
    local ok=0
    while (( SECONDS < deadline )); do
        if olms_osc_cmd probe "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1; then
            ok=1
            break
        fi
        sleep 0.25
    done
    if (( ! ok )); then
        log_err "olms-engine OSC UDP ${OLMS_OSC_PORT} did not respond within 15 s."
        olms_update_status engine=native phase=error ready=false message="Native engine OSC port ${OLMS_OSC_PORT} did not respond."
        return 1
    fi

    # Keep Master muted as fallback until final unmute sequence
    olms_osc_cmd mute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true

    local op_state
    op_state="$(olms_get_status_field op_state show)"
    if [[ "${op_state}" != "config" ]]; then
        local card
        card="$(olms_alsa_find_usb_card || true)"
        [[ -n "${card}" ]] && olms_alsa_unmute "${card}"
        olms_osc_cmd unmute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true
        olms_update_status engine=native phase=06 ready=true osc_port="${OLMS_OSC_PORT}" message="READY — OLMS native engine active."
        log_info "Phase 06 READY (native olms-engine OSC UDP ${OLMS_OSC_PORT} verified, DAC & Master unmuted)."
    else
        olms_update_status engine=native phase=06 ready=true osc_port="${OLMS_OSC_PORT}" message="READY (CONFIG MODE — physical I/O muted)."
        log_info "Phase 06 READY in CONFIG MODE (native olms-engine outputs kept muted)."
    fi
}

cmd_pre_stop() {
    olms_osc_cmd mute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true
    local card
    card="$(olms_alsa_find_usb_card || true)"
    [[ -n "${card}" ]] && olms_alsa_mute_and_unity "${card}"
    olms_update_status phase=idle ready=false message="Engine stopped cleanly."
    log_info "Pre-stop mute complete."
}

case "${ACTION}" in
    start)      cmd_start ;;
    post-start) cmd_post_start ;;
    pre-stop)   cmd_pre_stop ;;
    *)
        echo "Usage: $(basename "$0") {start|post-start|pre-stop}" >&2
        exit 1
        ;;
esac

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

# Isolated Core 0 Rust Control Hub launcher for OLMS native engine (Phase B).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

OLMS_CONTROL_HUB_PORT=8090
OLMS_CONTROL_HUB_OSC_PORT=8091
OLMS_CONTROL_HUB_BIND_LOCAL="127.0.0.1"
OLMS_CONTROL_HUB_BIND_PROD="0.0.0.0"
OLMS_CONTROL_HUB_METER_HZ=60
OLMS_CONTROL_HUB_SCENES_DIR="/var/lib/olms/scenes"
OLMS_CONTROL_HUB_STATUS_FILE="/run/olms/control-hub.json"
OLMS_CONTROL_HUB_NODES_FILE="/run/olms/nodes.json"
OLMS_CONTROL_HUB_ALLOW_LAN_TEMPO_OSC=0
OLMS_CONTROL_HUB_NMOS_ENABLED=0
OLMS_CONTROL_HUB_NMOS_ALLOW_LAN=0
OLMS_CONTROL_HUB_NMOS_SENDERS=4
OLMS_CONTROL_HUB_NMOS_RECEIVERS=4
OLMS_CONTROL_HUB_NMOS_STATUS_FILE="/run/olms/nmos.json"
OLMS_CONTROL_HUB_NMOS_AES67_API=""
OLMS_CONTROL_HUB_PLUGIN_GUI_ADDR="127.0.0.1:8094"
OLMS_CONTROL_HUB_PLUGIN_GUI_STATUS_FILE="/run/olms/plugin-gui.json"
OLMS_CONTROL_HUB_PLUGIN_GUI_WRAPPER="/usr/share/olms/webui/plugin-gui-wrapper.html"
OLMS_AUTH_FILE="${OLMS_AUTH_FILE:-/etc/olms/auth.json}"

if [[ -f "${OLMS_CONTROL_HUB_CONF}" ]]; then
    # shellcheck disable=SC1090
    source "${OLMS_CONTROL_HUB_CONF}"
fi

HUB_BIN="$(resolve_olms_control_hub_bin || true)"
if [[ -z "${HUB_BIN}" ]]; then
    log_err "Could not locate olms-control-hub binary (/usr/lib/olms/olms-control-hub)."
    exit 1
fi

CUR_MODE="$(olms_get_status_field mode idle)"
if [[ "${CUR_MODE}" == "dsp-node" ]]; then
    log_info "Control Hub disabled in --dsp-node mode; exiting cleanly."
    exit 0
fi

BIND_HOST="${OLMS_CONTROL_HUB_BIND_LOCAL}"
EXTRA_ARGS=()
if [[ "${CUR_MODE}" == "prod" ]]; then
    BIND_HOST="${OLMS_CONTROL_HUB_BIND_PROD}"
else
    EXTRA_ARGS+=(--local-mode)
fi
if [[ "${OLMS_CONTROL_HUB_ALLOW_LAN_TEMPO_OSC}" == "1" ]]; then
    EXTRA_ARGS+=(--allow-lan-tempo-osc)
fi
if [[ "${OLMS_CONTROL_HUB_NMOS_ENABLED}" == "1" ]]; then
    NMOS_ROLE="master"
    if [[ -r "${OLMS_NETWORK_CONF:-/etc/olms/network.conf}" ]]; then
        # shellcheck disable=SC1090
        NMOS_ROLE="$(source "${OLMS_NETWORK_CONF:-/etc/olms/network.conf}" && printf '%s' "${OLMS_NET_NODE_ROLE:-master}")"
    fi
    EXTRA_ARGS+=(--nmos-enabled --nmos-role "${NMOS_ROLE}" --nmos-senders "${OLMS_CONTROL_HUB_NMOS_SENDERS}" --nmos-receivers "${OLMS_CONTROL_HUB_NMOS_RECEIVERS}" --nmos-status-file "${OLMS_CONTROL_HUB_NMOS_STATUS_FILE}")
    if [[ "${OLMS_CONTROL_HUB_NMOS_ALLOW_LAN}" == "1" ]]; then
        EXTRA_ARGS+=(--nmos-allow-lan)
    fi
    if [[ -n "${OLMS_CONTROL_HUB_NMOS_AES67_API}" ]]; then
        EXTRA_ARGS+=(--nmos-aes67-api "${OLMS_CONTROL_HUB_NMOS_AES67_API}")
    fi
fi

log_info "Starting olms-control-hub (mode=${CUR_MODE}, bind=${BIND_HOST}:${OLMS_CONTROL_HUB_PORT}, osc=${OLMS_CONTROL_HUB_OSC_PORT}, meter_hz=${OLMS_CONTROL_HUB_METER_HZ})"
exec "${HUB_BIN}" \
    --bind "${BIND_HOST}" \
    --port "${OLMS_CONTROL_HUB_PORT}" \
    --osc-port "${OLMS_CONTROL_HUB_OSC_PORT}" \
    --control-sock "${OLMS_CONTROL_SOCK}" \
    --meter-shm "${OLMS_METER_SHM}" \
    --auth-file "${OLMS_AUTH_FILE}" \
    --nodes-file "${OLMS_CONTROL_HUB_NODES_FILE}" \
    --scenes-dir "${OLMS_CONTROL_HUB_SCENES_DIR}" \
    --status-file "${OLMS_CONTROL_HUB_STATUS_FILE}" \
    --meter-hz "${OLMS_CONTROL_HUB_METER_HZ}" \
    --plugin-gui-addr "${OLMS_CONTROL_HUB_PLUGIN_GUI_ADDR}" \
    --plugin-gui-status-file "${OLMS_CONTROL_HUB_PLUGIN_GUI_STATUS_FILE}" \
    --plugin-gui-wrapper "${OLMS_CONTROL_HUB_PLUGIN_GUI_WRAPPER}" \
    --core 0 \
    "${EXTRA_ARGS[@]}"

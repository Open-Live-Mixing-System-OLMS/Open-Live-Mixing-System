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

# Isolated Core 0 launcher for optional olms-plugin-gui daemon (ADR-017).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

OLMS_PLUGIN_GUI_ENABLED=0
OLMS_PLUGIN_GUI_BACKEND="auto"
OLMS_PLUGIN_GUI_BIND="127.0.0.1"
OLMS_PLUGIN_GUI_PORT=8094
OLMS_PLUGIN_GUI_IDLE_TIMEOUT_S=20
OLMS_PLUGIN_GUI_MAX_GLOBAL=2
OLMS_PLUGIN_GUI_STATUS_FILE="/run/olms/plugin-gui.json"
OLMS_PLUGIN_GUI_XPRA_BIN=""
OLMS_PLUGIN_GUI_CLAP_BIN=""
OLMS_PLUGIN_GUI_VST3_BIN=""

if [[ -f /etc/olms/plugin-gui.conf ]]; then
    # shellcheck disable=SC1091
    source /etc/olms/plugin-gui.conf
fi

BIND_HOST="${OLMS_PLUGIN_GUI_BIND}"
CUR_MODE="$(olms_get_status_field mode idle)"
if [[ "${CUR_MODE}" == "dsp-node" || "${CUR_MODE}" == "plugin-rack" || "${CUR_MODE}" == "slave-stagebox" ]]; then
    if [[ "${BIND_HOST}" == "127.0.0.1" && -r /etc/olms/network.conf ]]; then
        BIND_HOST="0.0.0.0"
    fi
fi

log_info "Starting olms-plugin-gui on ${BIND_HOST}:${OLMS_PLUGIN_GUI_PORT} (backend=${OLMS_PLUGIN_GUI_BACKEND}, Core 0)"
exec python3 "${SCRIPT_DIR}/plugin-gui.py" serve \
    --bind "${BIND_HOST}" \
    --port "${OLMS_PLUGIN_GUI_PORT}" \
    --backend "${OLMS_PLUGIN_GUI_BACKEND}" \
    --idle-timeout-s "${OLMS_PLUGIN_GUI_IDLE_TIMEOUT_S}" \
    --max-global "${OLMS_PLUGIN_GUI_MAX_GLOBAL}" \
    --status-file "${OLMS_PLUGIN_GUI_STATUS_FILE}" \
    --xpra-bin "${OLMS_PLUGIN_GUI_XPRA_BIN}" \
    --clap-gui-bin "${OLMS_PLUGIN_GUI_CLAP_BIN}" \
    --vst3-gui-bin "${OLMS_PLUGIN_GUI_VST3_BIN}"

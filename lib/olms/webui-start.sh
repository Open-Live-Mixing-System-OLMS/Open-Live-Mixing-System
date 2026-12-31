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

# Headless Open Stage Control launcher for OLMS Core v2.0 (Core 0, system.slice).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

# Defaults (overridable via /etc/olms/webui.conf)
OLMS_WEBUI_PORT=8080
OLMS_WEBUI_OSC_PORT=8000
OLMS_WEBUI_BIND_LOCAL="127.0.0.1"
OLMS_WEBUI_BIND_PROD="0.0.0.0"
OLMS_WEBUI_LOCAL_ALLOW_LAN=0
OLMS_OSC_PORT="${OLMS_OSC_PORT:-3819}"
OLMS_WEBUI_SESSION="/usr/share/olms/webui/olms-diag.json"
OLMS_WEBUI_CUSTOM_MODULE="/usr/share/olms/webui/custom-module.js"
OLMS_WEBUI_THEME="/usr/share/olms/webui/theme/olms-default.css"
OLMS_WEBUI_DIR="/usr/share/olms/webui"
OLMS_MIDI_DEVICE=""
OLMS_AUTH_FILE="${OLMS_AUTH_FILE:-/etc/olms/auth.json}"
OLMS_CONTROLLERS_DIR="${OLMS_CONTROLLERS_DIR:-/etc/olms/controllers}"
OLMS_CTRL_OSC_PORT="${OLMS_CTRL_OSC_PORT:-8001}"

if [[ -f "${OLMS_WEBUI_CONF}" ]]; then
    # shellcheck disable=SC1090
    source "${OLMS_WEBUI_CONF}"
fi

# Fallback to repo-relative files when running directly from source tree
if [[ ! -f "${OLMS_WEBUI_SESSION}" && -n "${OLMS_REPO_ROOT}" && -f "${OLMS_REPO_ROOT}/webui/olms-diag.json" ]]; then
    OLMS_WEBUI_SESSION="${OLMS_REPO_ROOT}/webui/olms-diag.json"
fi
if [[ ! -f "${OLMS_WEBUI_CUSTOM_MODULE}" && -n "${OLMS_REPO_ROOT}" && -f "${OLMS_REPO_ROOT}/webui/custom-module.js" ]]; then
    OLMS_WEBUI_CUSTOM_MODULE="${OLMS_REPO_ROOT}/webui/custom-module.js"
fi
if [[ ! -f "${OLMS_WEBUI_THEME}" && -n "${OLMS_REPO_ROOT}" && -f "${OLMS_REPO_ROOT}/webui/theme/olms-default.css" ]]; then
    OLMS_WEBUI_THEME="${OLMS_REPO_ROOT}/webui/theme/olms-default.css"
fi
if [[ ! -d "${OLMS_WEBUI_DIR}" && -n "${OLMS_REPO_ROOT}" && -d "${OLMS_REPO_ROOT}/webui" ]]; then
    OLMS_WEBUI_DIR="${OLMS_REPO_ROOT}/webui"
fi

CUR_MODE="$(olms_get_status_field mode idle)"
if [[ "${CUR_MODE}" == "dsp-node" ]]; then
    log_info "Web UI disabled in --dsp-node mode; exiting cleanly."
    exit 0
fi

BIND_HOST="${OLMS_WEBUI_BIND_LOCAL}"
if [[ "${CUR_MODE}" == "prod" || "${OLMS_WEBUI_LOCAL_ALLOW_LAN}" == "1" ]]; then
    BIND_HOST="${OLMS_WEBUI_BIND_PROD}"
fi

export HOME="${OLMS_STATE_DIR}"
export XDG_CONFIG_HOME="${OLMS_STATE_DIR}/.config"
export XDG_CACHE_HOME="${OLMS_STATE_DIR}/.cache"
export OLMS_WEBUI_BIND_HOST="${BIND_HOST}"
export OLMS_WEBUI_PORT
export OLMS_WEBUI_OSC_PORT
export OLMS_OSC_PORT
export OLMS_STATUS_FILE
export OLMS_HEALTH_FILE
export OLMS_LATENCY_FILE
export OLMS_HW_PROFILE_FILE
export OLMS_CALIBRATION_FILE
export OLMS_CALIBRATION_RUN_FILE
export OLMS_SPONSOR_PACK_DIR
export OLMS_SPONSOR_MANIFEST_FILE
export OLMS_WEBUI_DIR
export OLMS_TOOLS_DIR
export OLMS_AUTH_FILE
export OLMS_CONTROLLERS_DIR
export OLMS_CTRL_OSC_PORT

OSC_CACHE_DIR="${XDG_CACHE_HOME}/open-stage-control"
mkdir -p "${OSC_CACHE_DIR}"

HTTP_BRIDGE="${OLMS_LIB_DIR}/webui-http-bridge.cjs"
if [[ -f "${HTTP_BRIDGE}" ]]; then
    export NODE_OPTIONS="--require ${HTTP_BRIDGE}${NODE_OPTIONS:+ ${NODE_OPTIONS}}"
elif [[ "${BIND_HOST}" != "0.0.0.0" && "${BIND_HOST}" != "::" ]]; then
    BIND_GUARD="${OLMS_LIB_DIR}/webui-bind-guard.cjs"
    export NODE_OPTIONS="--require ${BIND_GUARD}${NODE_OPTIONS:+ ${NODE_OPTIONS}}"
fi

if ! command -v open-stage-control >/dev/null 2>&1; then
    log_err "open-stage-control binary not found (install open-stage-control-node)."
    exit 1
fi

ARGS=(
    --no-gui
    --no-qrcode
    --read-only
    --port "${OLMS_WEBUI_PORT}"
    --osc-port "${OLMS_WEBUI_OSC_PORT}"
    --send "127.0.0.1:${OLMS_OSC_PORT}"
    --load "${OLMS_WEBUI_SESSION}"
    --custom-module "${OLMS_WEBUI_CUSTOM_MODULE}"
    --cache-dir "${OSC_CACHE_DIR}"
)

if [[ -f "${OLMS_WEBUI_THEME}" ]]; then
    ARGS+=(--theme "${OLMS_WEBUI_THEME}")
fi
if [[ -n "${OLMS_MIDI_DEVICE}" ]]; then
    ARGS+=(--midi "${OLMS_MIDI_DEVICE}")
fi

log_info "Starting Open Stage Control headless (mode=${CUR_MODE}, bind=${BIND_HOST}:${OLMS_WEBUI_PORT}, osc_in=${OLMS_WEBUI_OSC_PORT}, target=127.0.0.1:${OLMS_OSC_PORT})"
exec open-stage-control "${ARGS[@]}"

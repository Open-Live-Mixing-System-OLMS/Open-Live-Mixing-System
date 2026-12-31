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

# Core 0 WebRTC + Opus Media Gateway launcher for OLMS Core v2.0.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

# Defaults (overridable via /etc/olms/media-gateway.conf)
OLMS_MG_ENABLED=1
OLMS_MG_HTTP_PORT=8081
OLMS_MG_INTERNAL_PORT=18081
OLMS_WEBUI_PORT=8080
OLMS_WEBUI_BIND_LOCAL="127.0.0.1"
OLMS_WEBUI_BIND_PROD="0.0.0.0"
OLMS_WEBUI_LOCAL_ALLOW_LAN=0
OLMS_WEBUI_HTTPS_ENABLE="auto"
OLMS_WEBUI_HTTPS_PORT=8443
OLMS_TLS_CERT="/etc/olms/tls/olms.crt"
OLMS_TLS_KEY="/etc/olms/tls/olms.key"
OLMS_TALKBACK_SOURCE="webrtc"
OLMS_MONITOR_BITRATE=96000
OLMS_TALKBACK_BITRATE=24000
OLMS_AUTH_FILE="${OLMS_AUTH_FILE:-/etc/olms/auth.json}"
OLMS_MG_CONF="${OLMS_ETC_DIR}/media-gateway.conf"

if [[ -f "${OLMS_WEBUI_CONF}" ]]; then
    # shellcheck disable=SC1090
    source "${OLMS_WEBUI_CONF}"
fi
if [[ -f "${OLMS_MG_CONF}" ]]; then
    # shellcheck disable=SC1090
    source "${OLMS_MG_CONF}"
fi

if [[ "${OLMS_MG_ENABLED}" != "1" ]]; then
    log_info "Media gateway disabled via OLMS_MG_ENABLED=${OLMS_MG_ENABLED}; exiting cleanly."
    exit 0
fi

CUR_MODE="$(olms_get_status_field mode idle)"
if [[ "${CUR_MODE}" == "dsp-node" ]]; then
    log_info "Media gateway disabled in --dsp-node mode; exiting cleanly."
    exit 0
fi

# Per webrtc-media-gateway.md, stay optional/standby by default in --local mode
# (local USB headphone monitoring is < 5 ms) unless started on demand via 'olms media-gateway start'.
DEMAND_FLAG="${OLMS_RUN_DIR}/media-gateway-demand"
if [[ "${CUR_MODE}" == "local" && "${OLMS_MG_FORCE_LOCAL:-0}" != "1" && ! -f "${DEMAND_FLAG}" ]]; then
    log_info "Media gateway standby in --local mode (use 'olms media-gateway start' to enable on demand)."
    exit 0
fi

BIND_HOST="${OLMS_WEBUI_BIND_LOCAL}"
if [[ "${CUR_MODE}" == "prod" || "${CUR_MODE}" == "virtual" || "${OLMS_WEBUI_LOCAL_ALLOW_LAN}" == "1" ]]; then
    BIND_HOST="${OLMS_WEBUI_BIND_PROD}"
fi

if ! command -v node >/dev/null 2>&1; then
    log_err "node binary not found (required for media-gateway-proxy.cjs)."
    exit 1
fi

export JACK_DEFAULT_SERVER="olms"
export JACK_PROMISCUOUS_SERVER="audio"
export OLMS_CUR_MODE="${CUR_MODE}"
export OLMS_MG_BIND_HOST="${BIND_HOST}"
export OLMS_MG_HTTP_PORT
export OLMS_MG_INTERNAL_PORT
export OLMS_WEBUI_PORT
export OLMS_WEBUI_HTTPS_ENABLE
export OLMS_WEBUI_HTTPS_PORT
export OLMS_TLS_CERT
export OLMS_TLS_KEY
export OLMS_TALKBACK_SOURCE
export OLMS_MONITOR_BITRATE
export OLMS_TALKBACK_BITRATE
export OLMS_AUTH_FILE
export OLMS_MG_BIN="${OLMS_LIB_DIR}/olms-media-gateway"

log_info "Starting OLMS Media Gateway (mode=${CUR_MODE}, bind=${BIND_HOST}:${OLMS_MG_HTTP_PORT}, https=${OLMS_WEBUI_HTTPS_ENABLE}:${OLMS_WEBUI_HTTPS_PORT}, tb_src=${OLMS_TALKBACK_SOURCE})"
exec node "${OLMS_LIB_DIR}/media-gateway-proxy.cjs"

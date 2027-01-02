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

# Core 0 Dual-Deck Stereo Media Player launcher for OLMS Core v2.0 (ADR-012, P2-06).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

# Defaults (overridable via /etc/olms/player.conf)
OLMS_PLAYER_ENABLED=1
OLMS_PLAYER_HTTP_PORT=8082
OLMS_PLAYER_INTERNAL_PORT=18082
OLMS_WEBUI_BIND_LOCAL="127.0.0.1"
OLMS_WEBUI_BIND_PROD="0.0.0.0"
OLMS_WEBUI_LOCAL_ALLOW_LAN=0
OLMS_PLAYER_MEDIA_DIR="/mnt/olms-rec/media"
OLMS_PLAYER_FALLBACK_MEDIA_DIR="/var/lib/olms/media"
OLMS_PLAYER_PLAYLISTS_DIR="/var/lib/olms/playlists"
OLMS_KEY_MOUNT="/mnt/olms-key"
OLMS_PLAYER_CUSHION_SEC=3.0
OLMS_PLAYER_FADEOUT_MS=3000
OLMS_PLAYER_CROSSFADE_MS=0
OLMS_PLAYER_MAX_UPLOAD_MB=200
OLMS_PLAYER_MAX_RAM_PRELOAD_MB=128
OLMS_PLAYER_DECODER_NICE=-10
OLMS_AUTH_FILE="${OLMS_AUTH_FILE:-/etc/olms/auth.json}"
OLMS_PLAYER_CONF="${OLMS_ETC_DIR}/player.conf"

if [[ -f "${OLMS_WEBUI_CONF}" ]]; then
    # shellcheck disable=SC1090
    source "${OLMS_WEBUI_CONF}"
fi
if [[ -f "${OLMS_PLAYER_CONF}" ]]; then
    # shellcheck disable=SC1090
    source "${OLMS_PLAYER_CONF}"
fi

if [[ "${OLMS_PLAYER_ENABLED}" != "1" ]]; then
    log_info "Stereo Media Player disabled via OLMS_PLAYER_ENABLED=${OLMS_PLAYER_ENABLED}; exiting cleanly."
    exit 0
fi

CUR_MODE="$(olms_get_status_field mode idle)"
if [[ "${CUR_MODE}" == "dsp-node" ]]; then
    log_info "Stereo Media Player disabled in --dsp-node mode; exiting cleanly."
    exit 0
fi

BIND_HOST="${OLMS_WEBUI_BIND_LOCAL}"
if [[ "${CUR_MODE}" == "prod" || "${CUR_MODE}" == "virtual" || "${OLMS_WEBUI_LOCAL_ALLOW_LAN}" == "1" ]]; then
    BIND_HOST="${OLMS_WEBUI_BIND_PROD}"
fi

if ! command -v node >/dev/null 2>&1; then
    log_err "node binary not found (required for player-bridge.cjs)."
    exit 1
fi

export JACK_DEFAULT_SERVER="olms"
export JACK_PROMISCUOUS_SERVER="audio"
export OLMS_CUR_MODE="${CUR_MODE}"
export OLMS_PLAYER_BIND_HOST="${BIND_HOST}"
export OLMS_PLAYER_HTTP_PORT
export OLMS_PLAYER_INTERNAL_PORT
export OLMS_PLAYER_MEDIA_DIR
export OLMS_PLAYER_FALLBACK_MEDIA_DIR
export OLMS_PLAYER_PLAYLISTS_DIR
export OLMS_KEY_MOUNT
export OLMS_PLAYER_CUSHION_SEC
export OLMS_PLAYER_FADEOUT_MS
export OLMS_PLAYER_CROSSFADE_MS
export OLMS_PLAYER_MAX_UPLOAD_MB
export OLMS_PLAYER_MAX_RAM_PRELOAD_MB
export OLMS_PLAYER_DECODER_NICE
export OLMS_AUTH_FILE
export OLMS_PLAYER_BIN="${OLMS_LIB_DIR}/olms-player"
export OLMS_USB_TOPOLOGY_TOOL="${OLMS_TOOLS_DIR}/olms-usb-topology.sh"

log_info "Starting OLMS Stereo Media Player (mode=${CUR_MODE}, bind=${BIND_HOST}:${OLMS_PLAYER_HTTP_PORT}, cushion=${OLMS_PLAYER_CUSHION_SEC}s, nice=${OLMS_PLAYER_DECODER_NICE})"
exec node "${OLMS_LIB_DIR}/player-bridge.cjs"

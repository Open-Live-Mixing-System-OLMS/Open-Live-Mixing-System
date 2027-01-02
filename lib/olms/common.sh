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

# Shared constants and helpers for OLMS Core v2.0 (sourced by lib/olms, bin/olms, tools).

OLMS_VERSION="2.0.0"
OLMS_RUN_DIR="${OLMS_RUN_DIR:-/run/olms}"
OLMS_STATE_DIR="${OLMS_STATE_DIR:-/var/lib/olms}"
OLMS_PROFILES_DIR="${OLMS_PROFILES_DIR:-/var/lib/olms/profiles}"
OLMS_ACTIVE_PROFILE_DIR="${OLMS_ACTIVE_PROFILE_DIR:-/var/lib/olms/profiles/active}"
OLMS_ETC_DIR="${OLMS_ETC_DIR:-/etc/olms}"
OLMS_HW_PROFILE_FILE="${OLMS_HW_PROFILE_FILE:-/etc/olms/hardware-profile.json}"
OLMS_STORAGE_CONF="${OLMS_STORAGE_CONF:-/etc/olms/storage.conf}"
OLMS_WEBUI_CONF="${OLMS_WEBUI_CONF:-/etc/olms/webui.conf}"
OLMS_AUTH_FILE="${OLMS_AUTH_FILE:-/etc/olms/auth.json}"
OLMS_CONTROLLERS_DIR="${OLMS_CONTROLLERS_DIR:-/etc/olms/controllers}"
OLMS_CTRL_OSC_PORT="${OLMS_CTRL_OSC_PORT:-8001}"
OLMS_STATUS_FILE="${OLMS_STATUS_FILE:-/run/olms/status.json}"
OLMS_HEALTH_FILE="${OLMS_HEALTH_FILE:-/run/olms/health.json}"
OLMS_LATENCY_FILE="${OLMS_LATENCY_FILE:-/run/olms/latency-test.json}"
OLMS_CALIBRATION_FILE="${OLMS_CALIBRATION_FILE:-/var/lib/olms/profiles/calibration.json}"
OLMS_CALIBRATION_RUN_FILE="${OLMS_CALIBRATION_RUN_FILE:-/run/olms/calibration.json}"
OLMS_SPONSOR_PACK_DIR="${OLMS_SPONSOR_PACK_DIR:-/var/lib/olms/sponsor-pack}"
OLMS_SPONSOR_MANIFEST_FILE="${OLMS_SPONSOR_MANIFEST_FILE:-/var/lib/olms/sponsor-pack/current/manifest.json}"
OLMS_ENGINE_CONF="${OLMS_ENGINE_CONF:-/etc/olms/engine.conf}"
OLMS_CONTROL_SOCK="${OLMS_CONTROL_SOCK:-/run/olms/control.sock}"
OLMS_METER_SHM="${OLMS_METER_SHM:-/olms-meters}"
OLMS_CONTROL_HUB_CONF="${OLMS_CONTROL_HUB_CONF:-/etc/olms/control-hub.conf}"
OLMS_OSC_PORT="${OLMS_OSC_PORT:-3819}"
OLMS_NETWORK_CONF="${OLMS_NETWORK_CONF:-/etc/olms/network.conf}"
OLMS_NODES_FILE="${OLMS_NODES_FILE:-/run/olms/nodes.json}"
OLMS_NETWORK_RUN_FILE="${OLMS_NETWORK_RUN_FILE:-/run/olms/network.json}"
OLMS_CLOCK_STATUS_FILE="${OLMS_CLOCK_STATUS_FILE:-/run/olms/clock.json}"
OLMS_CRASH_STATE_FILE="${OLMS_CRASH_STATE_FILE:-/run/olms/crash-state.json}"
OLMS_REPORTS_DIR="${OLMS_REPORTS_DIR:-/var/lib/olms/reports}"

export JACK_DEFAULT_SERVER="${JACK_DEFAULT_SERVER:-olms}"
export JACK_PROMISCUOUS_SERVER="${JACK_PROMISCUOUS_SERVER:-audio}"
export JACK_NO_AUDIO_RESERVATION="${JACK_NO_AUDIO_RESERVATION:-1}"

# Resolve installed paths or repo-relative paths seamlessly
olms_resolve_dirs() {
    local self_dir
    self_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    if [[ -d "${self_dir}/../../tools" ]]; then
        OLMS_REPO_ROOT="$(cd "${self_dir}/../.." && pwd)"
        OLMS_LIB_DIR="${OLMS_REPO_ROOT}/lib/olms"
        OLMS_TOOLS_DIR="${OLMS_REPO_ROOT}/tools"
        OLMS_SHIELD_BIN="${OLMS_REPO_ROOT}/config/systemd/olms-cpu-shield.sh"
    else
        OLMS_REPO_ROOT=""
        OLMS_LIB_DIR="/usr/lib/olms"
        OLMS_TOOLS_DIR="/usr/share/olms/tools"
        OLMS_SHIELD_BIN="/usr/lib/olms/olms-cpu-shield.sh"
    fi
}
olms_resolve_dirs

log_info() { echo "[OLMS] $*"; }
log_warn() { echo "[OLMS WARN] $*" >&2; }
log_err()  { echo "[OLMS ERROR] $*" >&2; }

# Active mixer engine selection (native | ardour) from /etc/olms/engine.conf
olms_get_engine() {
    local eng="native"
    if [[ -f "${OLMS_ENGINE_CONF}" ]]; then
        eng="$(
            # shellcheck disable=SC1090
            source "${OLMS_ENGINE_CONF}"
            echo "${OLMS_ENGINE:-native}"
        )"
    fi
    case "${eng}" in
        native|ardour) echo "${eng}" ;;
        *)
            log_warn "Invalid OLMS_ENGINE='${eng}' in ${OLMS_ENGINE_CONF}; defaulting to 'native'."
            echo "native"
            ;;
    esac
}

olms_engine_service_unit() {
    local eng="${1:-$(olms_get_engine)}"
    if [[ "${eng}" == "ardour" ]]; then
        echo "olms-ardour.service"
    else
        echo "olms-engine.service"
    fi
}

resolve_olms_engine_bin() {
    if [[ -x /usr/lib/olms/olms-engine ]]; then
        echo "/usr/lib/olms/olms-engine"
        return 0
    fi
    if [[ -n "${OLMS_REPO_ROOT:-}" && -x "${OLMS_REPO_ROOT}/src/olms-engine/build-release/olms-engine" ]]; then
        echo "${OLMS_REPO_ROOT}/src/olms-engine/build-release/olms-engine"
        return 0
    fi
    return 1
}


resolve_olms_control_hub_bin() {
    if [[ -x /usr/lib/olms/olms-control-hub ]]; then
        echo "/usr/lib/olms/olms-control-hub"
        return 0
    fi
    if [[ -n "${OLMS_REPO_ROOT:-}" && -x "${OLMS_REPO_ROOT}/src/olms-control-hub/target/release/olms-control-hub" ]]; then
        echo "${OLMS_REPO_ROOT}/src/olms-control-hub/target/release/olms-control-hub"
        return 0
    fi
    return 1
}

resolve_olms_dsp_node_bin() {
    if [[ -x /usr/lib/olms/olms-dsp-node ]]; then
        echo "/usr/lib/olms/olms-dsp-node"
        return 0
    fi
    if [[ -n "${OLMS_REPO_ROOT:-}" && -x "${OLMS_REPO_ROOT}/src/olms-engine/build-release/olms-dsp-node" ]]; then
        echo "${OLMS_REPO_ROOT}/src/olms-engine/build-release/olms-dsp-node"
        return 0
    fi
    return 1
}

resolve_olms_sandbox_bin() {
    if [[ -x /usr/lib/olms/olms-plugin-sandbox ]]; then
        echo "/usr/lib/olms/olms-plugin-sandbox"
        return 0
    fi
    if [[ -n "${OLMS_REPO_ROOT:-}" && -x "${OLMS_REPO_ROOT}/src/olms-engine/build-release/olms-plugin-sandbox" ]]; then
        echo "${OLMS_REPO_ROOT}/src/olms-engine/build-release/olms-plugin-sandbox"
        return 0
    fi
    return 1
}

olms_get_active_tier() {
    python3 - "${OLMS_HW_PROFILE_FILE}" <<'EOF_TIER'
import json, sys
from pathlib import Path
p = Path(sys.argv[1])
tier = 48
if p.is_file():
    try:
        raw = int(json.loads(p.read_text(encoding="utf-8")).get("active_profile", {}).get("tier", 48))
        if raw in (8, 16, 24, 32, 40, 48):
            tier = raw
    except Exception:
        pass
print(tier)
EOF_TIER
}

# Dynamic Ardour 9 binary resolution (ADR-008: zero hardcoded patch numbers)
resolve_hardour_bin() {
    local bin
    bin="$(compgen -G "/usr/lib/ardour9/hardour-*" 2>/dev/null | sort -V | tail -n 1 || true)"
    if [[ -z "${bin}" || ! -x "${bin}" ]]; then
        return 1
    fi
    echo "${bin}"
}

resolve_ardour_gui_bin() {
    local bin
    bin="$(command -v ardour9 || true)"
    if [[ -z "${bin}" && -x /usr/bin/ardour9 ]]; then
        bin="/usr/bin/ardour9"
    fi
    if [[ -z "${bin}" || ! -x "${bin}" ]]; then
        return 1
    fi
    echo "${bin}"
}

resolve_ardour_lua_bin() {
    local bin
    bin="$(command -v ardour9-lua || true)"
    if [[ -z "${bin}" && -x /usr/bin/ardour9-lua ]]; then
        bin="/usr/bin/ardour9-lua"
    fi
    if [[ -z "${bin}" || ! -x "${bin}" ]]; then
        return 1
    fi
    echo "${bin}"
}

# Dynamic CPU topology from nproc (never hardcode Core 2-3)
get_cpu_topology() {
    local total
    total="$(nproc --all)"
    if (( total >= 4 )); then
        OLMS_SYSTEM_CPUS="0"
        OLMS_IRQ_CPU="1"
        OLMS_AUDIO_CPUS="2-$((total - 1))"
        OLMS_AUDIO_CORE_COUNT="$((total - 2))"
    elif (( total == 3 )); then
        OLMS_SYSTEM_CPUS="0"
        OLMS_IRQ_CPU="1"
        OLMS_AUDIO_CPUS="2"
        OLMS_AUDIO_CORE_COUNT="1"
    elif (( total == 2 )); then
        OLMS_SYSTEM_CPUS="0"
        OLMS_IRQ_CPU="0"
        OLMS_AUDIO_CPUS="1"
        OLMS_AUDIO_CORE_COUNT="1"
    else
        OLMS_SYSTEM_CPUS="0"
        OLMS_IRQ_CPU="0"
        OLMS_AUDIO_CPUS="0"
        OLMS_AUDIO_CORE_COUNT="1"
    fi
    export OLMS_TOTAL_CPUS="${total}" OLMS_SYSTEM_CPUS OLMS_IRQ_CPU OLMS_AUDIO_CPUS OLMS_AUDIO_CORE_COUNT
}

# Compute hex smp_affinity mask for a single CPU index
cpu_to_hex_mask() {
    local cpu="$1"
    python3 -c "print(f'{1 << int(\"${cpu}\"):x}')"
}

# Atomic JSON write via python3 stdlib (zero jq dependency)
olms_write_json_stdin() {
    local target="$1"
    python3 - "${target}" <<'EOF_PY'
import json
import os
import sys
import tempfile
from pathlib import Path

target = Path(sys.argv[1])
payload = json.load(sys.stdin)
target.parent.mkdir(parents=True, exist_ok=True)
fd, tmp_name = tempfile.mkstemp(dir=str(target.parent), prefix=f".{target.name}.")
try:
    with os.fdopen(fd, "w", encoding="utf-8") as fh:
        json.dump(payload, fh, indent=2)
        fh.write("\n")
    os.chmod(tmp_name, 0o664)
    os.replace(tmp_name, target)
except Exception:
    try:
        os.unlink(tmp_name)
    except OSError:
        pass
    raise
EOF_PY
}

# Dynamically detect invoking or active desktop user (never hardcode usernames)
detect_desktop_user() {
    if [[ -n "${SUDO_USER:-}" && "${SUDO_USER}" != "root" && "${SUDO_USER}" != "olms" ]]; then
        echo "${SUDO_USER}"
        return 0
    fi
    if [[ -n "${USER:-}" && "${USER}" != "root" && "${USER}" != "olms" ]]; then
        echo "${USER}"
        return 0
    fi
    if command -v loginctl >/dev/null 2>&1; then
        local u
        u="$(loginctl list-sessions --no-legend 2>/dev/null | awk '$3 != "root" && $3 != "olms" && $3 != "" {print $3; exit}' || true)"
        if [[ -n "${u}" ]]; then
            echo "${u}"
            return 0
        fi
    fi
    return 1
}

# Find active Ardour session directory and snapshot name under /var/lib/olms/profiles/active/
find_active_session() {
    local base="${OLMS_ACTIVE_PROFILE_DIR}"
    [[ -d "${base}" ]] || return 1
    local ardour_file
    ardour_file="$(find "${base}" -maxdepth 2 -type f -name '*.ardour' 2>/dev/null | head -n 1 || true)"
    [[ -n "${ardour_file}" ]] || return 1
    OLMS_SESSION_FILE="${ardour_file}"
    OLMS_SESSION_DIR="$(dirname "${ardour_file}")"
    OLMS_SESSION_NAME="$(basename "${ardour_file}" .ardour)"
    export OLMS_SESSION_FILE OLMS_SESSION_DIR OLMS_SESSION_NAME
}

# Read Web UI port/bind host from /etc/olms/webui.conf (defaults if absent)
olms_get_webui_bind_host() {
    local mode="${1:-$(olms_get_status_field mode idle)}"
    local bind_local="127.0.0.1"
    local bind_prod="0.0.0.0"
    local allow_lan="0"
    if [[ -f "${OLMS_WEBUI_CONF}" ]]; then
        read -r bind_local bind_prod allow_lan < <(
            # shellcheck disable=SC1090
            source "${OLMS_WEBUI_CONF}"
            printf "%s %s %s\n"                 "${OLMS_WEBUI_BIND_LOCAL:-127.0.0.1}"                 "${OLMS_WEBUI_BIND_PROD:-0.0.0.0}"                 "${OLMS_WEBUI_LOCAL_ALLOW_LAN:-0}"
        )
    fi
    if [[ "${mode}" == "prod" || "${allow_lan}" == "1" ]]; then
        echo "${bind_prod}"
    else
        echo "${bind_local}"
    fi
}

olms_get_webui_port() {
    local port="8080"
    if [[ -f "${OLMS_WEBUI_CONF}" ]]; then
        port="$(
            # shellcheck disable=SC1090
            source "${OLMS_WEBUI_CONF}"
            echo "${OLMS_WEBUI_PORT:-8080}"
        )"
    fi
    echo "${port}"
}

# Load /etc/olms/network.conf with safe defaults (Phase 1-2 USB-only leaves AoIP inactive).
olms_load_network_conf() {
    OLMS_NET_TOPOLOGY="${OLMS_NET_TOPOLOGY:-A}"
    OLMS_NET_AOIP_ACTIVE="${OLMS_NET_AOIP_ACTIVE:-0}"
    OLMS_NET_NODE_ROLE="${OLMS_NET_NODE_ROLE:-master}"
    OLMS_NET_AUDIO_NIC="${OLMS_NET_AUDIO_NIC:-}"
    OLMS_NET_AUDIO_MAC="${OLMS_NET_AUDIO_MAC:-}"
    OLMS_NET_CONTROL_NIC="${OLMS_NET_CONTROL_NIC:-}"
    OLMS_NET_CONTROL_MAC="${OLMS_NET_CONTROL_MAC:-}"
    OLMS_NET_IPV4LL="${OLMS_NET_IPV4LL:-1}"
    OLMS_NET_AUDIO_DHCP="${OLMS_NET_AUDIO_DHCP:-0}"
    OLMS_NET_AUDIO_DHCP_CIDR="${OLMS_NET_AUDIO_DHCP_CIDR:-192.168.50.1/24}"
    OLMS_NET_AUDIO_DHCP_RANGE="${OLMS_NET_AUDIO_DHCP_RANGE:-192.168.50.10,192.168.50.250,12h}"
    OLMS_NET_AUDIO_PRESERVE_IP="${OLMS_NET_AUDIO_PRESERVE_IP:-0}"
    OLMS_NET_PTP_MODE="${OLMS_NET_PTP_MODE:-auto}"
    OLMS_NET_COALESCE_USECS="${OLMS_NET_COALESCE_USECS:-auto}"
    OLMS_NET_LAB_ALLOW_100M="${OLMS_NET_LAB_ALLOW_100M:-0}"
    OLMS_NET_TRANSPORT="${OLMS_NET_TRANSPORT:-auto}"
    OLMS_NET_MASTER_IP="${OLMS_NET_MASTER_IP:-}"
    OLMS_NET_NETJACK_PORT="${OLMS_NET_NETJACK_PORT:-19000}"
    OLMS_NET_NETJACK_LATENCY="${OLMS_NET_NETJACK_LATENCY:-1}"
    OLMS_NET_NETJACK_CHANNELS="${OLMS_NET_NETJACK_CHANNELS:-8}"
    OLMS_NET_ZITA_BASE_PORT="${OLMS_NET_ZITA_BASE_PORT:-20000}"
    OLMS_NET_ZITA_BUFF_MS="${OLMS_NET_ZITA_BUFF_MS:-4}"
    OLMS_NET_ZITA_CHANNELS_UP="${OLMS_NET_ZITA_CHANNELS_UP:-8}"
    OLMS_NET_ZITA_CHANNELS_DOWN="${OLMS_NET_ZITA_CHANNELS_DOWN:-2}"
    OLMS_NET_SLAVE_LOCAL_CHANNELS="${OLMS_NET_SLAVE_LOCAL_CHANNELS:-}"
    OLMS_NET_SLAVE_RETURN_AUX="${OLMS_NET_SLAVE_RETURN_AUX:-1}"
    OLMS_NET_INSERT_SLOTS="${OLMS_NET_INSERT_SLOTS:-4}"
    OLMS_NET_TELEMETRY_PORT="${OLMS_NET_TELEMETRY_PORT:-8095}"
    OLMS_NET_USB_SECONDARY_CARDS="${OLMS_NET_USB_SECONDARY_CARDS:-}"
    OLMS_NET_REDUNDANCY_MODE="${OLMS_NET_REDUNDANCY_MODE:-off}"
    OLMS_NET_MIRROR_TARGET="${OLMS_NET_MIRROR_TARGET:-}"
    OLMS_NET_MIRROR_PORT="${OLMS_NET_MIRROR_PORT:-8096}"
    OLMS_MASTER_CLOCK_SOURCE="${OLMS_MASTER_CLOCK_SOURCE:-auto}"
    OLMS_MASTER_CLOCK_DEVICE="${OLMS_MASTER_CLOCK_DEVICE:-}"
    OLMS_MASTER_CLOCK_TIMEOUT_S="${OLMS_MASTER_CLOCK_TIMEOUT_S:-8}"
    OLMS_MASTER_CLOCK_FALLBACK="${OLMS_MASTER_CLOCK_FALLBACK:-local}"
    if [[ -r "${OLMS_NETWORK_CONF}" ]]; then
        # shellcheck disable=SC1090
        source "${OLMS_NETWORK_CONF}"
    fi
}

olms_is_wireless_nic() {
    local iface="${1:-}"
    [[ -n "${iface}" ]] || return 1
    [[ -d "/sys/class/net/${iface}/wireless" ]] && return 0
    if [[ -r "/sys/class/net/${iface}/uevent" ]]; then
        grep -q '^DEVTYPE=wlan$' "/sys/class/net/${iface}/uevent" && return 0
    fi
    return 1
}

olms_resolve_nic_by_mac() {
    local target_mac="${1,,}"
    [[ -n "${target_mac}" ]] || return 1
    local d addr name
    for d in /sys/class/net/*; do
        [[ -r "${d}/address" ]] || continue
        addr="$(tr '[:upper:]' '[:lower:]' < "${d}/address")"
        if [[ "${addr}" == "${target_mac}" ]]; then
            name="$(basename "${d}")"
            echo "${name}"
            return 0
        fi
    done
    return 1
}

olms_get_webui_url() {
    local mode="${1:-$(olms_get_status_field mode idle)}"
    local host port
    host="$(olms_get_webui_bind_host "${mode}")"
    port="$(olms_get_webui_port)"
    if [[ "${host}" == "0.0.0.0" || "${host}" == "::" ]]; then
        echo "http://0.0.0.0:${port}"
    else
        echo "http://${host}:${port}"
    fi
}

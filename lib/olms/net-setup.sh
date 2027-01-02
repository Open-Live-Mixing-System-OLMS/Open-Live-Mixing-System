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

# OLMS Core v2.0 — Stage Network Setup & Emergency Direct-Cable Bypass.
# Writes /etc/olms/network.conf, applies safe runtime RT NIC tuning when AoIP is active,
# advertises _olms._tcp via Avahi, configures optional audio-NIC-only DHCP (Topology C),
# and invokes irq-pinning.sh for Core 1 Ethernet IRQ pinning.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

usage() {
    cat <<USAGE
Usage: olms net-setup [options]

Options:
  --topology <A|B|C|D>         Stage topology (A=Solo, B=2-PC direct, C=Simple switch, D=AES67/Managed)
  --role <master|dsp-node|slave-stagebox|plugin-rack>
                               Node role advertised over Avahi (_olms._tcp)
  --audio-nic <iface>          Dedicated Ethernet NIC for AoIP/DSP Farm (never Wi-Fi)
  --control-nic <iface>        Separate NIC/Wi-Fi interface for tablet/browser control
  --aoip <on|off>              Enable/disable AoIP runtime tuning & Core 1 NIC IRQ pinning
  --audio-dhcp <on|off>        Topology C optional DHCP bound strictly to audio-nic
  --transport <auto|netjack2|zita-njbridge>
                               ADR-015 OLMS<->OLMS transport profile
  --master-ip <ipv4>           Optional unicast Master IP override (default: Avahi)
  --netjack-latency <0|1|2>    NetJACK2 latency cycles for --dsp-node (default: 1)
  --zita-buff <2|4|6>          zita-njbridge buffer ms for local-audio Slaves (default: 4)
  --insert-slots <0..8>        DSP Farm stereo insert slots (default: 4)
  --local-channels <range>     Slave local channels excluded from Master Mix-Minus
  --return-aux <1..15>         Master Aux index for Slave Band Mix return
  --usb-secondary <cards>      Local secondary ALSA cards for zita-ajbridge (-Q 48)
  --redundancy <off|primary|standby|state-primary|state-standby>
                               Hot-Standby AoIP (dsp-node/plugin-rack) or Warm-Standby state mirror (master+)
  --mirror-target <node_id>    Paired primary node_id for standby mirroring
  --mirror-port <port>         TCP sync port for AoIP mirroring (heartbeat = port+1)
  --ptp <off|auto|strict>      PTPv2 verification policy for net-check
  --preserve-ip                Keep current IPv4 address on audio-nic when applying
  --apply                      Save /etc/olms/network.conf AND apply runtime settings
  --emergency-direct [iface]   One-command stage bypass: Topology B, EEE/FC off, IPv4LL, Avahi
  --status                     Show current network config and active NIC state (read-only)
  --dry-run                    Print planned actions without changing files or NICs
  --force-in-show              Override CONFIG MODE safety lock (use with extreme care)
  -h, --help                   Show this help
USAGE
}

olms_load_network_conf

CLI_TOPOLOGY=""
CLI_ROLE=""
CLI_AUDIO_NIC=""
CLI_CONTROL_NIC=""
CLI_AOIP=""
CLI_AUDIO_DHCP=""
CLI_PTP=""
CLI_TRANSPORT=""
CLI_MASTER_IP=""
CLI_NJ_LAT=""
CLI_ZITA_BUFF=""
CLI_INSERT_SLOTS=""
CLI_LOCAL_CH=""
CLI_RET_AUX=""
CLI_USB_SEC=""
CLI_REDUNDANCY=""
CLI_MIRROR_TARGET=""
CLI_MIRROR_PORT="" 
CLI_PRESERVE_IP=0
DO_APPLY=0
DO_EMERGENCY=0
EMERGENCY_IFACE=""
DO_STATUS=0
DRY_RUN=0
FORCE_IN_SHOW=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --topology)
            CLI_TOPOLOGY="${2^^}"
            shift 2
            ;;
        --role)
            CLI_ROLE="$2"
            shift 2
            ;;
        --audio-nic)
            CLI_AUDIO_NIC="$2"
            shift 2
            ;;
        --control-nic)
            CLI_CONTROL_NIC="$2"
            shift 2
            ;;
        --aoip)
            CLI_AOIP="${2,,}"
            shift 2
            ;;
        --audio-dhcp)
            CLI_AUDIO_DHCP="${2,,}"
            shift 2
            ;;
        --transport)
            CLI_TRANSPORT="${2,,}"
            shift 2
            ;;
        --master-ip)
            CLI_MASTER_IP="$2"
            shift 2
            ;;
        --netjack-latency)
            CLI_NJ_LAT="$2"
            shift 2
            ;;
        --zita-buff)
            CLI_ZITA_BUFF="$2"
            shift 2
            ;;
        --insert-slots)
            CLI_INSERT_SLOTS="$2"
            shift 2
            ;;
        --local-channels)
            CLI_LOCAL_CH="$2"
            shift 2
            ;;
        --return-aux)
            CLI_RET_AUX="$2"
            shift 2
            ;;
        --usb-secondary)
            CLI_USB_SEC="$2"
            shift 2
            ;;
        --redundancy)
            CLI_REDUNDANCY="${2,,}"
            shift 2
            ;;
        --mirror-target)
            CLI_MIRROR_TARGET="$2"
            shift 2
            ;;
        --mirror-port)
            CLI_MIRROR_PORT="$2"
            shift 2
            ;;
        --ptp)
            CLI_PTP="${2,,}"
            shift 2
            ;;
        --preserve-ip)
            CLI_PRESERVE_IP=1
            shift
            ;;
        --apply)
            DO_APPLY=1
            shift
            ;;
        --emergency-direct)
            DO_EMERGENCY=1
            if [[ $# -ge 2 && "${2}" != -* ]]; then
                EMERGENCY_IFACE="$2"
                shift 2
            else
                shift
            fi
            ;;
        --status)
            DO_STATUS=1
            shift
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --force-in-show)
            FORCE_IN_SHOW=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            log_err "Unknown option: $1"
            usage
            exit 1
            ;;
    esac
done

run_cmd() {
    if (( DRY_RUN )); then
        log_info "[dry-run] $*"
        return 0
    fi
    "$@"
}

show_status() {
    local resolved_audio="" resolved_ctrl=""
    if [[ -n "${OLMS_NET_AUDIO_NIC}" && -d "/sys/class/net/${OLMS_NET_AUDIO_NIC}" ]]; then
        resolved_audio="${OLMS_NET_AUDIO_NIC}"
    elif [[ -n "${OLMS_NET_AUDIO_MAC}" ]]; then
        resolved_audio="$(olms_resolve_nic_by_mac "${OLMS_NET_AUDIO_MAC}" || true)"
    fi
    if [[ -n "${OLMS_NET_CONTROL_NIC}" && -d "/sys/class/net/${OLMS_NET_CONTROL_NIC}" ]]; then
        resolved_ctrl="${OLMS_NET_CONTROL_NIC}"
    elif [[ -n "${OLMS_NET_CONTROL_MAC}" ]]; then
        resolved_ctrl="$(olms_resolve_nic_by_mac "${OLMS_NET_CONTROL_MAC}" || true)"
    fi
    echo "=== OLMS Network Configuration (${OLMS_NETWORK_CONF}) ==="
    echo "  topology       : ${OLMS_NET_TOPOLOGY}"
    echo "  aoip_active    : ${OLMS_NET_AOIP_ACTIVE}"
    echo "  node_role      : ${OLMS_NET_NODE_ROLE}"
    echo "  audio_nic      : ${resolved_audio:-<unset>} (mac=${OLMS_NET_AUDIO_MAC:-<unset>})"
    echo "  control_nic    : ${resolved_ctrl:-<unset>} (mac=${OLMS_NET_CONTROL_MAC:-<unset>})"
    echo "  ipv4ll         : ${OLMS_NET_IPV4LL}"
    echo "  audio_dhcp     : ${OLMS_NET_AUDIO_DHCP} (${OLMS_NET_AUDIO_DHCP_CIDR})"
    echo "  preserve_ip    : ${OLMS_NET_AUDIO_PRESERVE_IP}"
    echo "  ptp_mode       : ${OLMS_NET_PTP_MODE}"
    echo "  coalesce_usecs : ${OLMS_NET_COALESCE_USECS}"
    echo "  lab_allow_100m : ${OLMS_NET_LAB_ALLOW_100M}"
    echo "  redundancy     : ${OLMS_NET_REDUNDANCY_MODE} (target=${OLMS_NET_MIRROR_TARGET:-<unset>}, port=${OLMS_NET_MIRROR_PORT})"
    if [[ -n "${resolved_audio}" ]]; then
        echo "--- Runtime state (${resolved_audio}) ---"
        ip -br addr show "${resolved_audio}" 2>/dev/null || true
        if command -v ethtool >/dev/null 2>&1; then
            ethtool "${resolved_audio}" 2>/dev/null | grep -E "Speed:|Duplex:|Auto-negotiation:|Link detected:" || true
            ethtool --show-eee "${resolved_audio}" 2>/dev/null | grep -E "EEE status:|Tx LPI:" || true
            ethtool -a "${resolved_audio}" 2>/dev/null | grep -E "RX:|TX:" || true
        fi
    fi
    echo "  avahi_service  : $([[ -f /etc/avahi/services/olms-node.service ]] && echo present || echo absent)"
    echo "  dnsmasq_audio  : $([[ -f /etc/olms/dnsmasq-audio.conf ]] && echo present || echo absent)"
}

if (( DO_STATUS )); then
    show_status
    exit 0
fi

# Enforce CONFIG MODE gate for structural writes/tuning unless dry-run or explicit override.
if (( ! DRY_RUN && ! FORCE_IN_SHOW )); then
    cur_op_state="$(olms_get_status_field op_state show)"
    if [[ "${cur_op_state}" == "show" ]]; then
        log_err "Refusing structural network changes in SHOW MODE."
        log_err "Run 'olms config-mode' first (or pass --dry-run to preview, --force-in-show to override)."
        exit 1
    fi
fi

# Merge overrides into target variables
if (( DO_EMERGENCY )); then
    OLMS_NET_TOPOLOGY="B"
    OLMS_NET_AOIP_ACTIVE="1"
    OLMS_NET_IPV4LL="1"
    OLMS_NET_AUDIO_DHCP="0"
    OLMS_NET_AUDIO_PRESERVE_IP="0"
    DO_APPLY=1
    if [[ -n "${EMERGENCY_IFACE}" ]]; then
        OLMS_NET_AUDIO_NIC="${EMERGENCY_IFACE}"
    fi
fi

[[ -n "${CLI_TOPOLOGY}" ]] && OLMS_NET_TOPOLOGY="${CLI_TOPOLOGY}"
[[ -n "${CLI_ROLE}" ]] && OLMS_NET_NODE_ROLE="${CLI_ROLE}"
[[ -n "${CLI_AUDIO_NIC}" ]] && OLMS_NET_AUDIO_NIC="${CLI_AUDIO_NIC}"
[[ -n "${CLI_CONTROL_NIC}" ]] && OLMS_NET_CONTROL_NIC="${CLI_CONTROL_NIC}"
[[ -n "${CLI_PTP}" ]] && OLMS_NET_PTP_MODE="${CLI_PTP}"
[[ -n "${CLI_TRANSPORT}" ]] && OLMS_NET_TRANSPORT="${CLI_TRANSPORT}"
[[ -n "${CLI_MASTER_IP}" ]] && OLMS_NET_MASTER_IP="${CLI_MASTER_IP}"
[[ -n "${CLI_NJ_LAT}" ]] && OLMS_NET_NETJACK_LATENCY="${CLI_NJ_LAT}"
[[ -n "${CLI_ZITA_BUFF}" ]] && OLMS_NET_ZITA_BUFF_MS="${CLI_ZITA_BUFF}"
[[ -n "${CLI_INSERT_SLOTS}" ]] && OLMS_NET_INSERT_SLOTS="${CLI_INSERT_SLOTS}"
[[ -n "${CLI_LOCAL_CH}" ]] && OLMS_NET_SLAVE_LOCAL_CHANNELS="${CLI_LOCAL_CH}"
[[ -n "${CLI_RET_AUX}" ]] && OLMS_NET_SLAVE_RETURN_AUX="${CLI_RET_AUX}"
[[ -n "${CLI_USB_SEC}" ]] && OLMS_NET_USB_SECONDARY_CARDS="${CLI_USB_SEC}"
[[ -n "${CLI_REDUNDANCY}" ]] && OLMS_NET_REDUNDANCY_MODE="${CLI_REDUNDANCY}"
[[ -n "${CLI_MIRROR_TARGET}" ]] && OLMS_NET_MIRROR_TARGET="${CLI_MIRROR_TARGET}"
[[ -n "${CLI_MIRROR_PORT}" ]] && OLMS_NET_MIRROR_PORT="${CLI_MIRROR_PORT}" 
if [[ -n "${CLI_AOIP}" ]]; then
    case "${CLI_AOIP}" in
        on|1|true|yes)  OLMS_NET_AOIP_ACTIVE="1" ;;
        off|0|false|no) OLMS_NET_AOIP_ACTIVE="0" ;;
        *) log_err "Invalid --aoip value '${CLI_AOIP}' (expected on|off)"; exit 1 ;;
    esac
fi
if [[ -n "${CLI_AUDIO_DHCP}" ]]; then
    case "${CLI_AUDIO_DHCP}" in
        on|1|true|yes)  OLMS_NET_AUDIO_DHCP="1" ;;
        off|0|false|no) OLMS_NET_AUDIO_DHCP="0" ;;
        *) log_err "Invalid --audio-dhcp value '${CLI_AUDIO_DHCP}' (expected on|off)"; exit 1 ;;
    esac
fi
if (( CLI_PRESERVE_IP )); then
    OLMS_NET_AUDIO_PRESERVE_IP="1"
fi

# Validate topology, role, PTP mode
case "${OLMS_NET_TOPOLOGY}" in
    A|B|C|D) ;;
    *) log_err "Invalid topology '${OLMS_NET_TOPOLOGY}' (expected A|B|C|D)"; exit 1 ;;
esac
case "${OLMS_NET_NODE_ROLE}" in
    master|dsp-node|slave-stagebox|plugin-rack) ;;
    *) log_err "Invalid role '${OLMS_NET_NODE_ROLE}' (expected master|dsp-node|slave-stagebox|plugin-rack)"; exit 1 ;;
esac
case "${OLMS_NET_PTP_MODE}" in
    off|auto|strict) ;;
    *) log_err "Invalid ptp mode '${OLMS_NET_PTP_MODE}' (expected off|auto|strict)"; exit 1 ;;
esac
case "${OLMS_NET_REDUNDANCY_MODE}" in
    off|primary|standby|state-primary|state-standby) ;;
    *) log_err "Invalid redundancy mode '${OLMS_NET_REDUNDANCY_MODE}' (expected off|primary|standby|state-primary|state-standby)"; exit 1 ;;
esac
if [[ ! "${OLMS_NET_MIRROR_PORT}" =~ ^[0-9]+$ ]] || (( OLMS_NET_MIRROR_PORT < 1024 || OLMS_NET_MIRROR_PORT > 65534 )); then
    log_err "Invalid mirror-port '${OLMS_NET_MIRROR_PORT}' (expected 1024..65534)"
    exit 1
fi
if [[ "${OLMS_NET_REDUNDANCY_MODE}" == "primary" || "${OLMS_NET_REDUNDANCY_MODE}" == "standby" ]]; then
    if [[ "${OLMS_NET_NODE_ROLE}" != "dsp-node" && "${OLMS_NET_NODE_ROLE}" != "plugin-rack" ]]; then
        log_err "Hot-Standby AoIP (--redundancy ${OLMS_NET_REDUNDANCY_MODE}) is restricted strictly to USB-less dsp-node/plugin-rack roles (got '${OLMS_NET_NODE_ROLE}')."
        log_err "For USB Master Warm-Standby state mirroring (no audio takeover), use: --redundancy state-primary|state-standby"
        exit 1
    fi
elif [[ "${OLMS_NET_REDUNDANCY_MODE}" == "state-primary" || "${OLMS_NET_REDUNDANCY_MODE}" == "state-standby" ]]; then
    if [[ "${OLMS_NET_NODE_ROLE}" != "master" && "${OLMS_NET_NODE_ROLE}" != "dsp-node" && "${OLMS_NET_NODE_ROLE}" != "plugin-rack" ]]; then
        log_err "Warm-Standby state mirroring (--redundancy ${OLMS_NET_REDUNDANCY_MODE}) is not supported for role '${OLMS_NET_NODE_ROLE}'."
        exit 1
    fi
fi

# Resolve audio/control NICs from MAC if needed
if [[ -z "${OLMS_NET_AUDIO_NIC}" && -n "${OLMS_NET_AUDIO_MAC}" ]]; then
    OLMS_NET_AUDIO_NIC="$(olms_resolve_nic_by_mac "${OLMS_NET_AUDIO_MAC}" || true)"
fi
if [[ -z "${OLMS_NET_CONTROL_NIC}" && -n "${OLMS_NET_CONTROL_MAC}" ]]; then
    OLMS_NET_CONTROL_NIC="$(olms_resolve_nic_by_mac "${OLMS_NET_CONTROL_MAC}" || true)"
fi

# In emergency-direct mode, pick first non-loopback wired Ethernet NIC if still unset
if (( DO_EMERGENCY )) && [[ -z "${OLMS_NET_AUDIO_NIC}" ]]; then
    for d in /sys/class/net/*; do
        cand="$(basename "${d}")"
        [[ "${cand}" == "lo" ]] && continue
        olms_is_wireless_nic "${cand}" && continue
        [[ -d "${d}/bridge" ]] && continue
        [[ -f "${d}/type" && "$(cat "${d}/type")" == "1" ]] || continue
        OLMS_NET_AUDIO_NIC="${cand}"
        log_info "Auto-selected wired NIC '${cand}' for emergency-direct mode."
        break
    done
fi

# Validate NIC assignment & isolation rules
if [[ -n "${OLMS_NET_AUDIO_NIC}" ]]; then
    if [[ ! -d "/sys/class/net/${OLMS_NET_AUDIO_NIC}" ]]; then
        log_err "Audio NIC '${OLMS_NET_AUDIO_NIC}' does not exist."
        exit 1
    fi
    if olms_is_wireless_nic "${OLMS_NET_AUDIO_NIC}"; then
        log_err "Refusing to assign wireless interface '${OLMS_NET_AUDIO_NIC}' as audio-nic."
        exit 1
    fi
    if [[ -n "${OLMS_NET_CONTROL_NIC}" && "${OLMS_NET_AUDIO_NIC}" == "${OLMS_NET_CONTROL_NIC}" ]]; then
        log_err "audio-nic and control-nic must be separate interfaces (got '${OLMS_NET_AUDIO_NIC}')."
        exit 1
    fi
    # Check Linux bridge isolation against any wireless interface
    if [[ -L "/sys/class/net/${OLMS_NET_AUDIO_NIC}/master" ]]; then
        master_br="$(basename "$(readlink -f "/sys/class/net/${OLMS_NET_AUDIO_NIC}/master")")"
        if [[ -d "/sys/class/net/${master_br}/brif" ]]; then
            for member in "/sys/class/net/${master_br}/brif"/*; do
                mname="$(basename "${member}")"
                if olms_is_wireless_nic "${mname}"; then
                    log_err "Refusing bridged audio-nic '${OLMS_NET_AUDIO_NIC}' sharing bridge '${master_br}' with wireless interface '${mname}'."
                    exit 1
                fi
            done
        fi
    fi
    if [[ -r "/sys/class/net/${OLMS_NET_AUDIO_NIC}/address" ]]; then
        OLMS_NET_AUDIO_MAC="$(cat "/sys/class/net/${OLMS_NET_AUDIO_NIC}/address")"
    fi
elif [[ "${OLMS_NET_AOIP_ACTIVE}" == "1" ]]; then
    log_err "AoIP is active (topology ${OLMS_NET_TOPOLOGY}) but no --audio-nic was specified."
    exit 1
fi

if [[ -n "${OLMS_NET_CONTROL_NIC}" ]]; then
    if [[ ! -d "/sys/class/net/${OLMS_NET_CONTROL_NIC}" ]]; then
        log_err "Control NIC '${OLMS_NET_CONTROL_NIC}' does not exist."
        exit 1
    fi
    if [[ -r "/sys/class/net/${OLMS_NET_CONTROL_NIC}/address" ]]; then
        OLMS_NET_CONTROL_MAC="$(cat "/sys/class/net/${OLMS_NET_CONTROL_NIC}/address")"
    fi
fi

# Require root for non-dry-run mutations
if (( ! DRY_RUN && EUID != 0 )); then
    log_err "Root privileges required to write ${OLMS_NETWORK_CONF} or tune NICs (use sudo or --dry-run)."
    exit 1
fi

# 1. Write /etc/olms/network.conf atomically
write_network_conf() {
    local content
    content="$(cat <<EOF_CONF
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

# Managed by: olms net-setup (CONFIG MODE only)
OLMS_NET_TOPOLOGY="${OLMS_NET_TOPOLOGY}"
OLMS_NET_AOIP_ACTIVE="${OLMS_NET_AOIP_ACTIVE}"
OLMS_NET_NODE_ROLE="${OLMS_NET_NODE_ROLE}"
OLMS_NET_AUDIO_NIC="${OLMS_NET_AUDIO_NIC}"
OLMS_NET_AUDIO_MAC="${OLMS_NET_AUDIO_MAC}"
OLMS_NET_CONTROL_NIC="${OLMS_NET_CONTROL_NIC}"
OLMS_NET_CONTROL_MAC="${OLMS_NET_CONTROL_MAC}"
OLMS_NET_IPV4LL="${OLMS_NET_IPV4LL}"
OLMS_NET_AUDIO_DHCP="${OLMS_NET_AUDIO_DHCP}"
OLMS_NET_AUDIO_DHCP_CIDR="${OLMS_NET_AUDIO_DHCP_CIDR}"
OLMS_NET_AUDIO_DHCP_RANGE="${OLMS_NET_AUDIO_DHCP_RANGE}"
OLMS_NET_AUDIO_PRESERVE_IP="${OLMS_NET_AUDIO_PRESERVE_IP}"
OLMS_NET_PTP_MODE="${OLMS_NET_PTP_MODE}"
OLMS_NET_COALESCE_USECS="${OLMS_NET_COALESCE_USECS}"
OLMS_NET_LAB_ALLOW_100M="${OLMS_NET_LAB_ALLOW_100M}"
OLMS_NET_TRANSPORT="${OLMS_NET_TRANSPORT}"
OLMS_NET_MASTER_IP="${OLMS_NET_MASTER_IP}"
OLMS_NET_NETJACK_PORT="${OLMS_NET_NETJACK_PORT}"
OLMS_NET_NETJACK_LATENCY="${OLMS_NET_NETJACK_LATENCY}"
OLMS_NET_NETJACK_CHANNELS="${OLMS_NET_NETJACK_CHANNELS}"
OLMS_NET_ZITA_BASE_PORT="${OLMS_NET_ZITA_BASE_PORT}"
OLMS_NET_ZITA_BUFF_MS="${OLMS_NET_ZITA_BUFF_MS}"
OLMS_NET_ZITA_CHANNELS_UP="${OLMS_NET_ZITA_CHANNELS_UP}"
OLMS_NET_ZITA_CHANNELS_DOWN="${OLMS_NET_ZITA_CHANNELS_DOWN}"
OLMS_NET_SLAVE_LOCAL_CHANNELS="${OLMS_NET_SLAVE_LOCAL_CHANNELS}"
OLMS_NET_SLAVE_POST_INST_FX_CHANNELS="${OLMS_NET_SLAVE_POST_INST_FX_CHANNELS:-}"
OLMS_NET_SLAVE_RETURN_AUX="${OLMS_NET_SLAVE_RETURN_AUX}"
OLMS_NET_INSERT_SLOTS="${OLMS_NET_INSERT_SLOTS}"
OLMS_NET_TELEMETRY_PORT="${OLMS_NET_TELEMETRY_PORT}"
OLMS_NET_USB_SECONDARY_CARDS="${OLMS_NET_USB_SECONDARY_CARDS}"
OLMS_NET_REDUNDANCY_MODE="${OLMS_NET_REDUNDANCY_MODE}"
OLMS_NET_MIRROR_TARGET="${OLMS_NET_MIRROR_TARGET}"
OLMS_NET_MIRROR_PORT="${OLMS_NET_MIRROR_PORT}"
OLMS_MASTER_CLOCK_SOURCE="${OLMS_MASTER_CLOCK_SOURCE:-auto}"
OLMS_MASTER_CLOCK_DEVICE="${OLMS_MASTER_CLOCK_DEVICE:-}"
OLMS_MASTER_CLOCK_TIMEOUT_S="${OLMS_MASTER_CLOCK_TIMEOUT_S:-8}"
OLMS_MASTER_CLOCK_FALLBACK="${OLMS_MASTER_CLOCK_FALLBACK:-local}"
EOF_CONF
)"
    if (( DRY_RUN )); then
        log_info "[dry-run] Write ${OLMS_NETWORK_CONF} (topology=${OLMS_NET_TOPOLOGY}, aoip=${OLMS_NET_AOIP_ACTIVE}, audio_nic=${OLMS_NET_AUDIO_NIC:-<none>}, preserve_ip=${OLMS_NET_AUDIO_PRESERVE_IP})"
        return 0
    fi
    local tmp_file
    mkdir -p "$(dirname "${OLMS_NETWORK_CONF}")"
    tmp_file="$(mktemp -t olms-network-conf.XXXXXX)"
    printf '%s\n' "${content}" > "${tmp_file}"
    install -m 0644 "${tmp_file}" "${OLMS_NETWORK_CONF}"
    rm -f "${tmp_file}"
    log_info "Saved ${OLMS_NETWORK_CONF}."
}

wait_nic_carrier() {
    local nic="$1"
    local timeout_s="${2:-6}"
    local carrier_file="/sys/class/net/${nic}/carrier"
    [[ -r "${carrier_file}" ]] || return 0
    local steps=$(( timeout_s * 4 ))
    local i=0
    local cur=""
    cur="$(cat "${carrier_file}" 2>/dev/null || echo 0)"
    if [[ "${cur}" == "1" ]]; then
        sleep 0.5
        cur="$(cat "${carrier_file}" 2>/dev/null || echo 0)"
        [[ "${cur}" == "1" ]] && return 0
    fi
    log_info "Waiting for ${nic} link carrier to stabilize after EEE/Flow-Control change..."
    while (( i < steps )); do
        cur="$(cat "${carrier_file}" 2>/dev/null || echo 0)"
        if [[ "${cur}" == "1" ]]; then
            sleep 0.5
            log_info "Link carrier up on ${nic}."
            return 0
        fi
        sleep 0.25
        i=$((i + 1))
    done
    log_warn "Timed out waiting for link carrier on ${nic} after ${timeout_s}s."
    return 0
}

tune_audio_nic_rt() {
    local nic="$1"
    if ! command -v ethtool >/dev/null 2>&1; then
        log_warn "ethtool not installed; skipping EEE/Flow-Control/coalescing tuning."
        return 0
    fi

    # Emergency direct: force clean Gigabit auto-negotiation
    if (( DO_EMERGENCY )); then
        run_cmd ethtool -s "${nic}" autoneg on || log_warn "Could not re-enable autoneg on ${nic}."
    fi

    # Disable Energy Efficient Ethernet (IEEE 802.3az)
    if (( DRY_RUN )); then
        log_info "[dry-run] ethtool --set-eee ${nic} eee off"
    else
        if ethtool --set-eee "${nic}" eee off 2>/dev/null; then
            log_info "Disabled EEE (802.3az) on ${nic}."
        else
            log_warn "Could not disable EEE on ${nic} (driver unsupported or transient link reset)."
        fi
    fi

    # Disable 802.3x Ethernet Flow Control (pause frames)
    if (( DRY_RUN )); then
        log_info "[dry-run] ethtool -A ${nic} autoneg off rx off tx off"
    else
        if ethtool -A "${nic}" autoneg off rx off tx off 2>/dev/null; then
            log_info "Disabled 802.3x Flow Control (autoneg/rx/tx off) on ${nic}."
        elif ethtool -A "${nic}" rx off tx off 2>/dev/null; then
            log_info "Disabled 802.3x Flow Control (rx/tx off) on ${nic}."
        else
            log_warn "Could not disable Flow Control on ${nic} (driver unsupported)."
        fi
    fi

    # Wait for PHY renegotiation after EEE / Flow-Control toggles (~2-3s on Realtek r8169)
    if ! (( DRY_RUN )); then
        wait_nic_carrier "${nic}" 6
    fi

    # Safe interrupt coalescing (preserve minimal 0/1 values in 'auto' mode)
    local cur_rx="" cur_tx=""
    if ! (( DRY_RUN )); then
        cur_rx="$(ethtool -c "${nic}" 2>/dev/null | awk '/^rx-usecs:/{print $2; exit}' || true)"
        cur_tx="$(ethtool -c "${nic}" 2>/dev/null | awk '/^tx-usecs:/{print $2; exit}' || true)"
    fi
    if [[ "${OLMS_NET_COALESCE_USECS}" == "auto" ]]; then
        if (( DRY_RUN )); then
            log_info "[dry-run] Coalescing auto: preserve minimal 0/1 usecs on ${nic}, else set 10 usecs."
        elif [[ "${cur_rx}" =~ ^[0-9]+$ && "${cur_rx}" -gt 10 ]]; then
            ethtool -C "${nic}" rx-usecs 10 tx-usecs 10 2>/dev/null \
                && log_info "Set coalescing rx/tx-usecs=10 on ${nic} (was rx=${cur_rx}, tx=${cur_tx:-?})." \
                || log_warn "Could not adjust interrupt coalescing on ${nic}."
        else
            log_info "Preserving minimal NIC coalescing on ${nic} (rx-usecs=${cur_rx:-n/a}, tx-usecs=${cur_tx:-n/a})."
        fi
    elif [[ "${OLMS_NET_COALESCE_USECS}" =~ ^[0-9]+$ ]]; then
        run_cmd ethtool -C "${nic}" rx-usecs "${OLMS_NET_COALESCE_USECS}" tx-usecs "${OLMS_NET_COALESCE_USECS}" \
            || log_warn "Could not set coalescing=${OLMS_NET_COALESCE_USECS} on ${nic}."
    fi
}

write_avahi_service() {
    local nic="$1"
    local svc_file="/etc/avahi/services/olms-node.service"
    local host_name osc_port
    host_name="$(uname -n 2>/dev/null || cat /etc/hostname 2>/dev/null || echo olms-node)"
    host_name="${host_name%%.*}"
    case "${OLMS_NET_NODE_ROLE}" in
        master|slave-stagebox) osc_port="${OLMS_OSC_PORT:-3819}" ;;
        plugin-rack)           osc_port="${OLMS_RACK_OSC_PORT:-8098}" ;;
        *)                     osc_port="0" ;;
    esac

    if (( DRY_RUN )); then
        log_info "[dry-run] Write ${svc_file} advertising _olms._tcp (node_id=${host_name}, role=${OLMS_NET_NODE_ROLE}, topology=${OLMS_NET_TOPOLOGY}, audio_nic=${nic})"
        return 0
    fi
    if [[ ! -d /etc/avahi/services ]]; then
        log_warn "/etc/avahi/services not found (install avahi for mDNS discovery)."
        return 0
    fi
    cat > "${svc_file}" <<EOF_AVAHI
<?xml version="1.0" standalone='no'?>
<!DOCTYPE service-group SYSTEM "avahi-service.dtd">
<!-- Copyright (C) 2026 Francesco Nano — OLMS GPLv3 -->
<service-group>
  <name replace-wildcards="yes">OLMS %h (${OLMS_NET_NODE_ROLE})</name>
  <service>
    <type>_olms._tcp</type>
    <port>8090</port>
    <txt-record>node_id=${host_name}</txt-record>
    <txt-record>role=${OLMS_NET_NODE_ROLE}</txt-record>
    <txt-record>topology=${OLMS_NET_TOPOLOGY}</txt-record>
    <txt-record>audio_nic=${nic}</txt-record>
    <txt-record>transport=${OLMS_NET_TRANSPORT}</txt-record>
    <txt-record>has_local_audio=$([[ "${OLMS_NET_NODE_ROLE}" == "dsp-node" ]] && echo 0 || echo 1)</txt-record>
    <txt-record>insert_slots=${OLMS_NET_INSERT_SLOTS}</txt-record>
    <txt-record>ch_up=${OLMS_NET_ZITA_CHANNELS_UP}</txt-record>
    <txt-record>ch_down=${OLMS_NET_ZITA_CHANNELS_DOWN}</txt-record>
    <txt-record>netjack_port=${OLMS_NET_NETJACK_PORT}</txt-record>
    <txt-record>zita_base_port=${OLMS_NET_ZITA_BASE_PORT}</txt-record>
    <txt-record>local_channels=${OLMS_NET_SLAVE_LOCAL_CHANNELS}</txt-record>
    <txt-record>return_aux=${OLMS_NET_SLAVE_RETURN_AUX}</txt-record>
    <txt-record>telemetry_port=${OLMS_NET_TELEMETRY_PORT}</txt-record>
    <txt-record>osc_port=${osc_port}</txt-record>
    <txt-record>redundancy_mode=${OLMS_NET_REDUNDANCY_MODE}</txt-record>
    <txt-record>audio_failover=$([[ "${OLMS_NET_REDUNDANCY_MODE}" == "primary" || "${OLMS_NET_REDUNDANCY_MODE}" == "standby" ]] && echo 1 || echo 0)</txt-record>
    <txt-record>mirror_target=${OLMS_NET_MIRROR_TARGET}</txt-record>
    <txt-record>mirror_port=${OLMS_NET_MIRROR_PORT}</txt-record>
    <txt-record>version=${OLMS_VERSION}</txt-record>
  </service>
</service-group>
EOF_AVAHI
    chmod 0644 "${svc_file}"
    if systemctl is-active --quiet avahi-daemon.service 2>/dev/null; then
        systemctl reload avahi-daemon.service 2>/dev/null || true
    fi
    log_info "Published Avahi service _olms._tcp -> ${svc_file}."
}

configure_ipv4ll() {
    local nic="$1"
    if [[ "${OLMS_NET_AUDIO_PRESERVE_IP}" == "1" ]]; then
        log_info "Preserving existing IPv4 address on ${nic} (--preserve-ip)."
        return 0
    fi
    if (( DRY_RUN )); then
        log_info "[dry-run] Configure IPv4 Link-Local (169.254.x.x/16) on ${nic} (no default gateway, no DNS)"
        return 0
    fi
    if command -v nmcli >/dev/null 2>&1 && systemctl is-active --quiet NetworkManager.service 2>/dev/null; then
        local conn_name="olms-audio-${nic}"
        if nmcli -t -f NAME connection show | grep -qx "${conn_name}"; then
            nmcli connection modify "${conn_name}" \
                connection.interface-name "${nic}" \
                ipv4.method link-local \
                ipv4.never-default yes \
                ipv4.ignore-auto-dns yes \
                ipv6.method ignore \
                connection.autoconnect yes
        else
            nmcli connection add type ethernet con-name "${conn_name}" ifname "${nic}" \
                ipv4.method link-local \
                ipv4.never-default yes \
                ipv4.ignore-auto-dns yes \
                ipv6.method ignore \
                connection.autoconnect yes
        fi
        nmcli connection up "${conn_name}"
        log_info "Activated NetworkManager IPv4LL profile '${conn_name}' on ${nic}."
    elif command -v avahi-autoipd >/dev/null 2>&1; then
        avahi-autoipd --force-bind --daemonize "${nic}" || true
        log_info "Started avahi-autoipd on ${nic}."
    else
        # Deterministic RFC 3927 fallback derived from NIC MAC address
        local oct3 oct4 mac
        mac="$(cat "/sys/class/net/${nic}/address")"
        oct3="$(( (0x${mac:12:2} % 253) + 1 ))"
        oct4="$(( (0x${mac:15:2} % 253) + 1 ))"
        ip link set "${nic}" up
        ip addr flush dev "${nic}" scope global || true
        ip addr add "169.254.${oct3}.${oct4}/16" dev "${nic}"
        log_info "Assigned fallback IPv4LL 169.254.${oct3}.${oct4}/16 on ${nic}."
    fi
}

teardown_vlans_and_dhcp() {
    local nic="$1"
    local dhcp_conf="/etc/olms/dnsmasq-audio.conf"
    if [[ -f "${dhcp_conf}" ]]; then
        run_cmd rm -f "${dhcp_conf}"
        log_info "Removed ${dhcp_conf}."
    fi
    if (( DRY_RUN )); then
        log_info "[dry-run] Stop any audio-NIC dnsmasq instance and remove VLAN sub-interfaces on ${nic}"
        return 0
    fi
    pkill -f "dnsmasq.*dnsmasq-audio.conf" 2>/dev/null || true
    local vlink
    while IFS= read -r vlink; do
        [[ -n "${vlink}" ]] || continue
        vlink="${vlink%%@*}"
        ip link delete "${vlink}" 2>/dev/null && log_info "Deleted VLAN interface ${vlink}." || true
    done < <(ip -o link show | awk -F': ' -v p="${nic}." '$2 ~ "^"p {print $2}')
}

configure_audio_dhcp() {
    local nic="$1"
    local dhcp_conf="/etc/olms/dnsmasq-audio.conf"
    if [[ "${OLMS_NET_AUDIO_DHCP}" != "1" ]]; then
        if (( DRY_RUN )); then
            [[ -f "${dhcp_conf}" ]] && log_info "[dry-run] Remove ${dhcp_conf} and stop audio dnsmasq"
        elif [[ -f "${dhcp_conf}" ]]; then
            rm -f "${dhcp_conf}"
            pkill -f "dnsmasq.*dnsmasq-audio.conf" 2>/dev/null || true
            log_info "Disabled audio-NIC DHCP (${dhcp_conf} removed)."
        fi
        return 0
    fi
    if [[ "${OLMS_NET_TOPOLOGY}" != "C" ]]; then
        log_warn "Audio-NIC DHCP is intended for Topology C (current: ${OLMS_NET_TOPOLOGY}). Proceeding strictly bound to ${nic}."
    fi
    if ! command -v dnsmasq >/dev/null 2>&1; then
        log_err "dnsmasq is required for --audio-dhcp on."
        exit 1
    fi
    if (( DRY_RUN )); then
        log_info "[dry-run] Write ${dhcp_conf} (interface=${nic}, bind-interfaces, port=0, no gateway/DNS, range=${OLMS_NET_AUDIO_DHCP_RANGE})"
        return 0
    fi
    cat > "${dhcp_conf}" <<EOF_DHCP
# Copyright (C) 2026 Francesco Nano — OLMS GPLv3
# Strictly audio-NIC-only DHCP server (Topology C). No DNS, no default gateway.
interface=${nic}
bind-interfaces
except-interface=lo
port=0
dhcp-authoritative
dhcp-range=${OLMS_NET_AUDIO_DHCP_RANGE}
dhcp-option=3
dhcp-option=6
log-facility=/run/olms/dnsmasq-audio.log
EOF_DHCP
    chmod 0644 "${dhcp_conf}"
    if [[ "${OLMS_NET_AUDIO_PRESERVE_IP}" != "1" ]]; then
        ip link set "${nic}" up
        ip addr replace "${OLMS_NET_AUDIO_DHCP_CIDR}" dev "${nic}"
    fi
    pkill -f "dnsmasq.*dnsmasq-audio.conf" 2>/dev/null || true
    dnsmasq --conf-file="${dhcp_conf}" --pid-file=/run/olms/dnsmasq-audio.pid
    log_info "Started audio-NIC-only dnsmasq on ${nic} (${OLMS_NET_AUDIO_DHCP_CIDR}, no gateway/DNS)."
}

# Execute
write_network_conf

if (( ! DO_APPLY )); then
    log_info "Configuration saved (pass --apply to tune NIC, Avahi, IP/DHCP, and Core 1 IRQ pinning)."
    exit 0
fi

if (( DO_EMERGENCY )); then
    log_info "=== EMERGENCY DIRECT-CABLE BYPASS (${OLMS_NET_AUDIO_NIC}) ==="
    teardown_vlans_and_dhcp "${OLMS_NET_AUDIO_NIC}"
fi

if [[ "${OLMS_NET_AOIP_ACTIVE}" == "1" ]]; then
    tune_audio_nic_rt "${OLMS_NET_AUDIO_NIC}"
    write_avahi_service "${OLMS_NET_AUDIO_NIC}"
    if [[ "${OLMS_NET_TOPOLOGY}" == "B" && "${OLMS_NET_IPV4LL}" == "1" ]]; then
        configure_ipv4ll "${OLMS_NET_AUDIO_NIC}"
    elif [[ "${OLMS_NET_TOPOLOGY}" == "C" && "${OLMS_NET_AUDIO_DHCP}" == "1" ]]; then
        configure_audio_dhcp "${OLMS_NET_AUDIO_NIC}"
    elif [[ "${OLMS_NET_TOPOLOGY}" == "C" && "${OLMS_NET_AUDIO_DHCP}" == "0" ]]; then
        configure_audio_dhcp "${OLMS_NET_AUDIO_NIC}"
        if [[ "${OLMS_NET_IPV4LL}" == "1" ]]; then
            configure_ipv4ll "${OLMS_NET_AUDIO_NIC}"
        fi
    fi
    if (( DRY_RUN )); then
        log_info "[dry-run] OLMS_AOIP_ACTIVE=1 ${OLMS_LIB_DIR}/irq-pinning.sh"
    else
        OLMS_AOIP_ACTIVE=1 "${OLMS_LIB_DIR}/irq-pinning.sh"
    fi
else
    log_info "AoIP inactive — Phase 1-2 USB-only network/IRQ behavior preserved."
    configure_audio_dhcp "${OLMS_NET_AUDIO_NIC:-}" || true
fi

log_info "olms net-setup complete (topology=${OLMS_NET_TOPOLOGY}, aoip=${OLMS_NET_AOIP_ACTIVE})."

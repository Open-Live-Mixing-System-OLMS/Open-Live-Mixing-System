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

# OLMS Core v2.0 — 100% Offline Router, Switch & OpenWrt Guide Generator.

set -euo pipefail

TOPO="ALL"
SHOW_CHECKLIST=0
SHOW_OPENWRT=0
SWITCH_MODEL=""

usage() {
    cat <<USAGE
Usage: olms net-guide [options]

Options:
  --topology <A|B|C|D|all>   Target stage topology (default: all)
  --checklist                Print stage wiring & router/switch checklists
  --openwrt                  Print ready-to-apply OpenWrt UCI preset snippets
  --switch <model>           Switch quick-reference card:
                             netgear-gs108e | netgear-m4250 | tplink-sg108e | mikrotik | all
  -h, --help                 Show this help
USAGE
}

if [[ $# -eq 0 ]]; then
    SHOW_CHECKLIST=1
fi

while [[ $# -gt 0 ]]; do
    case "$1" in
        --topology) TOPO="${2^^}"; shift 2 ;;
        --checklist) SHOW_CHECKLIST=1; shift ;;
        --openwrt) SHOW_OPENWRT=1; shift ;;
        --switch) SWITCH_MODEL="${2,,}"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "[OLMS ERROR] Unknown option: $1" >&2; usage; exit 1 ;;
    esac
done

case "${TOPO}" in
    A|B|C|D|ALL) ;;
    *) echo "[OLMS ERROR] Invalid topology '${TOPO}' (expected A|B|C|D|all)" >&2; exit 1 ;;
esac

if (( ! SHOW_CHECKLIST && ! SHOW_OPENWRT )) && [[ -z "${SWITCH_MODEL}" ]]; then
    SHOW_CHECKLIST=1
fi

print_checklist() {
    cat <<EOF_HEAD
=== OLMS Offline Stage Network Checklist (Topology: ${TOPO}) ===
EOF_HEAD
    if [[ "${TOPO}" == "ALL" || "${TOPO}" == "A" ]]; then
        cat <<'EOF_A'

[Topology A — Single PC + Tablet Wi-Fi (No AoIP)]
  - Audio path      : Local USB/PCIe/FireWire only (zero AoIP needed)
  - Tablet Wi-Fi    : Built-in AP or dedicated offline router (5 GHz preferred)
  - DHCP on AP      : Assign IP + netmask ONLY — omit DHCP default gateway (option 3)
                      so iOS/Android tablets keep 4G/5G without exposing DSP LAN
  - Security        : WPA2/WPA3-PSK, disable guest/client isolation for OSC/WS tablets
  - Verify          : olms net-check --topology A --no-aoip
EOF_A
    fi
    if [[ "${TOPO}" == "ALL" || "${TOPO}" == "B" ]]; then
        cat <<'EOF_B'

[Topology B — 2-PC Direct Gigabit Ethernet (Zero-Router Default)]
  - Cabling         : Single Cat5e/Cat6 Gigabit cable PC <-> PC (NO router/switch/DHCP)
  - Addressing      : IPv4 Link-Local (169.254.x.x/16) + Avahi/nss-mdns (_olms._tcp)
  - RT NIC tuning   : EEE (802.3az) OFF on BOTH PCs; Flow Control (802.3x) OFF on BOTH PCs
  - IRQ pinning     : Audio NIC IRQ pinned to Core 1 (automatic via olms net-setup --apply)
  - Control Wi-Fi   : Separate Wi-Fi interface/AP (never bridged with Audio NIC)
  - Setup command   : sudo olms net-setup --topology B --audio-nic <nic> --aoip on --apply
  - Verify command  : sudo olms net-check --peer <peer-ip-or-host.local>
  - Emergency reset : sudo olms net-setup --emergency-direct <nic>
EOF_B
    fi
    if [[ "${TOPO}" == "ALL" || "${TOPO}" == "C" ]]; then
        cat <<'EOF_C'

[Topology C — 3+ OLMS Nodes on Simple Unmanaged GbE Switch]
  - Switch          : Unmanaged Gigabit Ethernet (1000Mb/s Full, no 100Mb/s switches)
  - Addressing      : IPv4LL OR optional Master audio-NIC-only DHCP (--audio-dhcp on)
  - Isolation       : Keep Audio NICs on dedicated switch; Wi-Fi AP on separate NIC/LAN
  - RT NIC tuning   : EEE OFF, Flow Control OFF, Audio NIC IRQ on Core 1
  - Setup (Master)  : sudo olms net-setup --topology C --audio-nic <nic> --aoip on --audio-dhcp on --apply
  - Setup (Slave)   : sudo olms net-setup --topology C --role dsp-node --audio-nic <nic> --aoip on --apply
  - Verify          : sudo olms net-check --peer <peer-ip>
EOF_C
    fi
    if [[ "${TOPO}" == "ALL" || "${TOPO}" == "D" ]]; then
        cat <<'EOF_D'

[Topology D — Managed GbE Switch (AES67 / Dante / RAVENNA / NMOS)]
  - Managed switch  : Dedicated Audio VLAN (e.g. VLAN 10); Control/Wi-Fi on separate VLAN (e.g. VLAN 20)
  - Link / Duplex   : 1000Mb/s Full Duplex, auto-negotiation ON, Cat5e/Cat6 tested
  - EEE (802.3az)   : OFF globally and on all audio ports
  - Flow Control    : 802.3x RX/TX PAUSE frames OFF on all audio ports
  - Multicast       : IGMPv2/v3 Snooping ON + IGMP Querier ON (CRITICAL — prevents ~260s dropouts)
  - Fast Leave      : ON on edge ports (where supported); drop unknown multicast ON only after Querier verified
  - QoS / DSCP      : Strict Priority queue: DSCP EF (46) for PTPv2 (319/320), AF41 (34) for RTP (5004)
  - Filtering       : Disable DoS protection, SIP ALG, and multicast storm-control on Audio VLAN
  - PTPv2 HW clock  : Prefer Intel i210/i225 NICs (ethtool -T reports TX/RX_HARDWARE + PHC)
  - Required ports  : UDP 5353 (mDNS), 19000 (NetJACK2), 319/320 (PTP), 9875 (SAP), 5004 (RTP), 8090/8091 (OSC/WS)
  - Verify          : sudo olms net-check --topology D --aoip --multicast --peer <peer-ip>
EOF_D
    fi
}

print_openwrt() {
    cat <<'EOF_OWRT'
=== OLMS Offline OpenWrt UCI Preset (Review interfaces/VLANs before applying) ===

# 1. Isolated Tablet Wi-Fi AP (NO default gateway option 3, NO DNS hijack option 6)
uci set network.olms_ctrl='interface'
uci set network.olms_ctrl.proto='static'
uci set network.olms_ctrl.ipaddr='192.168.40.1'
uci set network.olms_ctrl.netmask='255.255.255.0'
uci set dhcp.olms_ctrl='dhcp'
uci set dhcp.olms_ctrl.interface='olms_ctrl'
uci set dhcp.olms_ctrl.start='10'
uci set dhcp.olms_ctrl.limit='60'
uci set dhcp.olms_ctrl.leasetime='12h'
uci -q delete dhcp.olms_ctrl.dhcp_option
uci add_list dhcp.olms_ctrl.dhcp_option='3'
uci add_list dhcp.olms_ctrl.dhcp_option='6'

# 2. Dedicated Audio Bridge / VLAN 10 with IGMP Snooping & Querier (Topology D)
uci set network.br_audio='device'
uci set network.br_audio.name='br-audio'
uci set network.br_audio.type='bridge'
uci set network.br_audio.igmp_snooping='1'
uci set network.br_audio.multicast_querier='1'
uci set network.olms_audio='interface'
uci set network.olms_audio.device='br-audio'
uci set network.olms_audio.proto='static'
uci set network.olms_audio.ipaddr='10.10.10.1'
uci set network.olms_audio.netmask='255.255.255.0'

# 3. Firewall allowlist for OLMS Control & AoIP ports (isolated from WAN)
uci add firewall rule
uci set firewall.@rule[-1].name='OLMS-Control-OSC-WS'
uci set firewall.@rule[-1].src='olms_ctrl'
uci set firewall.@rule[-1].proto='tcp udp'
uci set firewall.@rule[-1].dest_port='5353 8080 8090 8091 8443'
uci set firewall.@rule[-1].target='ACCEPT'

uci add firewall rule
uci set firewall.@rule[-1].name='OLMS-AoIP-PTP-SAP-RTP-NetJACK2'
uci set firewall.@rule[-1].src='olms_audio'
uci set firewall.@rule[-1].proto='udp'
uci set firewall.@rule[-1].dest_port='319 320 5004 5353 9875 19000'
uci set firewall.@rule[-1].target='ACCEPT'

# Commit & reload (run manually after reviewing device/bridge mappings)
# uci commit network && uci commit dhcp && uci commit firewall && reload_config
EOF_OWRT
}

print_switch() {
    local m="$1"
    if [[ "${m}" == "all" || "${m}" == "netgear-gs108e" ]]; then
        cat <<'EOF_GS108E'

[Switch Card: Netgear GS108Ev3 / GS108Ev4]
  - Switching > Ports > Port Config : Flow Control = Disable (all audio ports)
  - Switching > Green Ethernet / EEE: Energy Efficient Ethernet = Disable
  - Switching > Multicast > IGMP    : IGMP Snooping = Enable; Block Unknown Multicast = Enable
                                      (NOTE: GS108E lacks built-in IGMP Querier! Elect a Querier
                                      on the subnet/router or use M4250/MikroTik for AES67.)
  - QoS > QoS Mode                  : 802.1p / DSCP Based (prioritize PTP EF/46, RTP AF41/34)
  - VLAN > 802.1Q > Advanced        : VLAN 10 = Audio (untagged on PCs), VLAN 20 = Control/Wi-Fi
EOF_GS108E
    fi
    if [[ "${m}" == "all" || "${m}" == "netgear-m4250" ]]; then
        cat <<'EOF_M4250'

[Switch Card: Netgear AV Line M4250]
  - AV UI > Profiles                : Assign "Audio Dante" or "Audio AES67" profile to VLAN 10
  - Profile auto-sets               : IGMPv2 Snooping ON, IGMP Querier ON, Fast Leave ON,
                                      EEE OFF, Flow Control OFF, DSCP EF(46)/AF41(34) queues
  - Control / Wi-Fi AP port         : Assign "Data" profile on separate VLAN 20 (never mix w/ VLAN 10)
  - Save running-config to startup  : Mandatory before power-cycling stage rack
EOF_M4250
    fi
    if [[ "${m}" == "all" || "${m}" == "tplink-sg108e" ]]; then
        cat <<'EOF_SG108E'

[Switch Card: TP-Link TL-SG108E]
  - Switching > Port Setting        : Flow Control = Disable (all audio ports)
  - Switching > Loop Prevention     : Disable on direct AoIP trunks if causing port flaps
  - Switching > IGMP Snooping       : IGMP Snooping = Enable
                                      (NOTE: TL-SG108E has NO IGMP Querier; keep an external
                                      Querier running or multicast drops after ~260 s.)
  - QoS > Basic > QoS Mode          : DSCP Based (EF/46 highest queue, AF41/34 second queue)
  - System > LED / Green            : Disable EEE/Green Ethernet if exposed by hardware revision
  - VLAN > 802.1Q VLAN              : VLAN 10 = Audio, VLAN 20 = Control/Wi-Fi
EOF_SG108E
    fi
    if [[ "${m}" == "all" || "${m}" == "mikrotik" ]]; then
        cat <<'EOF_MT'

[Switch Card: MikroTik RouterOS / SwOS (CRS / RB Series)]
  - Bridge > Settings / VLANs       : /interface bridge set [find name=br-audio] igmp-snooping=yes \
                                        multicast-querier=yes vlan-filtering=yes
  - Ethernet EEE / Flow Control     : /interface ethernet set [find] tx-flow-control=off rx-flow-control=off
                                      (Disable EEE in switch port settings if chip exposes lpi/eee)
  - QoS / Mangle (DSCP queues)      : Prioritize DSCP 46 (EF, PTP 319/320) & DSCP 34 (AF41, RTP 5004)
  - Edge AP Isolation               : Put Wi-Fi AP on separate VLAN 20 bridge (multicast-flood=no)
  - Fast Leave                      : Enable fast-leave on edge audio ports only
EOF_MT
    fi
    case "${m}" in
        all|netgear-gs108e|netgear-m4250|tplink-sg108e|mikrotik) ;;
        *) echo "[OLMS ERROR] Unknown switch model '${m}'" >&2; usage; exit 1 ;;
    esac
}

(( SHOW_CHECKLIST )) && print_checklist
(( SHOW_OPENWRT )) && { echo ""; print_openwrt; }
[[ -n "${SWITCH_MODEL}" ]] && { echo ""; print_switch "${SWITCH_MODEL}"; }
exit 0

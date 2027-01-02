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

# Pin USB, native pro PCIe audio, FireWire OHCI, and (when AoIP active) Audio NIC
# IRQs to the dedicated IRQ core (Core 1 on >=3c).
# NOTE: PCIe & FireWire OHCI IRQ pinning is NOT lab-certified on physical hardware yet
# (verified via isolated /tmp/ simulations only; validate on real interfaces before X-OLMS).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

PROC_ROOT="${OLMS_PROC_ROOT:-/proc}"
SYS_ROOT="${OLMS_SYS_ROOT:-/sys}"
AUDIO_DETECT="${SCRIPT_DIR}/audio-detect.py"
IS_REAL_PROC=0
[[ "${PROC_ROOT}" == "/proc" ]] && IS_REAL_PROC=1

if (( IS_REAL_PROC )); then
    olms_update_status phase=02 ready=false message="Pinning audio/controller IRQs..."
    # Stop irqbalance if present so it does not undo manual affinity
    if systemctl is-active --quiet irqbalance.service 2>/dev/null; then
        systemctl stop irqbalance.service || log_warn "Could not stop irqbalance.service"
    fi
fi

get_cpu_topology
IRQ_MASK="$(cpu_to_hex_mask "${OLMS_IRQ_CPU}")"
PINNED=0
USB_PINNED=0
PCIE_PINNED=0
FW_PINNED=0
NIC_PINNED=0

pin_rt_irq_threads() {
    local irq_num="$1"
    local label="$2"
    (( IS_REAL_PROC )) || return 0
    if command -v taskset >/dev/null 2>&1 && command -v pgrep >/dev/null 2>&1; then
        local pat="irq/${irq_num}-"
        [[ -n "${label}" ]] && pat="irq/${irq_num}-${label}"
        local ktid
        while IFS= read -r ktid; do
            [[ "${ktid}" =~ ^[0-9]+$ ]] || continue
            if taskset -pc "${OLMS_IRQ_CPU}" "${ktid}" >/dev/null 2>&1; then
                log_info "Pinned RT IRQ thread PID ${ktid} (${pat}) -> Core ${OLMS_IRQ_CPU}"
            fi
        done < <(pgrep -f "${pat}" 2>/dev/null || true)
    fi
}

pin_irq_number() {
    local irq_num="$1"
    local label="$2"
    local aff_file="${PROC_ROOT}/irq/${irq_num}/smp_affinity"
    [[ "${irq_num}" =~ ^[0-9]+$ ]] || return 1
    if [[ -w "${aff_file}" ]]; then
        if echo "${IRQ_MASK}" > "${aff_file}" 2>/dev/null; then
            PINNED=$((PINNED + 1))
            log_info "Pinned ${label} IRQ ${irq_num} -> Core ${OLMS_IRQ_CPU} (mask 0x${IRQ_MASK})"
            pin_rt_irq_threads "${irq_num}" ""
            return 0
        else
            log_warn "${label} IRQ ${irq_num} rejected smp_affinity write (non-fatal)."
        fi
    fi
    return 1
}

# 1. USB host controllers & USB audio (Phase 1-2 baseline)
while IFS= read -r line; do
    irq_num="$(echo "${line}" | awk -F: '{gsub(/ /, "", $1); print $1}')"
    [[ "${irq_num}" =~ ^[0-9]+$ ]] || continue
    if pin_irq_number "${irq_num}" "USB"; then
        USB_PINNED=$((USB_PINNED + 1))
    fi
done < <(grep -iE 'xhci_hcd|ehci_hcd|ohci_hcd|uhci_hcd|snd_usb' "${PROC_ROOT}/interrupts" 2>/dev/null || true)

# 2. P3-01 Step 5A: Pro PCIe audio & FireWire OHCI IRQs (excludes snd_hda_intel)
#    NOT lab-certified on physical PCIe/FireWire hardware yet.
if [[ -f "${AUDIO_DETECT}" ]] && command -v python3 >/dev/null 2>&1; then
    while IFS=' ' read -r irq_bus irq_num irq_src; do
        [[ "${irq_num}" =~ ^[0-9]+$ ]] || continue
        case "${irq_bus}" in
            pcie)
                if pin_irq_number "${irq_num}" "PCIe(${irq_src})"; then
                    PCIE_PINNED=$((PCIE_PINNED + 1))
                fi
                ;;
            firewire)
                if pin_irq_number "${irq_num}" "FireWire(${irq_src})"; then
                    FW_PINNED=$((FW_PINNED + 1))
                fi
                ;;
        esac
    done < <(OLMS_PROC_ROOT="${PROC_ROOT}" OLMS_SYS_ROOT="${SYS_ROOT}" python3 "${AUDIO_DETECT}" irq-targets 2>/dev/null || true)
fi

# 3. P3-01: Pin Ethernet Audio NIC IRQ(s) to Core 1 ONLY when AoIP is active.
#    Leaves Phase 1-2 USB-only rigs completely untouched.
if (( IS_REAL_PROC )); then
    olms_load_network_conf
fi
AOIP_ACTIVE_EFF="${OLMS_AOIP_ACTIVE:-${OLMS_NET_AOIP_ACTIVE:-0}}"
RACK_IO_CONF="${OLMS_RACK_IO_CONF:-/etc/olms/rack-io.json}"
HYBRID_DUAL_IRQ=0
if [[ -f "${RACK_IO_CONF}" ]] && command -v python3 >/dev/null 2>&1; then
    RACK_IO_MODE="$(python3 -c "import json,sys; print(json.load(open(sys.argv[1])).get('host_io_mode',''))" "${RACK_IO_CONF}" 2>/dev/null || true)"
    if [[ "${RACK_IO_MODE}" == "hybrid_aoip_primary" || "${RACK_IO_MODE}" == "hybrid_local_primary" ]]; then
        AOIP_ACTIVE_EFF="1"
        HYBRID_DUAL_IRQ=1
    fi
fi
if [[ "${AOIP_ACTIVE_EFF}" == "1" ]]; then
    AUDIO_NIC="${OLMS_NET_AUDIO_NIC:-}"
    if [[ -z "${AUDIO_NIC}" && -n "${OLMS_NET_AUDIO_MAC:-}" ]] && (( IS_REAL_PROC )); then
        AUDIO_NIC="$(olms_resolve_nic_by_mac "${OLMS_NET_AUDIO_MAC}" || true)"
    fi
    if [[ -n "${AUDIO_NIC}" && -d "${SYS_ROOT}/class/net/${AUDIO_NIC}" ]]; then
        while IFS= read -r line; do
            irq_num="$(echo "${line}" | awk -F: '{gsub(/ /, "", $1); print $1}')"
            [[ "${irq_num}" =~ ^[0-9]+$ ]] || continue
            if pin_irq_number "${irq_num}" "Audio NIC (${AUDIO_NIC})"; then
                NIC_PINNED=$((NIC_PINNED + 1))
            fi
        done < <(grep -E "(^|[[:space:]_-])${AUDIO_NIC}([[:space:]-]|$)" "${PROC_ROOT}/interrupts" 2>/dev/null || true)
    else
        log_warn "AoIP active but Audio NIC '${AUDIO_NIC:-<unset>}' not found; skipping NIC IRQ pinning."
    fi
fi

log_info "IRQ pinning complete (USB=${USB_PINNED}, PCIe=${PCIE_PINNED}, FW=${FW_PINNED}, NIC=${NIC_PINNED}, dual_irq=${HYBRID_DUAL_IRQ}, total=${PINNED} lines pinned to Core ${OLMS_IRQ_CPU})."

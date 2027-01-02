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

# Pin USB host controller and audio IRQs to the dedicated IRQ core (Core 1 on >=3c).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

olms_update_status phase=02 ready=false message="Pinning USB/audio IRQs..."

# Stop irqbalance if present so it does not undo manual affinity
if systemctl is-active --quiet irqbalance.service 2>/dev/null; then
    systemctl stop irqbalance.service || log_warn "Could not stop irqbalance.service"
fi

get_cpu_topology
IRQ_MASK="$(cpu_to_hex_mask "${OLMS_IRQ_CPU}")"
PINNED=0

while IFS= read -r line; do
    irq_num="$(echo "${line}" | awk -F: '{gsub(/ /, "", $1); print $1}')"
    [[ "${irq_num}" =~ ^[0-9]+$ ]] || continue
    aff_file="/proc/irq/${irq_num}/smp_affinity"
    if [[ -w "${aff_file}" ]]; then
        if echo "${IRQ_MASK}" > "${aff_file}" 2>/dev/null; then
            PINNED=$((PINNED + 1))
            log_info "Pinned IRQ ${irq_num} -> Core ${OLMS_IRQ_CPU} (mask 0x${IRQ_MASK})"
        else
            log_warn "IRQ ${irq_num} rejected smp_affinity write (non-fatal)."
        fi
    fi
done < <(grep -iE 'xhci_hcd|ehci_hcd|ohci_hcd|uhci_hcd|snd_usb' /proc/interrupts || true)

USB_PINNED="${PINNED}"
NIC_PINNED=0

# P3-01: Pin Ethernet Audio NIC IRQ(s) to Core 1 ONLY when AoIP is active.
# Leaves Phase 1-2 USB-only rigs completely untouched.
olms_load_network_conf
AOIP_ACTIVE_EFF="${OLMS_AOIP_ACTIVE:-${OLMS_NET_AOIP_ACTIVE:-0}}"
if [[ "${AOIP_ACTIVE_EFF}" == "1" ]]; then
    AUDIO_NIC="${OLMS_NET_AUDIO_NIC:-}"
    if [[ -z "${AUDIO_NIC}" && -n "${OLMS_NET_AUDIO_MAC:-}" ]]; then
        AUDIO_NIC="$(olms_resolve_nic_by_mac "${OLMS_NET_AUDIO_MAC}" || true)"
    fi
    if [[ -n "${AUDIO_NIC}" && -d "/sys/class/net/${AUDIO_NIC}" ]]; then
        while IFS= read -r line; do
            irq_num="$(echo "${line}" | awk -F: '{gsub(/ /, "", $1); print $1}')"
            [[ "${irq_num}" =~ ^[0-9]+$ ]] || continue
            aff_file="/proc/irq/${irq_num}/smp_affinity"
            if [[ -w "${aff_file}" ]]; then
                if echo "${IRQ_MASK}" > "${aff_file}" 2>/dev/null; then
                    NIC_PINNED=$((NIC_PINNED + 1))
                    PINNED=$((PINNED + 1))
                    log_info "Pinned Audio NIC (${AUDIO_NIC}) IRQ ${irq_num} -> Core ${OLMS_IRQ_CPU} (mask 0x${IRQ_MASK})"
                else
                    log_warn "Audio NIC (${AUDIO_NIC}) IRQ ${irq_num} rejected smp_affinity write (non-fatal)."
                fi
            fi
            # Also pin PREEMPT_RT threaded IRQ kernel thread(s) when present
            if command -v taskset >/dev/null 2>&1 && command -v pgrep >/dev/null 2>&1; then
                while IFS= read -r ktid; do
                    [[ "${ktid}" =~ ^[0-9]+$ ]] || continue
                    if taskset -pc "${OLMS_IRQ_CPU}" "${ktid}" >/dev/null 2>&1; then
                        log_info "Pinned RT IRQ thread PID ${ktid} (irq/${irq_num}-${AUDIO_NIC}) -> Core ${OLMS_IRQ_CPU}"
                    fi
                done < <(pgrep -f "irq/${irq_num}-${AUDIO_NIC}" 2>/dev/null || true)
            fi
        done < <(grep -E "(^|[[:space:]_-])${AUDIO_NIC}([[:space:]-]|$)" /proc/interrupts || true)
    else
        log_warn "AoIP active but Audio NIC '${AUDIO_NIC:-<unset>}' not found; skipping NIC IRQ pinning."
    fi
fi

log_info "IRQ pinning complete (USB=${USB_PINNED}, NIC=${NIC_PINNED}, total=${PINNED} lines pinned to Core ${OLMS_IRQ_CPU})."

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

log_info "IRQ pinning complete (${PINNED} IRQ lines pinned to Core ${OLMS_IRQ_CPU})."

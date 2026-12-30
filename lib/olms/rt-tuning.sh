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

# Real-time OS tuning oneshot (runs as root before audio engine starts).
# Runtime-only tuning: never modifies /etc/default/grub on DIY installs.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

olms_update_status phase=01 ready=false message="Applying real-time CPU and kernel tuning..."

# 1. sysctl RT parameters
if [[ -f /etc/sysctl.d/99-olms-rt.conf ]]; then
    sysctl -p /etc/sysctl.d/99-olms-rt.conf >/dev/null || log_warn "Some sysctl keys failed to apply."
fi

# 2. CPU frequency governor -> performance
for gov in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    [[ -w "${gov}" ]] || continue
    echo performance > "${gov}" 2>/dev/null || log_warn "Cannot set performance governor on ${gov}"
done

# 3. Disable CPU Turbo Boost for deterministic RT latency
# NOTE: intel_pstate/no_turbo = 1 DISABLES Turbo Boost (0 enables it!).
if [[ -w /sys/devices/system/cpu/intel_pstate/no_turbo ]]; then
    echo 1 > /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null || log_warn "Cannot write intel_pstate/no_turbo"
    log_info "Intel Turbo Boost disabled (no_turbo=1)."
elif [[ -w /sys/devices/system/cpu/cpufreq/boost ]]; then
    echo 0 > /sys/devices/system/cpu/cpufreq/boost 2>/dev/null || log_warn "Cannot write cpufreq/boost"
    log_info "AMD CPU boost disabled (boost=0)."
fi

# 4. Dynamic cgroup v2 CPU shielding drop-ins
if [[ -x "${OLMS_SHIELD_BIN}" ]]; then
    "${OLMS_SHIELD_BIN}" apply
else
    log_warn "CPU shield helper not found at ${OLMS_SHIELD_BIN}"
fi

log_info "RT tuning complete."

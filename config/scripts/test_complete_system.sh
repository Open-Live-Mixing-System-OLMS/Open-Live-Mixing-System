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

# Comprehensive OLMS Core v2.0 system & RT readiness verification.

set -euo pipefail

PASS=0
FAIL=0
WARN=0

check_pass() { echo "[PASS] $*"; PASS=$((PASS + 1)); }
check_fail() { echo "[FAIL] $*"; FAIL=$((FAIL + 1)); }
check_warn() { echo "[WARN] $*"; WARN=$((WARN + 1)); }

echo "=== OLMS Core v2.0 System Verification ==="

# 1. System user & groups
if id olms >/dev/null 2>&1; then
    check_pass "System user 'olms' exists ($(id olms))."
else
    check_fail "System user 'olms' missing (run sudo ./setup-env.sh)."
fi

for g in audio realtime; do
    if id -Gn 2>/dev/null | tr ' ' '\n' | grep -qx "${g}"; then
        check_pass "Current user '$(id -un)' is in group '${g}'."
    else
        check_warn "Current user '$(id -un)' is not in group '${g}' (re-login after setup)."
    fi
done

# 2. PAM RT limits
RT_PRIO="$(ulimit -r 2>/dev/null || echo 0)"
MEM_LOCK="$(ulimit -l 2>/dev/null || echo 0)"
[[ "${RT_PRIO}" == "99" ]] && check_pass "ulimit -r = 99" || check_fail "ulimit -r = ${RT_PRIO} (expected 99)"
[[ "${MEM_LOCK}" == "unlimited" ]] && check_pass "ulimit -l = unlimited" || check_fail "ulimit -l = ${MEM_LOCK} (expected unlimited)"

# 3. Active engine configuration & binaries
OLMS_ENGINE="native"
if [[ -r /etc/olms/engine.conf ]]; then
    check_pass "Engine config present: /etc/olms/engine.conf"
    OLMS_ENGINE="$(source /etc/olms/engine.conf && echo "${OLMS_ENGINE:-native}")"
else
    check_fail "Missing /etc/olms/engine.conf"
fi
check_pass "Active OLMS_ENGINE=${OLMS_ENGINE}"

for ef in /etc/systemd/system/olms-engine.service /etc/systemd/system/olms-engine.slice /usr/lib/olms/engine-check.sh /usr/lib/olms/engine-start.sh; do
    [[ -r "${ef}" ]] && check_pass "Native engine file installed: ${ef}" || check_fail "Missing native engine file: ${ef}"
done

for eb in /usr/lib/olms/olms-engine /usr/lib/olms/olms-plugin-sandbox; do
    if [[ -x "${eb}" ]]; then
        check_pass "Native engine binary present: ${eb}"
    elif [[ "${OLMS_ENGINE}" == "native" ]]; then
        check_fail "Native engine binary missing (active engine=native): ${eb}"
    else
        check_warn "Native engine binary not installed: ${eb}"
    fi
done

HARDOUR="$(compgen -G "/usr/lib/ardour9/hardour-*" 2>/dev/null | sort -V | tail -n 1 || true)"
if [[ -n "${HARDOUR}" && -x "${HARDOUR}" ]]; then
    check_pass "Legacy Ardour 9 fallback binary: ${HARDOUR}"
elif [[ "${OLMS_ENGINE}" == "ardour" ]]; then
    check_fail "No executable /usr/lib/ardour9/hardour-* found (active engine=ardour)."
else
    check_warn "Legacy Ardour 9 fallback binary not installed."
fi

# 4. CPU governor & Turbo Boost
if [[ -f /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor ]]; then
    GOV="$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor)"
    [[ "${GOV}" == "performance" ]] && check_pass "CPU governor = performance" || check_warn "CPU governor = ${GOV} (set to performance when olms-rt-tuning runs)"
fi

if [[ -f /sys/devices/system/cpu/intel_pstate/no_turbo ]]; then
    NT="$(cat /sys/devices/system/cpu/intel_pstate/no_turbo)"
    [[ "${NT}" == "1" ]] && check_pass "intel_pstate/no_turbo = 1 (Turbo disabled)" || check_warn "intel_pstate/no_turbo = ${NT} (expected 1 when olms-rt-tuning is active)"
fi

# 5. Active systemd services (warn if idle)
ENG_UNIT="olms-engine.service"
[[ "${OLMS_ENGINE}" == "ardour" ]] && ENG_UNIT="olms-ardour.service"
for u in olms-rt-tuning.service olms-dma-latency.service olms-irq-pinning.service olms-health-guard.service "${ENG_UNIT}"; do
    if systemctl is-active --quiet "${u}" 2>/dev/null; then
        check_pass "Unit active: ${u}"
    else
        check_warn "Unit not active: ${u} (start with 'olms prod')"
    fi
done

# 6. Dynamic cgroup v2 CPU shielding drop-ins
for s in system.slice user.slice olms-audio.slice olms-engine.slice; do
    dropin="/run/systemd/system/${s}.d/10-olms-cpus.conf"
    if [[ -f "${dropin}" ]]; then
        check_pass "CPU shield drop-in present: ${dropin} ($(grep AllowedCPUs "${dropin}"))"
    else
        check_warn "CPU shield drop-in not active: ${dropin}"
    fi
done

# 7. USB IRQ pinning check
TOTAL_CPUS="$(nproc --all)"
if (( TOTAL_CPUS >= 3 )); then
    EXPECTED_IRQ_CPU=1
else
    EXPECTED_IRQ_CPU=0
fi
EXPECTED_MASK="$(python3 -c "print(f'{1 << ${EXPECTED_IRQ_CPU}:x}')")"
USB_IRQS="$(grep -iE 'xhci_hcd|ehci_hcd|snd_usb' /proc/interrupts 2>/dev/null | awk -F: '{gsub(/ /,"",$1); print $1}' || true)"
for irq in ${USB_IRQS}; do
    if [[ -r "/proc/irq/${irq}/smp_affinity" ]]; then
        cur="$(tr -d ' \n' < "/proc/irq/${irq}/smp_affinity")"
        if [[ "${cur,,}" =~ (^|0+)${EXPECTED_MASK,,}$ ]]; then
            check_pass "USB IRQ ${irq} pinned to Core ${EXPECTED_IRQ_CPU} (mask ${cur})."
        else
            check_warn "USB IRQ ${irq} affinity is ${cur} (expected Core ${EXPECTED_IRQ_CPU} mask ${EXPECTED_MASK})."
        fi
    fi
done

# 8. Cross-user JACK connectivity (non-root audio group)
if JACK_DEFAULT_SERVER=olms JACK_PROMISCUOUS_SERVER=audio JACK_NO_START_SERVER=1 jack_wait -s olms -c -t 1 2>/dev/null | grep -qx "running"; then
    if JACK_DEFAULT_SERVER=olms JACK_PROMISCUOUS_SERVER=audio JACK_NO_START_SERVER=1 jack_lsp >/dev/null 2>&1; then
        check_pass "Cross-user JACK_PROMISCUOUS_SERVER=audio connectivity verified."
    else
        check_fail "JACK server running but jack_lsp failed for $(id -un)."
    fi
else
    check_warn "JACK server 'olms' not currently running."
fi

# 8b. Headless Web UI (Open Stage Control) runtime & assets
if command -v node >/dev/null 2>&1; then
    check_pass "Node.js runtime present: $(node --version)"
else
    check_fail "Node.js runtime missing."
fi

if command -v open-stage-control >/dev/null 2>&1; then
    check_pass "Open Stage Control binary present: $(command -v open-stage-control)"
else
    check_fail "open-stage-control binary missing (install open-stage-control-node)."
fi

for wf in /usr/share/olms/webui/olms-diag.json /usr/share/olms/webui/custom-module.js /usr/lib/olms/webui-start.sh /usr/lib/olms/webui-bind-guard.cjs /etc/systemd/system/olms-webui.service; do
    if [[ -r "${wf}" ]]; then
        check_pass "Web UI file installed: ${wf}"
    else
        check_fail "Web UI file missing: ${wf}"
    fi
done

if systemctl is-active --quiet olms-webui.service 2>/dev/null; then
    w_slice="$(systemctl show -p Slice --value olms-webui.service 2>/dev/null || true)"
    w_cpus="$(systemctl show -p AllowedCPUs --value olms-webui.service 2>/dev/null || true)"
    check_pass "olms-webui.service active (Slice=${w_slice}, AllowedCPUs=${w_cpus})"
else
    check_warn "olms-webui.service not active (starts with olms prod/local/test/virtual/idle)."
fi

# 8c. P2-06 Core 0 Stereo Media Player & Multitrack control plane
for pf in /usr/lib/olms/player-start.sh /usr/lib/olms/player-bridge.cjs /etc/systemd/system/olms-player.service /etc/olms/player.conf; do
    if [[ -r "${pf}" ]]; then
        check_pass "Media Player file installed: ${pf}"
    else
        check_fail "Media Player file missing: ${pf}"
    fi
done
if [[ -x /usr/lib/olms/olms-player ]]; then
    check_pass "olms-player binary installed: /usr/lib/olms/olms-player"
else
    check_fail "olms-player binary missing: /usr/lib/olms/olms-player"
fi
if systemctl is-active --quiet olms-player.service 2>/dev/null; then
    p_slice="$(systemctl show -p Slice --value olms-player.service 2>/dev/null || true)"
    p_cpus="$(systemctl show -p AllowedCPUs --value olms-player.service 2>/dev/null || true)"
    check_pass "olms-player.service active (Slice=${p_slice}, AllowedCPUs=${p_cpus})"
    if curl -fsS http://127.0.0.1:8082/player/healthz >/dev/null 2>&1; then
        check_pass "Stereo Media Player /player/healthz responding on :8082"
    else
        check_fail "Stereo Media Player /player/healthz unreachable on :8082"
    fi
    if JACK_DEFAULT_SERVER=olms JACK_PROMISCUOUS_SERVER=audio JACK_NO_START_SERVER=1 jack_lsp -c olms-player-out:out_a_L 2>/dev/null | grep -q 'olms-engine:media_a_in_L'; then
        check_pass "JACK patch olms-player-out:out_a_L -> olms-engine:media_a_in_L verified"
    else
        check_fail "JACK patch olms-player-out -> olms-engine:media_a_in_L missing"
    fi
else
    check_warn "olms-player.service not active (starts with olms prod/local)."
fi
if systemctl is-active --quiet olms-control-hub.service 2>/dev/null; then
    if curl -fsS http://127.0.0.1:8090/health >/dev/null 2>&1; then
        check_pass "olms-control-hub /health responding on :8090"
    else
        check_fail "olms-control-hub /health unreachable on :8090"
    fi
fi

# 9. Legacy leftovers removed
for leftover in /etc/security/limits.d/audio.conf /etc/systemd/system/jack.service /etc/systemd/system/olms-runtime-permissions.service /etc/profile.d/olms-x11.sh; do
    if [[ -e "${leftover}" || -L "${leftover}" ]]; then
        check_fail "Legacy leftover still present: ${leftover}"
    else
        check_pass "Legacy leftover absent: ${leftover}"
    fi
done

echo ""
echo "=== Summary: PASS=${PASS} WARN=${WARN} FAIL=${FAIL} ==="
(( FAIL == 0 ))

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

# Dynamic cgroup v2 CPU shielding helper for OLMS.
# Writes runtime systemd drop-ins under /run/systemd/system/ without editing GRUB.

set -euo pipefail

RUNTIME_DIR="/run/systemd/system"
SLICES=("system.slice" "user.slice" "olms-audio.slice" "olms-engine.slice")

compute_topology() {
    local total
    total="$(nproc --all)"
    if (( total >= 4 )); then
        SYSTEM_CPUS="0"
        IRQ_CPU="1"
        AUDIO_CPUS="2-$((total - 1))"
        ENGINE_CPUS="0,2-$((total - 1))"
    elif (( total == 3 )); then
        SYSTEM_CPUS="0"
        IRQ_CPU="1"
        AUDIO_CPUS="2"
        ENGINE_CPUS="0,2"
    elif (( total == 2 )); then
        SYSTEM_CPUS="0"
        IRQ_CPU="0"
        AUDIO_CPUS="1"
        ENGINE_CPUS="0,1"
    else
        SYSTEM_CPUS="0"
        IRQ_CPU="0"
        AUDIO_CPUS="0"
        ENGINE_CPUS="0"
    fi
}

release_shield() {
    local s
    for s in "${SLICES[@]}"; do
        rm -f "${RUNTIME_DIR}/${s}.d/10-olms-cpus.conf"
    done
    if command -v systemctl >/dev/null 2>&1; then
        systemctl daemon-reload
    fi
    echo "[OLMS] CPU shield drop-ins released."
}

apply_shield() {
    compute_topology
    local s

    for s in "${SLICES[@]}"; do
        mkdir -p "${RUNTIME_DIR}/${s}.d"
    done

    cat > "${RUNTIME_DIR}/system.slice.d/10-olms-cpus.conf" <<EOF
[Slice]
AllowedCPUs=${SYSTEM_CPUS}
EOF

    cat > "${RUNTIME_DIR}/user.slice.d/10-olms-cpus.conf" <<EOF
[Slice]
AllowedCPUs=${SYSTEM_CPUS}
EOF

    cat > "${RUNTIME_DIR}/olms-audio.slice.d/10-olms-cpus.conf" <<EOF
[Slice]
AllowedCPUs=${AUDIO_CPUS}
EOF

    cat > "${RUNTIME_DIR}/olms-engine.slice.d/10-olms-cpus.conf" <<EOF
[Slice]
AllowedCPUs=${ENGINE_CPUS}
EOF

    if command -v systemctl >/dev/null 2>&1; then
        systemctl daemon-reload
    fi
    echo "[OLMS] CPU shield applied: system/user=${SYSTEM_CPUS}, irq=${IRQ_CPU}, audio=${AUDIO_CPUS}, engine=${ENGINE_CPUS}"
}

release_user_shield() {
    rm -f "${RUNTIME_DIR}/user.slice.d/10-olms-cpus.conf"
    if command -v systemctl >/dev/null 2>&1; then
        systemctl daemon-reload
    fi
    echo "[OLMS] user.slice CPU shield released (system/audio/engine shields unchanged)."
}

case "${1:-apply}" in
    --release|release)
        release_shield
        ;;
    --release-user|release-user)
        release_user_shield
        ;;
    --print|print)
        compute_topology
        printf 'SYSTEM_CPUS=%s\nIRQ_CPU=%s\nAUDIO_CPUS=%s\nENGINE_CPUS=%s\n' "${SYSTEM_CPUS}" "${IRQ_CPU}" "${AUDIO_CPUS}" "${ENGINE_CPUS}"
        ;;
    apply|--apply|"")
        apply_shield
        ;;
    *)
        echo "Usage: $(basename "$0") [apply|--release|--release-user|--print]" >&2
        exit 1
        ;;
esac

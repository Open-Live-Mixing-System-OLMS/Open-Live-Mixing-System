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

set -euo pipefail

DURATION="${1:-60}"
REC_PATH="${2:-/mnt/olms-rec/olms-gate1-bench.rf64}"
BIN="${OLMS_ENGINE_BIN:-/tmp/olms-engine-build-release/olms-engine}"

if [[ ! -x "$BIN" ]]; then
    echo "ERROR: olms-engine binary not found at $BIN" >&2
    exit 1
fi

ARDOUR_WAS_ACTIVE=0
if systemctl is-active --quiet olms-ardour.service; then
    ARDOUR_WAS_ACTIVE=1
fi

cleanup() {
    echo "--- Cleanup: restoring default services ---"
    rm -f "$REC_PATH"
    if [[ "$ARDOUR_WAS_ACTIVE" -eq 1 ]]; then
        systemctl start olms-ardour.service || true
    fi
}
trap cleanup EXIT

if [[ "$ARDOUR_WAS_ACTIVE" -eq 1 ]]; then
    echo "--- Stopping olms-ardour.service for isolated Gate 1 benchmark ---"
    systemctl stop olms-ardour.service
    sleep 1
fi

if ! systemctl is-active --quiet olms-jack@alsa.service; then
    echo "ERROR: olms-jack@alsa.service is not active" >&2
    exit 1
fi

mkdir -p "$(dirname "$REC_PATH")"

run_isolated() {
    # --slice=olmsbench.slice places the transient unit directly under root -.slice
    # (EffectiveCPUs=0-3), bypassing system.slice's AllowedCPUs=0 restriction.
    # AllowedCPUs=0,2-3 allows main/libjack/rf64-io on Core 0 and RT threads on Core 2-3,
    # while keeping Core 1 100% shielded for USB audio IRQs.
    systemd-run --wait --pipe \
        --slice=olmsbench.slice \
        -p AllowedCPUs=0,2-3 \
        -p LimitRTPRIO=99 \
        -p LimitMEMLOCK=infinity \
        -p LimitNICE=-20 \
        --setenv=JACK_PROMISCUOUS_SERVER=audio \
        --setenv=JACK_DEFAULT_SERVER=olms \
        "$@"
}

if [[ "$DURATION" -lt 300 ]]; then
    echo "=== PHASE A (10s): single-thread on Core 2 (no RF64) ==="
    run_isolated "$BIN" --jack --single-thread --duration 10

    echo "=== PHASE B (10s): dual-core on Core 2-3 (no RF64) ==="
    run_isolated "$BIN" --jack --dual-core --duration 10
fi

echo "=== PHASE C (${DURATION}s): dual-core on Core 2-3 + RF64 on disk ($REC_PATH) ==="
run_isolated perf stat -e context-switches,page-faults,minor-faults,major-faults \
    "$BIN" --jack --dual-core --duration "$DURATION" --record "$REC_PATH"

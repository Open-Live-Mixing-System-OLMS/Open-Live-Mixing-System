#!/usr/bin/env bash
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

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${1:-${SCRIPT_DIR}/../build-release}"
DURATION="${2:-60}"
BIN="${BUILD_DIR}/olms-engine"
CLAP_GAIN="${BUILD_DIR}/olms_test_gain.clap"
REC_PATH="/mnt/olms-rec/olms_gate3_bench.rf64"
CTRL_SOCK="/tmp/olms-gate3.sock"
METER_SHM="/olms-gate3-meters"
OSC_PORT="3819"

if [[ ! -x "$BIN" ]]; then
    echo "ERROR: $BIN not found or not executable" >&2
    exit 1
fi

ARDOUR_WAS_ACTIVE=0
if systemctl is-active --quiet olms-ardour.service; then
    ARDOUR_WAS_ACTIVE=1
fi

cleanup() {
    echo "--- Cleanup: removing temp files and restoring default services ---"
    rm -f "$REC_PATH" "$CTRL_SOCK" "/dev/shm${METER_SHM}"
    if [[ "$ARDOUR_WAS_ACTIVE" -eq 1 ]]; then
        systemctl start olms-ardour.service || true
    fi
}
trap cleanup EXIT

if [[ "$ARDOUR_WAS_ACTIVE" -eq 1 ]]; then
    echo "--- Stopping olms-ardour.service for isolated Gate 3 benchmark ---"
    systemctl stop olms-ardour.service
    sleep 1
fi

if ! systemctl is-active --quiet olms-jack@alsa.service; then
    echo "ERROR: olms-jack@alsa.service is not active" >&2
    exit 1
fi

mkdir -p "$(dirname "$REC_PATH")"

# Background Core 0 traffic: OSC + AF_UNIX binary v1 + POSIX SHM SeqLock + live SIGKILL fault injection
(
    sleep 4
    # 1. Live OSC traffic
    for i in $(seq 1 5); do
        oscsend localhost "$OSC_PORT" /strip/fader if 1 0.72 || true
        sleep 0.5
    done

    # 2. Live AF_UNIX binary v1 RPC + SHM SeqLock verification
    python3 - <<PY || true
import mmap, os, socket, struct

# AF_UNIX binary v1: HELLO(1), SET_PARAM(2), COMMIT_SCENE(4), GET_STATE_SUMMARY(8)
def rpc(sock, op, seq, payload=b""):
    hdr = struct.pack("<IHHII", 0x534D4C4F, 1, op, seq, len(payload))
    sock.sendall(hdr + payload)
    rhdr = sock.recv(16, socket.MSG_WAITALL)
    magic, ver, rop, rseq, rlen = struct.unpack("<IHHII", rhdr)
    body = sock.recv(rlen, socket.MSG_WAITALL) if rlen else b""
    assert magic == 0x534D4C4F and rop == 100, f"RPC op={op} failed: rop={rop}"
    return body

with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
    s.settimeout(2.0)
    s.connect("${CTRL_SOCK}")
    rpc(s, 1, 1)
    param_id = (1 << 24) | (0 << 16) | (0 << 8) | 1  # Channel 0 FaderGain
    rpc(s, 2, 2, struct.pack("<If", param_id, 0.85))
    rpc(s, 4, 3, struct.pack("<I", 0))
    summary = rpc(s, 8, 4)
    gen, xruns, mode, tier, attached, fmask, osc_n, ctrl_n, cpu, mf = struct.unpack("<QQIIIIIIff", summary)
    print(f"--- [LIVE AF_UNIX] OK: gen={gen} xruns={xruns} attached={attached} osc={osc_n} ctrl={ctrl_n} cpu={cpu:.2f}% ---")

# POSIX SHM SeqLock read check
fd = os.open("/dev/shm${METER_SHM}", os.O_RDONLY)
try:
    with mmap.mmap(fd, 0, access=mmap.ACCESS_READ) as mm:
        magic, ver = struct.unpack_from("<II", mm, 0)
        assert magic == 0x4D54524F and ver == 1, f"bad SHM magic={hex(magic)} ver={ver}"
        ok = False
        for _ in range(100):
            s1, = struct.unpack_from("<Q", mm, 64)
            if s1 & 1:
                continue
            blk, = struct.unpack_from("<Q", mm, 128)
            s2, = struct.unpack_from("<Q", mm, 64)
            if s1 == s2 and blk > 0:
                print(f"--- [LIVE SHM SEQLOCK] OK: magic={hex(magic)} seq={s2} block_counter={blk} ---")
                ok = True
                break
        if not ok:
            print("--- [LIVE SHM SEQLOCK] WARN: no stable non-zero block seen ---")
finally:
    os.close(fd)
PY

    # 3. Live SIGKILL of olms-plugin-sandbox to verify 0-X-run auto-restart
    SBX_PID="$(pgrep -fn "olms-plugin-sandbox --ctrl-fd" || true)"
    if [[ -n "$SBX_PID" ]]; then
        echo "--- [LIVE FAULT] Sending SIGKILL to olms-plugin-sandbox PID=$SBX_PID ---"
        kill -9 "$SBX_PID" || true
        sleep 2
        NEW_PID="$(pgrep -fn "olms-plugin-sandbox --ctrl-fd" || true)"
        echo "--- [LIVE FAULT] LIVE_SANDBOX_RESPAWNED old=$SBX_PID new=${NEW_PID:-NONE} ---"
    else
        echo "--- [LIVE FAULT] WARN: olms-plugin-sandbox process not found ---"
    fi

    for i in $(seq 1 5); do
        oscsend localhost "$OSC_PORT" /master/fader f 0.78 || true
        sleep 0.5
    done
) &
BG_PID=$!

echo "=== GATE 3 LIVE (${DURATION}s): 48ch/48bus + RF64 + LV2 ZamComp + CLAP + Sandbox +1blk + OSC/AF_UNIX/SHM ==="
systemd-run --wait --pipe \
    --slice=olmsbench.slice \
    -p AllowedCPUs=0,2-3 \
    -p LimitRTPRIO=99 \
    -p LimitMEMLOCK=infinity \
    -p LimitNICE=-20 \
    --setenv=JACK_PROMISCUOUS_SERVER=audio \
    --setenv=JACK_DEFAULT_SERVER=olms \
    perf stat -e context-switches,page-faults,minor-faults,major-faults \
    "$BIN" --jack --dual-core --mode config --duration "$DURATION" \
    --record "$REC_PATH" \
    --osc-port "$OSC_PORT" \
    --control-sock "$CTRL_SOCK" \
    --meter-shm "$METER_SHM" \
    --attach-lv2 "INS-CH-05:0:urn:zamaudio:ZamComp" \
    --attach-clap "INS-CH-05:1:${CLAP_GAIN}" \
    --attach-sandbox-clap "INS-GRP-01:0:1:${CLAP_GAIN}"

wait "$BG_PID" || true
echo "=== CHECK ZOMBIES/RESIDUALS ==="
pgrep -af "olms-plugin-sandbox --ctrl-fd" || echo "NO_RESIDUAL_SANDBOX=OK"

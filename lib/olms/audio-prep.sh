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

# Audio hardware preparation (runs as root before JACK starts).
# - Cleanly stops user PipeWire/WirePlumber via systemd --machine=<user>@.host
# - Verifies /etc/olms/hardware-profile.json (USB/PCIe/FireWire; dsp-node skips local audio)
#   NOTE: PCIe & FireWire paths are NOT lab-certified yet (no physical lab hardware).
# - Applies converter-nearest ALSA mute + 100% unity gain

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

BACKEND="${1:-alsa}"
WAIT_STOP=0
trap 'WAIT_STOP=1' TERM INT

olms_update_status phase=00 ready=false missing_usb="" missing_audio="" message="Preparing audio hardware..."

# 1. Stop desktop audio daemons cleanly without bare systemctl --user
stop_desktop_audio_daemons() {
    local users=()
    local u
    if command -v loginctl >/dev/null 2>&1; then
        while IFS= read -r u; do
            [[ -n "${u}" && "${u}" != "root" && "${u}" != "olms" ]] && users+=("${u}")
        done < <(loginctl list-sessions --no-legend 2>/dev/null | awk '{print $3}' | sort -u)
    fi
    for u in "${users[@]}"; do
        systemctl --machine="${u}@.host" --user stop \
            pipewire.socket pipewire.service \
            pipewire-pulse.socket pipewire-pulse.service \
            wireplumber.service >/dev/null 2>&1 || true
        log_info "Stopped user audio daemons for session user '${u}' (if running)."
    done
}
stop_desktop_audio_daemons

# Skip USB hardware checks for virtual/dummy/net backends
if [[ "${BACKEND}" != "alsa" ]]; then
    log_info "Backend '${BACKEND}' selected; skipping USB audio check."
    exit 0
fi

# 2. Check /etc/olms/hardware-profile.json role and expected USB devices
read_profile_role() {
    python3 - "${OLMS_HW_PROFILE_FILE}" <<'EOF_PY'
import json, sys
from pathlib import Path
p = Path(sys.argv[1])
if p.is_file():
    try:
        print(json.loads(p.read_text(encoding="utf-8")).get("role", "console"))
        raise SystemExit(0)
    except Exception:
        pass
print("console")
EOF_PY
}

AUDIO_DETECT="${SCRIPT_DIR}/audio-detect.py"

check_expected_audio() {
    python3 "${AUDIO_DETECT}" check-expected "${OLMS_HW_PROFILE_FILE}"
}

log_audio_warnings() {
    local cards_json
    cards_json="$(python3 "${AUDIO_DETECT}" list --bus all --json 2>/dev/null || echo '[]')"
    while IFS= read -r wline; do
        [[ -n "${wline}" ]] && log_warn "${wline}"
    done < <(python3 - "${cards_json}" <<'EOF_PY'
import json, sys
for c in json.loads(sys.argv[1]):
    for w in c.get("warnings", []):
        print(f"card {c['card']} [{c['bus'].upper()} {c['name']}] ({w['code']}): {w['message']}")
EOF_PY
)
}

auto_init_manifest_if_absent() {
    [[ -f "${OLMS_HW_PROFILE_FILE}" ]] && return 0
    local cards_json
    cards_json="$(python3 "${AUDIO_DETECT}" list --bus all --json 2>/dev/null || echo '[]')"
    python3 - "${OLMS_HW_PROFILE_FILE}" "${cards_json}" <<'EOF_PY'
import json, os, tempfile, sys
from pathlib import Path

target = Path(sys.argv[1])
cards = json.loads(sys.argv[2])
if not cards:
    raise SystemExit(0)

expected_audio = []
expected_usb = []
for c in cards:
    item = {
        "bus": c["bus"],
        "id": c["id"],
        "driver": c["driver"],
        "name": c["name"],
        "capture_ch": c.get("capture_ch", 2),
        "playback_ch": c.get("playback_ch", 2),
    }
    if c["bus"] == "firewire":
        item["ti_ohci_verified"] = bool(c.get("ti_ohci_verified", False))
    expected_audio.append(item)
    if c["bus"] == "usb" and c.get("vid_pid"):
        expected_usb.append({
            "vid_pid": c["vid_pid"],
            "name": c["name"],
            "capture_ch": c.get("capture_ch", 2),
            "playback_ch": c.get("playback_ch", 2),
        })

manifest = {
    "role": "console",
    "expected_usb": expected_usb,
    "expected_audio": expected_audio,
    "active_profile": {"tier": 8, "buffer": "64:3", "sample_rate": 48000, "bit_depth": cards[0].get("recommended_bit_depth", 16)},
    "storage_mount": "/mnt/olms-rec",
}
target.parent.mkdir(parents=True, exist_ok=True)
fd, tmp = tempfile.mkstemp(dir=str(target.parent), prefix=".hw-profile.")
with os.fdopen(fd, "w", encoding="utf-8") as fh:
    json.dump(manifest, fh, indent=2)
    fh.write("\n")
os.chmod(tmp, 0o644)
os.replace(tmp, target)
EOF_PY
}

ROLE="$(read_profile_role)"
if [[ "${ROLE}" == "dsp-node" ]]; then
    log_info "Role is 'dsp-node'; skipping USB audio check."
    exit 0
fi

LAST_MSG=""
while (( ! WAIT_STOP )); do
    result="$(check_expected_audio)"
    if [[ "${result}" == "OK" ]]; then
        break
    fi
    missing_csv="${result#MISSING:}"
    msg="Waiting for expected audio interface (USB/PCIe/FireWire): ${missing_csv}. Connect the interface to resume boot automatically."
    if [[ "${msg}" != "${LAST_MSG}" ]]; then
        log_warn "${msg}"
        olms_update_status phase=waiting_audio ready=false missing_usb="${missing_csv}" missing_audio="${missing_csv}" message="${msg}"
        LAST_MSG="${msg}"
    fi
    sleep 2
done

if (( WAIT_STOP )); then
    olms_update_status phase=idle ready=false missing_usb="" missing_audio="" message="Stopped while waiting for audio hardware."
    exit 0
fi

auto_init_manifest_if_absent
log_audio_warnings

# 3. Converter-nearest startup mute + 100% (0 dB) unity gain
AUDIO_CARD="$(olms_alsa_find_audio_card || true)"
if [[ -n "${AUDIO_CARD}" ]]; then
    olms_alsa_mute_and_unity "${AUDIO_CARD}"
    log_info "Muted ALSA playback controls and locked unity gain (100%) on card ${AUDIO_CARD}."
fi

olms_update_status phase=02 ready=false missing_usb="" missing_audio="" message="Audio hardware verified and safely muted."

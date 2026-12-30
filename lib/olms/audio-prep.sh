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
# - Verifies /etc/olms/hardware-profile.json (dsp-node skips USB; console waits cleanly)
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

olms_update_status phase=00 ready=false missing_usb="" message="Preparing audio hardware..."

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

check_expected_usb() {
    python3 - "${OLMS_HW_PROFILE_FILE}" <<'EOF_PY'
import json, sys
from pathlib import Path

asound = Path("/proc/asound")
present_ids = {}
for d in sorted(asound.glob("card*")):
    usbid_file = d / "usbid"
    if not usbid_file.is_file():
        continue
    vid_pid = usbid_file.read_text(encoding="utf-8").strip().lower()
    name = ""
    id_file = d / "id"
    if id_file.is_file():
        name = id_file.read_text(encoding="utf-8").strip()
    present_ids.setdefault(vid_pid, []).append(name)

p = Path(sys.argv[1])
if not p.is_file():
    if present_ids:
        print("OK")
    else:
        print("MISSING:any-usb-audio")
    raise SystemExit(0)

data = json.loads(p.read_text(encoding="utf-8"))
expected = data.get("expected_usb", [])
if not expected:
    print("OK" if present_ids else "MISSING:any-usb-audio")
    raise SystemExit(0)

missing = []
for item in expected:
    vp = str(item.get("vid_pid", "")).lower()
    if vp and vp not in present_ids:
        label = item.get("name") or vp
        missing.append(f"{label} ({vp})")

if missing:
    print("MISSING:" + ",".join(missing))
else:
    print("OK")
EOF_PY
}

auto_init_manifest_if_absent() {
    [[ -f "${OLMS_HW_PROFILE_FILE}" ]] && return 0
    python3 - "${OLMS_HW_PROFILE_FILE}" <<'EOF_PY'
import json, os, tempfile
from pathlib import Path
import sys

target = Path(sys.argv[1])
asound = Path("/proc/asound")
usb_list = []
for d in sorted(asound.glob("card*")):
    usbid_file = d / "usbid"
    if not usbid_file.is_file():
        continue
    vid_pid = usbid_file.read_text(encoding="utf-8").strip().lower()
    name = (d / "id").read_text(encoding="utf-8").strip() if (d / "id").is_file() else "USB Audio"
    usb_list.append({"vid_pid": vid_pid, "name": name, "capture_ch": 2, "playback_ch": 2})

if not usb_list:
    raise SystemExit(0)

manifest = {
    "role": "console",
    "expected_usb": usb_list,
    "active_profile": {"tier": 8, "buffer": "64:3", "sample_rate": 48000, "bit_depth": 16},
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
    result="$(check_expected_usb)"
    if [[ "${result}" == "OK" ]]; then
        break
    fi
    missing_csv="${result#MISSING:}"
    msg="Waiting for expected USB audio interface: ${missing_csv}. Connect the USB interface to resume boot automatically."
    if [[ "${msg}" != "${LAST_MSG}" ]]; then
        log_warn "${msg}"
        olms_update_status phase=waiting_usb ready=false missing_usb="${missing_csv}" message="${msg}"
        LAST_MSG="${msg}"
    fi
    sleep 2
done

if (( WAIT_STOP )); then
    olms_update_status phase=idle ready=false missing_usb="" message="Stopped while waiting for USB audio."
    exit 0
fi

auto_init_manifest_if_absent

# 3. Converter-nearest startup mute + 100% (0 dB) unity gain
USB_CARD="$(olms_alsa_find_usb_card || true)"
if [[ -n "${USB_CARD}" ]]; then
    olms_alsa_mute_and_unity "${USB_CARD}"
    log_info "Muted ALSA playback controls and locked unity gain (100%) on card ${USB_CARD}."
fi

olms_update_status phase=02 ready=false missing_usb="" message="Audio hardware verified and safely muted."

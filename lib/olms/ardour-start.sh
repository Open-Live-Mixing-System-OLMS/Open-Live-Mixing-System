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

# Headless Ardour 9 (hardour-9.*) lifecycle wrapper for OLMS Core v2.0.
# Subcommands: start | post-start | pre-stop

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"
# shellcheck source=mode-state.sh
source "${SCRIPT_DIR}/mode-state.sh"

ACTION="${1:-start}"

ensure_active_session() {
    if find_active_session; then
        return 0
    fi
    log_warn "No cached session under ${OLMS_ACTIVE_PROFILE_DIR}; generating default 8ch fallback..."
    local builder="${OLMS_TOOLS_DIR}/build-session-template.sh"
    if [[ ! -x "${builder}" ]]; then
        log_err "Session generator not found at ${builder}"
        exit 1
    fi
    mkdir -p "${OLMS_ACTIVE_PROFILE_DIR}"
    "${builder}" --tier 8 --target-dir "${OLMS_ACTIVE_PROFILE_DIR}/OLMS_8ch_12bus"
    find_active_session
}

cmd_start() {
    local hardour_bin
    hardour_bin="$(resolve_hardour_bin)" || {
        log_err "Could not locate /usr/lib/ardour9/hardour-* binary."
        exit 1
    }
    ensure_active_session

    get_cpu_topology
    export HOME="/var/lib/olms"
    export XDG_CONFIG_HOME="/var/lib/olms/.config"
    export XDG_CACHE_HOME="/var/lib/olms/.cache"
    mkdir -p "${XDG_CONFIG_HOME}/ardour9" "${XDG_CACHE_HOME}"
    # Match Ardour DSP worker thread count 1:1 to shielded audio RT cores
    # (prevents default all-but-1 oversubscription inside olms-audio.slice).
    local ardour_protos="osc"
    if [[ -f "${OLMS_WEBUI_CONF}" ]]; then
        ardour_protos="$(source "${OLMS_WEBUI_CONF}" && echo "${OLMS_ARDOUR_CONTROL_PROTOCOLS:-osc}")"
    fi
    python3 - "${XDG_CONFIG_HOME}/ardour9/config" "${OLMS_AUDIO_CORE_COUNT}" "${ardour_protos}" <<'EOF_PY'
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

cfg_path = Path(sys.argv[1])
dsp_cores = str(sys.argv[2])
ardour_protos = [x.strip().lower() for x in sys.argv[3].split(",") if x.strip()]
desired = {
    "denormal-protection": "1",
    "capture-buffer-seconds": "3",
    "playback-buffer-seconds": "3",
    "processor-usage": dsp_cores,
}

if cfg_path.is_file():
    try:
        tree = ET.parse(cfg_path)
        root = tree.getroot()
    except Exception:
        root = ET.Element("Ardour")
        tree = ET.ElementTree(root)
else:
    root = ET.Element("Ardour")
    tree = ET.ElementTree(root)

cfg = root.find("Config")
if cfg is None:
    cfg = ET.SubElement(root, "Config")

existing = {el.attrib.get("name"): el for el in cfg.findall("Option")}
for name, val in desired.items():
    if name in existing:
        existing[name].attrib["value"] = val
    else:
        ET.SubElement(cfg, "Option", {"name": name, "value": val})

PROTO_MAP = {
    "osc": "Open Sound Control (OSC)",
    "generic_midi": "Generic MIDI",
    "generic-midi": "Generic MIDI",
    "midi": "Generic MIDI",
    "mackie": "Mackie",
    "mcu": "Mackie",
}
want_names = {PROTO_MAP[p] for p in ardour_protos if p in PROTO_MAP}
if want_names and want_names != {"Open Sound Control (OSC)"}:
    cps = root.find("ControlProtocols")
    if cps is None:
        cps = ET.SubElement(root, "ControlProtocols")
    existing_cp = {el.attrib.get("name"): el for el in cps.findall("Protocol")}
    for pname in sorted(want_names):
        if pname in existing_cp:
            existing_cp[pname].attrib["active"] = "1"
        else:
            ET.SubElement(cps, "Protocol", {"name": pname, "active": "1"})

ET.indent(tree, space="  ")
tree.write(cfg_path, encoding="UTF-8", xml_declaration=True)
EOF_PY

    export LD_LIBRARY_PATH="/usr/lib/ardour9${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
    export ARDOUR_DATA_PATH="/usr/share/ardour9"
    export ARDOUR_CONFIG_PATH="/etc/ardour9"
    export ARDOUR_DLL_PATH="/usr/lib/ardour9"
    export LV2_PATH="/usr/lib/lv2:/usr/lib/ardour9/LV2"
    export JACK_DEFAULT_SERVER="olms"
    export JACK_PROMISCUOUS_SERVER="audio"
    export JACK_NO_AUDIO_RESERVATION="1"

    local cur_mode
    cur_mode="$(olms_get_status_field mode idle)"
    if [[ "${cur_mode}" == "idle" ]]; then
        olms_update_status mode=prod engine=ardour phase=05 ready=false message="Starting headless Ardour (${OLMS_SESSION_NAME})..."
    else
        olms_update_status engine=ardour phase=05 ready=false message="Starting headless Ardour (${OLMS_SESSION_NAME})..."
    fi
    log_info "Launching ${hardour_bin} '${OLMS_SESSION_DIR}' '${OLMS_SESSION_NAME}'"
    # Verified via hardour-9.11.0 --help: expects DIR SNAPSHOT_NAME (no .ardour suffix)
    exec "${hardour_bin}" "${OLMS_SESSION_DIR}" "${OLMS_SESSION_NAME}"
}

cmd_post_start() {
    local deadline=$((SECONDS + 30))
    local ok=0
    while (( SECONDS < deadline )); do
        if olms_osc_cmd probe "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1; then
            ok=1
            break
        fi
        sleep 1
    done
    if (( ! ok )); then
        log_err "Ardour OSC UDP ${OLMS_OSC_PORT} did not respond within 30 s."
        olms_update_status phase=error ready=false message="OSC port ${OLMS_OSC_PORT} did not respond."
        return 1
    fi

    # Keep Master muted as fallback until final unmute sequence
    olms_osc_cmd mute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true

    local op_state
    op_state="$(olms_get_status_field op_state show)"
    if [[ "${op_state}" != "config" ]]; then
        local card
        card="$(olms_alsa_find_usb_card || true)"
        [[ -n "${card}" ]] && olms_alsa_unmute "${card}"
        olms_osc_cmd unmute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true
        olms_update_status engine=ardour phase=06 ready=true osc_port="${OLMS_OSC_PORT}" message="READY — OLMS headless engine active (ardour)."
        log_info "Phase 06 READY (OSC UDP ${OLMS_OSC_PORT} verified, DAC & Master unmuted)."
    else
        olms_update_status engine=ardour phase=06 ready=true osc_port="${OLMS_OSC_PORT}" message="READY (CONFIG MODE — physical I/O muted, ardour)."
        log_info "Phase 06 READY in CONFIG MODE (outputs kept muted)."
    fi
}

cmd_pre_stop() {
    olms_osc_cmd mute "${OLMS_OSC_PORT}" 1.0 >/dev/null 2>&1 || true
    local card
    card="$(olms_alsa_find_usb_card || true)"
    [[ -n "${card}" ]] && olms_alsa_mute_and_unity "${card}"
    olms_update_status phase=idle ready=false message="Engine stopped cleanly."
    log_info "Pre-stop mute complete."
}

case "${ACTION}" in
    start)      cmd_start ;;
    post-start) cmd_post_start ;;
    pre-stop)   cmd_pre_stop ;;
    *)
        echo "Usage: $(basename "$0") {start|post-start|pre-stop}" >&2
        exit 1
        ;;
esac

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

# Lean profile & USB probe tool for OLMS Core v2.0.
# Full automated multi-buffer/tier stress-test calibration & 60-80% CPU ceiling
# slider live in X-OLMS (P4-01) and write the exact same /etc/olms/hardware-profile.json
# and /var/lib/olms/profiles/active/ interfaces.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -f "${SCRIPT_DIR}/../lib/olms/common.sh" ]]; then
    # shellcheck source=../lib/olms/common.sh
    source "${SCRIPT_DIR}/../lib/olms/common.sh"
    # shellcheck source=../lib/olms/mode-state.sh
    source "${SCRIPT_DIR}/../lib/olms/mode-state.sh"
else
    # shellcheck source=/usr/lib/olms/common.sh
    source /usr/lib/olms/common.sh
    # shellcheck source=/usr/lib/olms/mode-state.sh
    source /usr/lib/olms/mode-state.sh
fi

AUDIO_DETECT="/usr/lib/olms/audio-detect.py"
if [[ -f "${SCRIPT_DIR}/../lib/olms/audio-detect.py" ]]; then
    AUDIO_DETECT="${SCRIPT_DIR}/../lib/olms/audio-detect.py"
fi

usage() {
    cat <<USAGE
Usage:
  $(basename "$0") probe-audio [--test-jack] [--buffer 64:3] [--sample-rate 48000] [--json]
  $(basename "$0") probe-usb [--test-jack] [--buffer 64:3] [--sample-rate 48000] [--json]
  $(basename "$0") set-profile --tier 8|16|24|32|40|48 --buffer F:P [--bit-depth 32|24|16] [--sample-rate 48000] [--role console|dsp-node] [--apply]
USAGE
}

detect_audio_json() {
    local bus="${1:-all}"
    python3 "${AUDIO_DETECT}" list --bus "${bus}" --json
}

run_jack_sanity_check() {
    local cards_json="$1"
    local buffer="$2"
    local rate="$3"
    local first_card first_depth
    read -r first_card first_depth < <(python3 - "${cards_json}" <<'EOF_PY'
import json, sys
cards = json.loads(sys.argv[1])
if not cards:
    print("NONE 16")
else:
    print(f"{cards[0]['card']} {cards[0]['recommended_bit_depth']}")
EOF_PY
)
    if [[ "${first_card}" == "NONE" ]]; then
        log_warn "No supported audio card available for JACK sanity check."
        return 1
    fi
    local frames="${buffer%%:*}"
    local periods="${buffer##*:}"
    local sflag=()
    [[ "${first_depth}" == "16" ]] && sflag=(-S)
    local test_srv="olms-probe-$$"
    log_info "Running 3 s JACK sanity check on hw:${first_card},0 (${frames}:${periods} @ ${rate} Hz, ${first_depth}-bit)..."
    JACK_DEFAULT_SERVER="${test_srv}" JACK_NO_AUDIO_RESERVATION=1 \
        jackd -n "${test_srv}" -d alsa -d "hw:${first_card},0" -r "${rate}" -p "${frames}" -n "${periods}" "${sflag[@]}" >/tmp/olms-probe-jack.log 2>&1 &
    local jpid=$!
    sleep 3
    if kill -0 "${jpid}" 2>/dev/null; then
        kill -TERM "${jpid}" 2>/dev/null || true
        wait "${jpid}" 2>/dev/null || true
        log_info "JACK sanity check PASS (${frames}:${periods} @ ${rate} Hz)."
    else
        wait "${jpid}" 2>/dev/null || true
        log_err "JACK sanity check FAILED. See /tmp/olms-probe-jack.log"
        tail -n 10 /tmp/olms-probe-jack.log >&2 || true
        return 1
    fi
}

cmd_probe_audio() {
    local test_jack=0
    local buffer="64:3"
    local rate="48000"
    local as_json=0

    while [[ $# -gt 0 ]]; do
        case "$1" in
            --test-jack)   test_jack=1; shift ;;
            --buffer)      buffer="$2"; shift 2 ;;
            --sample-rate) rate="$2"; shift 2 ;;
            --json)        as_json=1; shift ;;
            -h|--help)     usage; exit 0 ;;
            *) log_err "Unknown option: $1"; usage; exit 1 ;;
        esac
    done

    local cards_json fw_json
    cards_json="$(detect_audio_json all)"
    fw_json="$(python3 "${AUDIO_DETECT}" fw-status --json)"

    if (( as_json )); then
        python3 - "${cards_json}" "${fw_json}" <<'EOF_PY'
import json, sys
print(json.dumps({
    "cards": json.loads(sys.argv[1]),
    "firewire": json.loads(sys.argv[2]),
    "pcie_firewire_lab_certified": False,
}, indent=2))
EOF_PY
    else
        python3 "${AUDIO_DETECT}" list --bus all
        echo ""
        python3 "${AUDIO_DETECT}" fw-status
    fi

    if (( test_jack )); then
        run_jack_sanity_check "${cards_json}" "${buffer}" "${rate}"
    fi
}

detect_usb_json() {
    python3 - <<'EOF_PY'
import json
import re
from pathlib import Path


def parse_stream0(card: int):
    """Parse /proc/asound/card<N>/stream0 without opening or perturbing the device."""
    stream_file = Path(f"/proc/asound/card{card}/stream0")
    cap_ch = 0
    play_ch = 0
    depths_set = set()
    if not stream_file.is_file():
        return cap_ch, play_ch, []
    section = None
    for raw in stream_file.read_text(encoding="utf-8", errors="ignore").splitlines():
        line = raw.strip()
        if line.startswith("Playback:"):
            section = "playback"
            continue
        if line.startswith("Capture:"):
            section = "capture"
            continue
        if line.startswith("Channels:"):
            m = re.search(r"Channels:\s*(\d+)", line)
            if m:
                ch = int(m.group(1))
                if section == "playback":
                    play_ch = max(play_ch, ch)
                elif section == "capture":
                    cap_ch = max(cap_ch, ch)
        elif line.startswith("Format:") or line.startswith("Bits:"):
            if re.search(r"S32_|FLOAT_|Bits:\s*32\b", line):
                depths_set.add(32)
            elif re.search(r"S24_|Bits:\s*24\b", line):
                depths_set.add(24)
            elif re.search(r"S16_|Bits:\s*16\b", line):
                depths_set.add(16)
    depths = sorted(depths_set, reverse=True)
    return cap_ch, play_ch, depths


cards = []
for d in sorted(Path("/proc/asound").glob("card*")):
    usbid_file = d / "usbid"
    if not usbid_file.is_file():
        continue
    m = re.match(r"card(\d+)$", d.name)
    if not m:
        continue
    card_num = int(m.group(1))
    vid_pid = usbid_file.read_text(encoding="utf-8").strip().lower()
    name = (d / "id").read_text(encoding="utf-8").strip() if (d / "id").is_file() else f"card{card_num}"
    cap_ch, play_ch, depths = parse_stream0(card_num)
    cards.append({
        "card": card_num,
        "vid_pid": vid_pid,
        "name": name,
        "capture_ch": cap_ch,
        "playback_ch": play_ch,
        "bit_depths": depths,
        "recommended_bit_depth": depths[0] if depths else 16,
    })

print(json.dumps(cards, indent=2))
EOF_PY
}

cmd_probe_usb() {
    local test_jack=0
    local buffer="64:3"
    local rate="48000"
    local as_json=0

    while [[ $# -gt 0 ]]; do
        case "$1" in
            --test-jack)   test_jack=1; shift ;;
            --buffer)      buffer="$2"; shift 2 ;;
            --sample-rate) rate="$2"; shift 2 ;;
            --json)        as_json=1; shift ;;
            -h|--help)     usage; exit 0 ;;
            *) log_err "Unknown option: $1"; usage; exit 1 ;;
        esac
    done

    local cards_json
    cards_json="$(detect_usb_json)"

    if (( as_json )); then
        echo "${cards_json}"
    else
        python3 - "${cards_json}" <<'EOF_PY'
import json, sys
cards = json.loads(sys.argv[1])
if not cards:
    print("No USB audio interfaces detected.")
    raise SystemExit(0)
print(f"Detected {len(cards)} USB audio interface(s):")
for c in cards:
    depths = ",".join(str(x) for x in c["bit_depths"]) or "unknown"
    print(f"  card {c['card']}: {c['name']} ({c['vid_pid']}) | IN={c['capture_ch']} OUT={c['playback_ch']} | bit_depths=[{depths}] (recommended={c['recommended_bit_depth']})")
EOF_PY
    fi

    if (( test_jack )); then
        local first_card first_depth
        read -r first_card first_depth < <(python3 - "${cards_json}" <<'EOF_PY'
import json, sys
cards = json.loads(sys.argv[1])
if not cards:
    print("NONE 16")
else:
    print(f"{cards[0]['card']} {cards[0]['recommended_bit_depth']}")
EOF_PY
)
        if [[ "${first_card}" == "NONE" ]]; then
            log_warn "No USB card available for JACK sanity check."
            return 1
        fi
        local frames="${buffer%%:*}"
        local periods="${buffer##*:}"
        local sflag=()
        [[ "${first_depth}" == "16" ]] && sflag=(-S)
        local test_srv="olms-probe-$$"
        log_info "Running 3 s JACK sanity check on hw:${first_card},0 (${frames}:${periods} @ ${rate} Hz, ${first_depth}-bit)..."
        JACK_DEFAULT_SERVER="${test_srv}" JACK_NO_AUDIO_RESERVATION=1 \
            jackd -n "${test_srv}" -d alsa -d "hw:${first_card},0" -r "${rate}" -p "${frames}" -n "${periods}" "${sflag[@]}" >/tmp/olms-probe-jack.log 2>&1 &
        local jpid=$!
        sleep 3
        if kill -0 "${jpid}" 2>/dev/null; then
            kill -TERM "${jpid}" 2>/dev/null || true
            wait "${jpid}" 2>/dev/null || true
            log_info "JACK sanity check PASS (${frames}:${periods} @ ${rate} Hz)."
        else
            wait "${jpid}" 2>/dev/null || true
            log_err "JACK sanity check FAILED. See /tmp/olms-probe-jack.log"
            tail -n 10 /tmp/olms-probe-jack.log >&2 || true
            return 1
        fi
    fi
}

cmd_set_profile() {
    local tier=""
    local buffer="64:3"
    local bit_depth=""
    local rate="48000"
    local role="console"
    local do_apply=0

    while [[ $# -gt 0 ]]; do
        case "$1" in
            --tier)        tier="$2"; shift 2 ;;
            --buffer)      buffer="$2"; shift 2 ;;
            --bit-depth)   bit_depth="$2"; shift 2 ;;
            --sample-rate) rate="$2"; shift 2 ;;
            --role)        role="$2"; shift 2 ;;
            --apply)       do_apply=1; shift ;;
            -h|--help)     usage; exit 0 ;;
            *) log_err "Unknown option: $1"; usage; exit 1 ;;
        esac
    done

    case "${tier}" in
        8|16|24|32|40|48) ;;
        *) log_err "Invalid --tier '${tier}' (expected 8, 16, 24, 32, 40, or 48)."; exit 1 ;;
    esac

    if [[ ! "${buffer}" =~ ^[0-9]+:[0-9]+$ ]]; then
        log_err "Invalid --buffer '${buffer}' (expected <frames>:<periods>, e.g. 64:3)."
        exit 1
    fi
    case "${role}" in
        console|dsp-node) ;;
        *) log_err "Invalid --role '${role}' (expected console|dsp-node)."; exit 1 ;;
    esac

    local bus_total
    case "${tier}" in
        8)  bus_total=12 ;;
        16) bus_total=24 ;;
        24) bus_total=24 ;;
        32) bus_total=36 ;;
        40) bus_total=48 ;;
        48) bus_total=48 ;;
    esac
    local session_name="OLMS_${tier}ch_${bus_total}bus"

    local prev_tier="" prev_buffer="" prev_rate="" prev_depth=""
    if [[ -f "${OLMS_HW_PROFILE_FILE}" ]]; then
        read -r prev_tier prev_buffer prev_rate prev_depth < <(python3 - "${OLMS_HW_PROFILE_FILE}" <<'EOF_PREV'
import json, sys
from pathlib import Path
try:
    ap = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8")).get("active_profile", {})
    print(ap.get("tier", ""), ap.get("buffer", ""), ap.get("sample_rate", ""), ap.get("bit_depth", ""))
except Exception:
    print("   ")
EOF_PREV
)
    fi

    local cards_json
    cards_json="$(detect_audio_json all)"
    if [[ -z "${bit_depth}" ]]; then
        bit_depth="$(python3 - "${cards_json}" <<'EOF_PY'
import json, sys
cards = json.loads(sys.argv[1])
print(cards[0]["recommended_bit_depth"] if cards else 16)
EOF_PY
)"
    fi

    local cur_eng dest_dir="${OLMS_ACTIVE_PROFILE_DIR}/${session_name}"
    cur_eng="$(olms_get_engine)"
    if [[ "${cur_eng}" == "ardour" ]]; then
        # Build fresh Ardour session template into staging directory (preserving plugins/state*)
        local builder="${OLMS_TOOLS_DIR}/build-session-template.sh"
        if [[ ! -x "${builder}" ]]; then
            log_err "Session builder not found: ${builder}"
            exit 1
        fi

        local stage_dir
        stage_dir="$(mktemp -d -t olms-profile-stage.XXXXXX)"
        trap 'rm -rf "${stage_dir}"' RETURN

        log_info "Generating ${session_name} session template (${rate} Hz)..."
        "${builder}" --tier "${tier}" --name "${session_name}" --sample-rate "${rate}" --target-dir "${stage_dir}/${session_name}"

        if [[ ! -f "${stage_dir}/${session_name}/${session_name}.ardour" ]]; then
            log_err "Generated session file missing after build."
            exit 1
        fi

        # Install atomically into /var/lib/olms/profiles/active/ (keeping plugins/state* intact)
        mkdir -p "${OLMS_ACTIVE_PROFILE_DIR}"
        local prev_backup="${OLMS_ACTIVE_PROFILE_DIR}/.prev_${session_name}.$$"
        rm -rf "${prev_backup}"
        local old_entry
        for old_entry in "${OLMS_ACTIVE_PROFILE_DIR}"/*; do
            [[ -e "${old_entry}" ]] || continue
            if [[ "$(basename "${old_entry}")" == "${session_name}" ]]; then
                mv "${old_entry}" "${prev_backup}"
            else
                rm -rf "${old_entry}"
            fi
        done
        cp -a "${stage_dir}/${session_name}" "${dest_dir}"
        rm -rf "${prev_backup}"

        if id -u olms >/dev/null 2>&1 && [[ "${EUID}" -eq 0 ]]; then
            chown -R olms:audio "${OLMS_ACTIVE_PROFILE_DIR}"
        fi
        chmod -R u+rwX,g+rwX "${dest_dir}" 2>/dev/null || true
    else
        log_info "Native olms-engine active — skipping Ardour .ardour template build."
    fi

    # Update /etc/olms/hardware-profile.json atomically
    python3 - "${OLMS_HW_PROFILE_FILE}" "${role}" "${tier}" "${buffer}" "${rate}" "${bit_depth}" "${session_name}" "${cards_json}" <<'EOF_PY'
import json
import os
import sys
import tempfile
from pathlib import Path

target = Path(sys.argv[1])
role = sys.argv[2]
tier = int(sys.argv[3])
buf = sys.argv[4]
rate = int(sys.argv[5])
depth = int(sys.argv[6])
session_name = sys.argv[7]
cards = json.loads(sys.argv[8])

existing = {}
if target.is_file():
    try:
        existing = json.loads(target.read_text(encoding="utf-8"))
    except Exception:
        existing = {}

expected_audio = []
expected_usb = []
for c in cards:
    item = {
        "bus": c["bus"],
        "id": c["id"],
        "driver": c["driver"],
        "name": c["name"],
        "capture_ch": c["capture_ch"],
        "playback_ch": c["playback_ch"],
    }
    if c["bus"] == "firewire":
        item["ti_ohci_verified"] = bool(c.get("ti_ohci_verified", False))
    expected_audio.append(item)
    if c["bus"] == "usb" and c.get("vid_pid"):
        expected_usb.append({
            "vid_pid": c["vid_pid"],
            "name": c["name"],
            "capture_ch": c["capture_ch"],
            "playback_ch": c["playback_ch"],
        })

manifest = {
    "role": role,
    "expected_usb": expected_usb if expected_usb else existing.get("expected_usb", []),
    "expected_audio": expected_audio if expected_audio else existing.get("expected_audio", []),
    "active_profile": {
        "tier": tier,
        "buffer": buf,
        "sample_rate": rate,
        "bit_depth": depth,
        "session_name": session_name,
    },
    "storage_mount": existing.get("storage_mount", "/mnt/olms-rec"),
}

target.parent.mkdir(parents=True, exist_ok=True)
fd, tmp_name = tempfile.mkstemp(dir=str(target.parent), prefix=".hw-profile.")
with os.fdopen(fd, "w", encoding="utf-8") as fh:
    json.dump(manifest, fh, indent=2)
    fh.write("\n")
os.chmod(tmp_name, 0o644)
os.replace(tmp_name, target)
EOF_PY

    log_info "Active profile set: tier=${tier}ch (${session_name}), buffer=${buffer} @ ${rate} Hz (${bit_depth}-bit), role=${role}."
    log_info "Session cached at: ${dest_dir}"

    if (( do_apply )) && [[ "${EUID}" -eq 0 ]]; then
        local eng_active=0 eng_unit="" jack_unit=""
        if systemctl is-active --quiet olms-engine.service 2>/dev/null; then
            eng_active=1; eng_unit="olms-engine.service"
        elif systemctl is-active --quiet olms-ardour.service 2>/dev/null; then
            eng_active=1; eng_unit="olms-ardour.service"
        fi
        if systemctl is-active --quiet olms-jack@alsa.service 2>/dev/null; then
            jack_unit="olms-jack@alsa.service"
        elif systemctl is-active --quiet olms-jack@aloop.service 2>/dev/null; then
            jack_unit="olms-jack@aloop.service"
        elif systemctl is-active --quiet olms-jack@dummy.service 2>/dev/null; then
            jack_unit="olms-jack@dummy.service"
        fi

        if [[ -n "${jack_unit}" ]] && [[ "${prev_buffer}" != "${buffer}" || "${prev_rate}" != "${rate}" || "${prev_depth}" != "${bit_depth}" ]]; then
            log_info "Applying audio engine restart (${jack_unit} + ${eng_unit:-none}) for buffer/rate/depth change..."
            if (( eng_active )); then
                systemctl stop "${eng_unit}"
            fi
            systemctl restart "${jack_unit}"
            if (( eng_active )); then
                systemctl start "${eng_unit}"
            fi
            log_info "Profile applied (JACK + ${eng_unit:-none} restarted)."
        elif (( eng_active )) && [[ "${prev_tier}" != "${tier}" ]]; then
            log_info "Applying ${eng_unit} restart for tier change (${prev_tier:-?} -> ${tier}ch)..."
            systemctl restart "${eng_unit}"
            log_info "Profile applied (${eng_unit} restarted)."
        else
            log_info "Profile saved; engine restart not required (or engine inactive)."
        fi
    fi
}

case "${1:-}" in
    probe-audio) shift; cmd_probe_audio "$@" ;;
    probe-usb)   shift; cmd_probe_usb "$@" ;;
    set-profile) shift; cmd_set_profile "$@" ;;
    -h|--help|"") usage; exit 0 ;;
    *) log_err "Unknown subcommand: $1"; usage; exit 1 ;;
esac

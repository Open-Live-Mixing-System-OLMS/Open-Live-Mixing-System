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
#
# Reproducibly generates and strictly audits OLMS hardware-adaptive Ardour 9.x
# session templates (8, 16, 24, 32, 40, or 48 mono inputs with proportional buses)
# using dynamically resolved ardour9-lua plus XML post-processing.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
LUA_SCRIPT="${SCRIPT_DIR}/generate_olms_session.lua"

TIER="${OLMS_TIER:-48}"
SAMPLE_RATE="${OLMS_SAMPLE_RATE:-48000}"
SESSION_NAME="${OLMS_SESSION_NAME:-}"
TARGET_DIR="${OLMS_TARGET_DIR:-}"

usage() {
    cat <<USAGE
Usage: $(basename "$0") [OPTIONS]
  --tier N            Channel tier: 8, 16, 24, 32, 40, or 48 (default: 48)
  --name NAME         Session name (default: OLMS_<tier>ch_<buses>bus)
  --target-dir DIR    Output session directory
  --sample-rate RATE  Sample rate in Hz (default: 48000)
  -h, --help          Show this help
USAGE
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --tier)        TIER="$2"; shift 2 ;;
        --name)        SESSION_NAME="$2"; shift 2 ;;
        --target-dir)  TARGET_DIR="$2"; shift 2 ;;
        --sample-rate) SAMPLE_RATE="$2"; shift 2 ;;
        -h|--help)     usage; exit 0 ;;
        *) echo "[OLMS ERROR] Unknown option: $1" >&2; usage; exit 1 ;;
    esac
done

case "${TIER}" in
    8)  BUS_TOTAL=12 ;;
    16) BUS_TOTAL=24 ;;
    24) BUS_TOTAL=24 ;;
    32) BUS_TOTAL=36 ;;
    40) BUS_TOTAL=48 ;;
    48) BUS_TOTAL=48 ;;
    *) echo "[OLMS ERROR] Invalid tier '${TIER}' (expected 8, 16, 24, 32, 40, or 48)" >&2; exit 1 ;;
esac

if [[ -z "${SESSION_NAME}" ]]; then
    SESSION_NAME="OLMS_${TIER}ch_${BUS_TOTAL}bus"
fi
if [[ -z "${TARGET_DIR}" ]]; then
    TARGET_DIR="${REPO_ROOT}/engine/session-template/${SESSION_NAME}"
fi
SESSION_FILE="${TARGET_DIR}/${SESSION_NAME}.ardour"

# Dynamic Ardour 9 binary resolution (no hardcoded patch versions per ADR-008)
ARDOUR_LUA="$(command -v ardour9-lua || true)"
if [[ -z "${ARDOUR_LUA}" && -x /usr/bin/ardour9-lua ]]; then
    ARDOUR_LUA="/usr/bin/ardour9-lua"
fi
if [[ -z "${ARDOUR_LUA}" ]]; then
    echo "[OLMS ERROR] ardour9-lua not found in PATH or /usr/bin" >&2
    exit 1
fi
HARDOUR_BIN="$(compgen -G "/usr/lib/ardour9/hardour-*" | sort -V | tail -n 1 || true)"
if [[ -n "${HARDOUR_BIN}" ]]; then
    echo "[OLMS] Detected Ardour 9 headless engine: ${HARDOUR_BIN}"
fi

# Isolated temporary HOME/XDG config with tuned disk buffers and denormal protection
TMP_HOME="$(mktemp -d -t olms-gen-home.XXXXXX)"
cleanup() { rm -rf "${TMP_HOME}"; }
trap cleanup EXIT

mkdir -p "${TMP_HOME}/.config/ardour9"
cat > "${TMP_HOME}/.config/ardour9/config" << "EOF_CFG"
<?xml version="1.0" encoding="UTF-8"?>
<Ardour>
  <Config>
    <Option name="denormal-protection" value="1"/>
    <Option name="capture-buffer-seconds" value="3"/>
    <Option name="playback-buffer-seconds" value="3"/>
  </Config>
</Ardour>
EOF_CFG

export HOME="${TMP_HOME}"
export XDG_CONFIG_HOME="${TMP_HOME}/.config"
export LV2_PATH="/usr/lib/lv2:/usr/lib/ardour9/LV2"
export OLMS_TIER="${TIER}"
export OLMS_TARGET_DIR="${TARGET_DIR}"
export OLMS_SESSION_NAME="${SESSION_NAME}"
export OLMS_SAMPLE_RATE="${SAMPLE_RATE}"

echo "[OLMS] Cleaning target directory: ${TARGET_DIR}"
rm -rf "${TARGET_DIR}"
mkdir -p "$(dirname "${TARGET_DIR}")"

echo "[OLMS] Running ${ARDOUR_LUA} generator (tier=${TIER}, name=${SESSION_NAME})..."
START_NS="$(date +%s%N)"
"${ARDOUR_LUA}" "${LUA_SCRIPT}"
END_NS="$(date +%s%N)"
GEN_SEC="$(python3 -c "print(f'{(${END_NS}-${START_NS})/1e9:.2f}')")"

if [[ ! -f "${SESSION_FILE}" ]]; then
    echo "[OLMS ERROR] Generated session file not found: ${SESSION_FILE}" >&2
    exit 1
fi

echo "[OLMS] Post-processing and auditing ${SESSION_FILE}..."
python3 - "${SESSION_FILE}" "${TIER}" "${GEN_SEC}" << "EOF_PY"
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

TIERS = {
    8:  {"inputs": 8,  "aux": 4,  "groups": 4,  "fx": 2, "matrix": 2, "vcas": 8,  "mgs": 8},
    16: {"inputs": 16, "aux": 8,  "groups": 8,  "fx": 4, "matrix": 4, "vcas": 12, "mgs": 12},
    24: {"inputs": 24, "aux": 8,  "groups": 8,  "fx": 4, "matrix": 4, "vcas": 12, "mgs": 12},
    32: {"inputs": 32, "aux": 12, "groups": 12, "fx": 6, "matrix": 6, "vcas": 12, "mgs": 12},
    40: {"inputs": 40, "aux": 16, "groups": 16, "fx": 8, "matrix": 8, "vcas": 12, "mgs": 12},
    48: {"inputs": 48, "aux": 16, "groups": 16, "fx": 8, "matrix": 8, "vcas": 12, "mgs": 12},
}

MONO_EQ_URI = "http://lsp-plug.in/plugins/lv2/para_equalizer_x8_mono"
STEREO_EQ_URI = "http://lsp-plug.in/plugins/lv2/para_equalizer_x8_stereo"
MONO_FFT_PORTS = {"ife", "ofe", "rfe"}
STEREO_FFT_PORTS = {"ife_l", "ofe_l", "rfe_l", "ife_r", "ofe_r", "rfe_r"}
DRAGONFLY_URIS = {
    "https://github.com/michaelwillis/dragonfly-reverb",
    "urn:dragonfly:plate",
    "urn:dragonfly:room",
    "urn:dragonfly:early",
}
LSP_FX_URIS = {
    "http://lsp-plug.in/plugins/lv2/slap_delay_stereo",
    "http://lsp-plug.in/plugins/lv2/art_delay_stereo",
    "http://lsp-plug.in/plugins/lv2/chorus_stereo",
}

def set_port_values(proc, mapping):
    lv2 = proc.find("lv2")
    if lv2 is not None:
        for port in lv2.findall("Port"):
            sym = port.attrib.get("symbol")
            if sym in mapping:
                port.attrib["value"] = str(mapping[sym])
    for ctrl in proc.findall("Controllable"):
        sym = ctrl.attrib.get("symbol")
        if sym in mapping:
            ctrl.attrib["value"] = str(mapping[sym])

def get_port_values(proc, syms):
    vals = {}
    lv2 = proc.find("lv2")
    if lv2 is not None:
        for port in lv2.findall("Port"):
            sym = port.attrib.get("symbol")
            if sym in syms:
                vals[sym] = port.attrib.get("value")
    return vals

session_path = Path(sys.argv[1])
tier_num = int(sys.argv[2])
gen_sec = sys.argv[3]
T = TIERS[tier_num]

tree = ET.parse(session_path)
root = tree.getroot()
routes_el = root.find("Routes")
assert routes_el is not None, "Missing <Routes> element"

# 1. Enforce flat Ardour 9 OSC <Protocol> XML (strip any legacy nested <OSC> element / session-state)
cp_container = root.find("ControlProtocols")
if cp_container is None:
    cp_container = ET.SubElement(root, "ControlProtocols")
osc_proto = None
for proto in cp_container.findall("Protocol"):
    if proto.attrib.get("name") == "Open Sound Control (OSC)":
        osc_proto = proto
        break
if osc_proto is None:
    osc_proto = ET.SubElement(cp_container, "Protocol", {"name": "Open Sound Control (OSC)"})
for child in list(osc_proto):
    if child.tag == "OSC":
        osc_proto.remove(child)
osc_proto.attrib.pop("session-state", None)
osc_defaults = {
    "feedback": "0",
    "debugmode": "0",
    "address-only": "1",
    "remote-port": "8000",
    "banksize": "8",
    "striptypes": "31",
    "gainmode": "0",
    "send-page-size": "0",
    "plug-page-size": "0",
    "active": "1",
    "config": "",
}
for k, v in osc_defaults.items():
    if k in ("active", "banksize", "debugmode"):
        osc_proto.attrib[k] = v
    else:
        osc_proto.attrib.setdefault(k, v)

# 2. Enforce Main Mix routing & strict isolation:
#    Ch/Group/FX -> Main Mix -> Master; Aux/Matrix/TalkBack isolated from both Main Mix & Master
to_main_mix_re = re.compile(r"^(Ch \d{2}|Group \d{2}|FX \d{2})$")
isolated_re = re.compile(r"^(Aux \d{2}|Matrix \d{2}|TalkBack)$")

main_mix_route = None
master_route = None
for r in routes_el.findall("Route"):
    n = r.attrib.get("name", "")
    if n == "Main Mix":
        main_mix_route = r
    elif n == "Master":
        master_route = r
assert main_mix_route is not None and master_route is not None, "Missing Main Mix or Master route"

redirected = 0
removed_conns = 0
for r in routes_el.findall("Route"):
    n = r.attrib.get("name", "")
    for io_el in r.findall("IO"):
        if io_el.attrib.get("direction") != "Output":
            continue
        for port in io_el.findall("Port"):
            seen = set()
            for conn in list(port.findall("Connection")):
                other = conn.attrib.get("other", "")
                if to_main_mix_re.match(n):
                    if other == "Master/audio_in 1":
                        conn.attrib["other"] = "Main Mix/audio_in 1"
                        other = conn.attrib["other"]
                        redirected += 1
                    elif other == "Master/audio_in 2":
                        conn.attrib["other"] = "Main Mix/audio_in 2"
                        other = conn.attrib["other"]
                        redirected += 1
                elif isolated_re.match(n):
                    if other.startswith("Master/audio_in") or other.startswith("Main Mix/audio_in"):
                        port.remove(conn)
                        removed_conns += 1
                        continue
                if other in seen:
                    port.remove(conn)
                else:
                    seen.add(other)

# Sanitize Master input IO so only Main Mix feeds Master
for io_el in master_route.findall("IO"):
    if io_el.attrib.get("direction") == "Input":
        for port in io_el.findall("Port"):
            for conn in list(port.findall("Connection")):
                src = conn.attrib.get("other", "")
                if not src.startswith("Main Mix/audio_out"):
                    port.remove(conn)
                    removed_conns += 1

# 3. Disable LSP EQ FFT analyzers, set 100% wet FX defaults, zero internal Aux-role sends,
#    and verify all routes are active=1 with bypassed LV2 plugins
fft_mono_disabled = 0
fft_stereo_disabled = 0
fx_wet_set = 0
for r in routes_el.findall("Route"):
    for p in r.findall("Processor"):
        ptype = p.attrib.get("type", "")
        if ptype == "lv2":
            uid = p.attrib.get("unique-id", "")
            if uid == MONO_EQ_URI:
                set_port_values(p, {k: "0" for k in MONO_FFT_PORTS})
                fft_mono_disabled += 1
            elif uid == STEREO_EQ_URI:
                set_port_values(p, {k: "0" for k in STEREO_FFT_PORTS})
                fft_stereo_disabled += 1
            elif uid in DRAGONFLY_URIS:
                set_port_values(p, {"dry_level": "0"})
                fx_wet_set += 1
            elif uid in LSP_FX_URIS:
                set_port_values(p, {"dry": "0", "wet": "1"})
                fx_wet_set += 1
            p.attrib["active"] = "0"
        elif ptype == "intsend" and p.attrib.get("role") == "Aux":
            for c in p.findall("Controllable"):
                if c.attrib.get("name") == "gaincontrol":
                    c.attrib["value"] = "0"

# 4. Enforce VCA display names
for idx, vca_el in enumerate(root.findall("./VCAManager/VCA"), start=1):
    vca_el.attrib["name"] = f"VCA {idx:02d}"

tree.write(session_path, encoding="UTF-8", xml_declaration=True)

# 5. Strict Audit
inputs, auxs, groups, fxs, matrices = [], [], [], [], []
system_routes = {}
active_errors = []
plugin_stats = {}
active_plugins = 0
luaproc_count = 0
fft_nonzero = 0
aux_send_count = 0
nonzero_sends = 0
isolated_leaks = 0
direct_master_leaks = 0
main_mix_matrix_sends = 0

for r in routes_el.findall("Route"):
    name = r.attrib.get("name", "")
    active = r.attrib.get("active", "1")
    if active != "1":
        active_errors.append(f"{name} active={active}")

    lv2_procs = []
    for p in r.findall("Processor"):
        ptype = p.attrib.get("type", "")
        if ptype == "luaproc":
            luaproc_count += 1
        elif ptype == "lv2":
            lv2_procs.append(p)
            uid = p.attrib.get("unique-id", "unknown")
            plugin_stats[uid] = plugin_stats.get(uid, 0) + 1
            if p.attrib.get("active", "1") != "0":
                active_plugins += 1
            if uid == MONO_EQ_URI:
                for k, v in get_port_values(p, MONO_FFT_PORTS).items():
                    if float(v) != 0.0:
                        fft_nonzero += 1
            elif uid == STEREO_EQ_URI:
                for k, v in get_port_values(p, STEREO_FFT_PORTS).items():
                    if float(v) != 0.0:
                        fft_nonzero += 1
        elif ptype == "intsend" and p.attrib.get("role") == "Aux":
            aux_send_count += 1
            if name == "Main Mix" and re.match(r"^Matrix \d{2}$", p.attrib.get("name", "")):
                main_mix_matrix_sends += 1
            for c in p.findall("Controllable"):
                if c.attrib.get("name") == "gaincontrol" and float(c.attrib.get("value", "0")) != 0.0:
                    nonzero_sends += 1

    if re.match(r"^Ch \d{2}$", name):
        inputs.append((name, len(lv2_procs)))
    elif re.match(r"^Aux \d{2}$", name):
        auxs.append(name)
    elif re.match(r"^Group \d{2}$", name):
        groups.append(name)
    elif re.match(r"^FX \d{2}$", name):
        fxs.append(name)
    elif re.match(r"^Matrix \d{2}$", name):
        matrices.append(name)
    elif name in ("Master", "Monitor", "Main Mix", "TalkBack"):
        system_routes[name] = active

    for io_el in r.findall("IO"):
        if io_el.attrib.get("direction") != "Output":
            continue
        for conn in io_el.findall(".//Connection"):
            other = conn.attrib.get("other", "")
            if isolated_re.match(name) and (other.startswith("Master/audio_in") or other.startswith("Main Mix/audio_in")):
                isolated_leaks += 1
            if to_main_mix_re.match(name) and other.startswith("Master/audio_in"):
                direct_master_leaks += 1

rf64_val = None
for opt in root.findall("./Config/Option"):
    if opt.attrib.get("name") == "native-file-header-format":
        rf64_val = opt.attrib.get("value")

vcas = root.findall("./VCAManager/VCA")
rgs = root.findall("./RouteGroups/RouteGroup")
size_mb = session_path.stat().st_size / (1024 * 1024)

print("=== OLMS SESSION AUDIT ===")
print(f"File: {session_path} ({size_mb:.2f} MB) | Tier: {tier_num} | Wall time: {gen_sec}s")
print(f"Inputs:  {len(inputs)} (expected {T['inputs']}, 3 LSP plugins each={all(c==3 for _,c in inputs)})")
print(f"Buses:   Aux={len(auxs)}/{T['aux']} Group={len(groups)}/{T['groups']} FX={len(fxs)}/{T['fx']} Matrix={len(matrices)}/{T['matrix']}")
print(f"System:  {system_routes} | VCAs={len(vcas)}/{T['vcas']} | MG={len(rgs)}/{T['mgs']}")
print(f"Sends:   {aux_send_count} internal Aux-role (non-zero={nonzero_sends}) | Main Mix -> Matrix={main_mix_matrix_sends}/{T['matrix']}")
print(f"Plugins: {sum(plugin_stats.values())} LV2 (active={active_plugins}, luaproc={luaproc_count}) | FFT off: mono={fft_mono_disabled} stereo={fft_stereo_disabled} (nonzero={fft_nonzero}) | FX wet set={fx_wet_set}")
print(f"Routing: redirected={redirected} removed={removed_conns} isolated_leaks={isolated_leaks} direct_master_leaks={direct_master_leaks}")
print(f"Format:  native-file-header-format={rf64_val} | OSC flat active={osc_proto.attrib.get('active')} banksize={osc_proto.attrib.get('banksize')} nested_OSC={osc_proto.find('OSC') is not None}")

assert not active_errors, f"Inactive routes found: {active_errors}"
assert len(inputs) == T["inputs"] and all(c == 3 for _, c in inputs)
assert len(auxs) == T["aux"] and len(groups) == T["groups"] and len(fxs) == T["fx"] and len(matrices) == T["matrix"]
assert set(system_routes.keys()) == {"Master", "Monitor", "Main Mix", "TalkBack"}
assert len(vcas) == T["vcas"] and len(rgs) == T["mgs"]
assert active_plugins == 0 and luaproc_count == 0 and fft_nonzero == 0 and nonzero_sends == 0
assert isolated_leaks == 0 and direct_master_leaks == 0
assert main_mix_matrix_sends == T["matrix"]
assert rf64_val == "RF64_WAV"
assert osc_proto.attrib.get("active") == "1" and osc_proto.find("OSC") is None
print("AUDIT RESULT: PASS")
EOF_PY

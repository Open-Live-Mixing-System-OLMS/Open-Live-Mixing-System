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

# Idempotent installer for OLMS Core v2.0 symlinks (DIY mode) or staged copies (--destdir).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEFAULT_REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
REPO_ROOT="${DEFAULT_REPO_ROOT}"
DESTDIR=""
COPY_MODE=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --repo-root)
            REPO_ROOT="$(cd "$2" && pwd)"
            shift 2
            ;;
        --destdir)
            DESTDIR="$2"
            COPY_MODE=1
            shift 2
            ;;
        --copy)
            COPY_MODE=1
            shift
            ;;
        -h|--help)
            echo "Usage: $(basename "$0") [--repo-root DIR] [--destdir DIR] [--copy]"
            exit 0
            ;;
        *)
            echo "[OLMS ERROR] Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

install_item() {
    local src="$1"
    local dst="$2"
    local mode="${3:-0644}"
    local full_dst="${DESTDIR}${dst}"

    if [[ ! -e "${src}" ]]; then
        echo "[OLMS ERROR] Missing source file: ${src}" >&2
        exit 1
    fi

    mkdir -p "$(dirname "${full_dst}")"
    if (( COPY_MODE )); then
        rm -f "${full_dst}"
        install -m "${mode}" "${src}" "${full_dst}"
    else
        ln -sfn "${src}" "${full_dst}"
    fi
}

# System user, tmpfiles, PAM limits, sysctl, udev, systemd user defaults
install_item "${REPO_ROOT}/config/sysusers.d/olms.conf"                  "/usr/lib/sysusers.d/olms.conf"                  0644
install_item "${REPO_ROOT}/config/tmpfiles.d/olms.conf"                  "/usr/lib/tmpfiles.d/olms.conf"                  0644
install_item "${REPO_ROOT}/config/realtime/99-olms-realtime.conf"        "/etc/security/limits.d/99-olms-realtime.conf"   0644
install_item "${REPO_ROOT}/config/sysctl.d/99-olms-rt.conf"              "/etc/sysctl.d/99-olms-rt.conf"                  0644
install_item "${REPO_ROOT}/config/udev/99-olms-audio.rules"              "/etc/udev/rules.d/99-olms-audio.rules"          0644
install_item "${REPO_ROOT}/config/udev/99-olms-usb-auth-reset.rules"     "/etc/udev/rules.d/99-olms-usb-auth-reset.rules" 0644
install_item "${REPO_ROOT}/config/systemd/user.conf.d/10-olms-realtime.conf" "/etc/systemd/user.conf.d/10-olms-realtime.conf" 0644
install_item "${REPO_ROOT}/config/systemd/journald.conf.d/10-olms-cap.conf"  "/etc/systemd/journald.conf.d/10-olms-cap.conf"  0644
install_item "${REPO_ROOT}/config/systemd/coredump.conf.d/10-olms-coredump.conf" "/etc/systemd/coredump.conf.d/10-olms-coredump.conf" 0644

# Certified versions & default storage config (never overwrite user-customized storage.conf)
install_item "${REPO_ROOT}/config/certified-versions.env"                "/etc/olms/certified-versions.env"               0644
mkdir -p "${DESTDIR}/etc/olms"
if [[ ! -e "${DESTDIR}/etc/olms/storage.conf" ]]; then
    install -m 0644 "${REPO_ROOT}/config/storage.conf.example" "${DESTDIR}/etc/olms/storage.conf"
fi
if [[ ! -e "${DESTDIR}/etc/olms/webui.conf" ]]; then
    install -m 0644 "${REPO_ROOT}/config/webui.conf.example" "${DESTDIR}/etc/olms/webui.conf"
fi
if [[ ! -e "${DESTDIR}/etc/olms/control-hub.conf" ]]; then
    install -m 0644 "${REPO_ROOT}/config/control-hub.conf.example" "${DESTDIR}/etc/olms/control-hub.conf"
fi
if [[ ! -e "${DESTDIR}/etc/olms/auth.json" ]]; then
    install -m 0644 "${REPO_ROOT}/config/auth.json.example" "${DESTDIR}/etc/olms/auth.json"
fi
if [[ ! -e "${DESTDIR}/etc/olms/media-gateway.conf" ]]; then
    install -m 0644 "${REPO_ROOT}/config/media-gateway.conf.example" "${DESTDIR}/etc/olms/media-gateway.conf"
fi
if [[ ! -e "${DESTDIR}/etc/olms/engine.conf" ]]; then
    install -m 0644 "${REPO_ROOT}/config/engine.conf.example" "${DESTDIR}/etc/olms/engine.conf"
fi
if [[ ! -e "${DESTDIR}/etc/olms/player.conf" ]]; then
    install -m 0644 "${REPO_ROOT}/config/player.conf.example" "${DESTDIR}/etc/olms/player.conf"
fi
if [[ ! -e "${DESTDIR}/etc/olms/network.conf" ]]; then
    install -m 0644 "${REPO_ROOT}/config/network.conf.example" "${DESTDIR}/etc/olms/network.conf"
fi
if [[ ! -e "${DESTDIR}/etc/olms/rack-io.json" ]]; then
    install -m 0644 "${REPO_ROOT}/config/rack-io.json.example" "${DESTDIR}/etc/olms/rack-io.json"
fi
if [[ ! -e "${DESTDIR}/etc/olms/plugin-gui.conf" ]]; then
    install -m 0644 "${REPO_ROOT}/config/plugin-gui.conf.example" "${DESTDIR}/etc/olms/plugin-gui.conf"
fi
mkdir -p "${DESTDIR}/etc/olms/controllers"
for cf in mcu-8ch.json generic-midi-8ch.json diy-osc-monitor.json hid-more-me-example.json hid-footswitch-example.json README.md; do
    if [[ ! -e "${DESTDIR}/etc/olms/controllers/${cf}" ]]; then
        install -m 0644 "${REPO_ROOT}/config/controllers/${cf}" "${DESTDIR}/etc/olms/controllers/${cf}"
    fi
done

# systemd system units
SYSTEMD_UNITS=(
    "olms-audio.slice"
    "olms-engine.slice"
    "olms-prod.target"
    "olms-rt-tuning.service"
    "olms-dma-latency.service"
    "olms-irq-pinning.service"
    "olms-health-guard.service"
    "olms-usb-auth-reset.service"
    "olms-usb-auth-reset@.service"
    "olms-crash-notify@.service"
    "olms-audio-prep.service"
    "olms-jack@.service"
    "olms-engine.service"
    "olms-ardour.service"
    "olms-webui.service"
    "olms-control-hub.service"
    "olms-controllers.service"
    "olms-ableton-link.service"
    "olms-media-gateway.service"
    "olms-player.service"
    "olms-dsp-node.target"
    "olms-dsp-node.service"
    "olms-aoip-bridge.service"
    "olms-aoip-mirror.service"
    "olms-plugin-rack.service"
    "olms-plugin-rack.target"
    "olms-plugin-gui.service"
)
for unit in "${SYSTEMD_UNITS[@]}"; do
    install_item "${REPO_ROOT}/config/systemd/system/${unit}" "/etc/systemd/system/${unit}" 0644
done

# Unified CLI
install_item "${REPO_ROOT}/bin/olms" "/usr/bin/olms" 0755

# Runtime modules under /usr/lib/olms/
LIB_EXEC_FILES=(
    "rt-tuning.sh"
    "cpu-dma-hold.py"
    "irq-pinning.sh"
    "audio-detect.py"
    "audio-prep.sh"
    "jack-start.sh"
    "engine-check.sh"
    "engine-start.sh"
    "ardour-start.sh"
    "health-guard.sh"
    "flight_recorder.py"
    "crash-recorder.sh"
    "usb-auth-reset.py"
    "webui-start.sh"
    "control-hub-start.sh"
    "controller-bridge.py"
    "ableton-link-bridge.py"
    "hid_more_me.py"
    "media-gateway-start.sh"
    "player-start.sh"
    "net-setup.sh"
    "dsp-node-start.sh"
    "aoip-check.sh"
    "aoip-bridge.py"
    "aoip-mirror-check.sh"
    "aoip-mirror.py"
    "plugin-rack-start.sh"
    "clock-select.py"
    "rack-io.py"
    "plugin-gui.py"
    "plugin_gui_xvfb.py"
    "plugin-gui-start.sh"
)
for f in "${LIB_EXEC_FILES[@]}"; do
    install_item "${REPO_ROOT}/lib/olms/${f}" "/usr/lib/olms/${f}" 0755
done
LIB_DATA_FILES=(
    "common.sh"
    "mode-state.sh"
    "webui-bind-guard.cjs"
    "webui-http-bridge.cjs"
    "media-gateway-proxy.cjs"
    "player-bridge.cjs"
)
for f in "${LIB_DATA_FILES[@]}"; do
    install_item "${REPO_ROOT}/lib/olms/${f}" "/usr/lib/olms/${f}" 0644
done
install_item "${REPO_ROOT}/config/systemd/olms-cpu-shield.sh" "/usr/lib/olms/olms-cpu-shield.sh" 0755
if [[ -x "${REPO_ROOT}/src/media-gateway/olms-media-gateway" ]]; then
    install_item "${REPO_ROOT}/src/media-gateway/olms-media-gateway" "/usr/lib/olms/olms-media-gateway" 0755
fi
if [[ -x "${REPO_ROOT}/src/media-player/olms-player" ]]; then
    install_item "${REPO_ROOT}/src/media-player/olms-player" "/usr/lib/olms/olms-player" 0755
fi
if [[ -x "${REPO_ROOT}/src/olms-engine/build-release/olms-engine" ]]; then
    install_item "${REPO_ROOT}/src/olms-engine/build-release/olms-engine" "/usr/lib/olms/olms-engine" 0755
fi
if [[ -x "${REPO_ROOT}/src/olms-engine/build-release/olms-plugin-sandbox" ]]; then
    install_item "${REPO_ROOT}/src/olms-engine/build-release/olms-plugin-sandbox" "/usr/lib/olms/olms-plugin-sandbox" 0755
fi
if [[ -x "${REPO_ROOT}/src/olms-engine/build-release/olms-dsp-node" ]]; then
    install_item "${REPO_ROOT}/src/olms-engine/build-release/olms-dsp-node" "/usr/lib/olms/olms-dsp-node" 0755
fi
if [[ -x "${REPO_ROOT}/src/olms-control-hub/target/release/olms-control-hub" ]]; then
    install_item "${REPO_ROOT}/src/olms-control-hub/target/release/olms-control-hub" "/usr/lib/olms/olms-control-hub" 0755
fi

# Tools under /usr/share/olms/tools/
TOOL_EXEC_FILES=(
    "build-session-template.sh"
    "olms-profile.sh"
    "olms-latency-test.sh"
    "olms-usb-topology.sh"
    "olms-tls-init.sh"
    "olms-sponsor-pack.py"
    "olms-net-check.sh"
    "olms-net-guide.sh"
    "olms-bug-report.sh"
)
for f in "${TOOL_EXEC_FILES[@]}"; do
    install_item "${REPO_ROOT}/tools/${f}" "/usr/share/olms/tools/${f}" 0755
done
install_item "${REPO_ROOT}/tools/generate_olms_session.lua" "/usr/share/olms/tools/generate_olms_session.lua" 0644
install_item "${REPO_ROOT}/tools/olms-auth-validate.py" "/usr/share/olms/tools/olms-auth-validate.py" 0755
install_item "${REPO_ROOT}/tools/olms_qr.py" "/usr/share/olms/tools/olms_qr.py" 0644

DIAG_FILES=(
    "audio_output_diagnostic.sh"
    "jack_connectivity_test.sh"
    "jack_system_reset.sh"
)
for f in "${DIAG_FILES[@]}"; do
    install_item "${REPO_ROOT}/tools/diag/${f}" "/usr/share/olms/tools/diag/${f}" 0755
done

WEBUI_FILES=(
    "olms-diag.json"
    "custom-module.js"
    "olms-auth.js"
    "olms-controllers.js"
    "olms-settings.js"
    "olms-sponsors.js"
    "sponsors-app.html"
    "plugin-gui-wrapper.html"
    "skin-loader.js"
)
for f in "${WEBUI_FILES[@]}"; do
    install_item "${REPO_ROOT}/webui/${f}" "/usr/share/olms/webui/${f}" 0644
done

# Base raw OLMS Web UI theme CSS
if [[ -f "${REPO_ROOT}/webui/theme/olms-default.css" ]]; then
    install_item "${REPO_ROOT}/webui/theme/olms-default.css" "/usr/share/olms/webui/theme/olms-default.css" 0644
fi

# Bundled Founding Angels verified brand assets & raw color CSS skins (GPLv3 §7 carve-out)
FA_SRC="${REPO_ROOT}/assets/founding-angels"
if [[ -d "${FA_SRC}" ]]; then
    for notice_file in NOTICE LICENSE-BRANDS.md; do
        if [[ -f "${FA_SRC}/${notice_file}" ]]; then
            install_item "${FA_SRC}/${notice_file}" "/usr/share/olms/assets/founding-angels/${notice_file}" 0644
        fi
    done
    for subdir in slots skins; do
        if [[ -d "${FA_SRC}/${subdir}" ]]; then
            for asset in "${FA_SRC}/${subdir}"/*; do
                [[ -f "${asset}" ]] || continue
                install_item "${asset}" "/usr/share/olms/assets/founding-angels/${subdir}/$(basename "${asset}")" 0644
            done
        fi
    done
fi

# Least-privilege sudoers allowlist (ALWAYS a regular 0440 file, never a symlink)
if [[ -f "${REPO_ROOT}/config/sudoers.d/olms-webui" ]]; then
    mkdir -p "${DESTDIR}/etc/sudoers.d"
    rm -f "${DESTDIR}/etc/sudoers.d/olms-webui"
    install -m 0440 "${REPO_ROOT}/config/sudoers.d/olms-webui" "${DESTDIR}/etc/sudoers.d/olms-webui"
fi

MODE_LABEL="symlink"
(( COPY_MODE )) && MODE_LABEL="copy"
echo "[OLMS] Installed OLMS Core v2.0 layout (${MODE_LABEL} mode, destdir='${DESTDIR:-/}')."

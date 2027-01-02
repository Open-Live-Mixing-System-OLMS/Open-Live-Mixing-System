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

# Idempotent DIY bootstrap for OLMS Core v2.0.
# - Cleans legacy PoC OS leftovers
# - Installs symlinks, creates 'olms' system user & runtime dirs
# - Never modifies /etc/default/grub and never force-enables boot auto-start

set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
    echo "[OLMS ERROR] Please run as root: sudo ./setup-env.sh" >&2
    exit 1
fi

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

echo "[OLMS] === OLMS Core v2.0 Environment Setup ==="
echo "[OLMS] Repository: ${REPO_ROOT}"

# 1. Clean legacy PoC OS leftovers safely
echo "[OLMS] Cleaning legacy PoC OS leftovers..."
rm -f /etc/security/limits.d/audio.conf
rm -f /etc/security/limits.d/99-realtime.conf
rm -f /etc/security/limits.d/99-realtime.conf.backup.*
rm -f /etc/udev/rules.d/99-jack-sockets.rules
rm -f /etc/udev/rules.d/99-usb-permissions.rules
rm -f /etc/udev/rules.d/99-olms-*.rules
rm -f /etc/systemd/user.conf.d/realtime.conf
rm -f /etc/profile.d/olms-x11.sh
rm -rf /etc/olms/jack

for old_unit in jack.service jack.service.save olms-runtime-permissions.service; do
    if [[ -e "/etc/systemd/system/${old_unit}" ]]; then
        systemctl disable --now "${old_unit}" >/dev/null 2>&1 || true
        rm -f "/etc/systemd/system/${old_unit}"
    fi
done

if [[ -f /etc/rc.local ]] && grep -q "olms-runtime-permissions" /etc/rc.local 2>/dev/null; then
    python3 - <<'EOF_PY'
from pathlib import Path
p = Path("/etc/rc.local")
text = p.read_text(encoding="utf-8")
lines = text.splitlines(True)
out = []
skip_block = False
for line in lines:
    if "OLMS Runtime Permission Manager" in line or "olms-runtime-permissions" in line:
        if "if " in line:
            skip_block = True
        continue
    if skip_block:
        if line.strip() == "fi":
            skip_block = False
        continue
    out.append(line)
p.write_text("".join(out), encoding="utf-8")
EOF_PY
    echo "[OLMS] Removed legacy olms-runtime-permissions block from /etc/rc.local"
fi

# Remove broken ~/.asoundrc symlink for invoking user (never hardcode usernames)
if [[ -n "${SUDO_USER:-}" && "${SUDO_USER}" != "root" ]]; then
    USER_HOME="$(getent passwd "${SUDO_USER}" | cut -d: -f6 || true)"
    if [[ -n "${USER_HOME}" && -L "${USER_HOME}/.asoundrc" && ! -e "${USER_HOME}/.asoundrc" ]]; then
        rm -f "${USER_HOME}/.asoundrc"
        echo "[OLMS] Removed broken symlink: ${USER_HOME}/.asoundrc"
    fi
fi

# 2. Ensure audio & realtime groups exist before sysusers/usermod
getent group audio >/dev/null 2>&1 || groupadd -r audio
getent group realtime >/dev/null 2>&1 || groupadd -r realtime
getent group input >/dev/null 2>&1 || groupadd -r input

# 3. Install OLMS Core v2.0 files (copy mode so system user 'olms' can execute
# them even when the repo lives inside a 0700 home directory)
"${REPO_ROOT}/config/scripts/install-symlinks.sh" --repo-root "${REPO_ROOT}" --copy

# 4. Provision system user 'olms', runtime directories, sysctl, udev, systemd
systemd-sysusers /usr/lib/sysusers.d/olms.conf
# Reconcile pre-existing 'olms' user (systemd-sysusers will not alter existing entries)
OLMS_CUR_HOME="$(getent passwd olms | cut -d: -f6 || true)"
OLMS_CUR_SHELL="$(getent passwd olms | cut -d: -f7 || true)"
if [[ "${OLMS_CUR_HOME}" != "/var/lib/olms" || "${OLMS_CUR_SHELL}" != "/usr/bin/nologin" ]]; then
    usermod -d /var/lib/olms -s /usr/bin/nologin olms
    echo "[OLMS] Updated 'olms' home=${OLMS_CUR_HOME}->/var/lib/olms shell=${OLMS_CUR_SHELL}->/usr/bin/nologin"
fi
if getent group systemd-journal >/dev/null 2>&1; then
    usermod -aG audio,realtime,input,systemd-journal olms
else
    usermod -aG audio,realtime,input olms
fi
systemd-tmpfiles --create /usr/lib/tmpfiles.d/olms.conf
mkdir -p /var/lib/olms/.config/ardour9 /var/lib/olms/.cache/open-stage-control /var/lib/olms/sponsor-pack /var/lib/olms/scenes /var/lib/olms/media /var/lib/olms/playlists /var/lib/olms/multitrack-markers /var/lib/olms/reports/crashes /var/lib/olms/reports/bundles /mnt/olms-rec/media
if [[ -d /usr/share/olms/assets/founding-angels && -x /usr/share/olms/tools/olms-sponsor-pack.py ]]; then
    SP_BUILD_TMP="$(mktemp -d /tmp/olms-sponsor-seed.XXXXXX)"
    if python3 /usr/share/olms/tools/olms-sponsor-pack.py build --source /usr/share/olms/assets/founding-angels --out-dir "${SP_BUILD_TMP}/pack" >/dev/null 2>&1; then
        python3 /usr/share/olms/tools/olms-sponsor-pack.py install "${SP_BUILD_TMP}/pack" --root /var/lib/olms/sponsor-pack --allow-in-show-mode --if-missing-or-newer >/dev/null || true
    else
        echo "[OLMS WARN] Failed to seed default Founding Angels sponsor pack." >&2
    fi
    rm -rf "${SP_BUILD_TMP}"
fi
chown -R olms:audio /var/lib/olms
udevadm control --reload-rules
udevadm trigger --subsystem-match=sound || true
if [[ -f /etc/sudoers.d/olms-webui ]]; then
    chown root:root /etc/sudoers.d/olms-webui
    chmod 0440 /etc/sudoers.d/olms-webui
    if command -v visudo >/dev/null 2>&1; then
        visudo -cf /etc/sudoers.d/olms-webui
    fi
fi
sysctl --system >/dev/null
systemctl daemon-reload
systemctl restart systemd-journald >/dev/null 2>&1 || true
journalctl --rotate >/dev/null 2>&1 || true
journalctl --vacuum-size=50M >/dev/null 2>&1 || true

# 5. Add invoking desktop user (if any) to audio & realtime groups dynamically
if [[ -n "${SUDO_USER:-}" && "${SUDO_USER}" != "root" && "${SUDO_USER}" != "olms" ]]; then
    usermod -aG audio,realtime "${SUDO_USER}"
    echo "[OLMS] Added user '${SUDO_USER}' to groups: audio, realtime (re-login if newly added)."
fi

echo ""
echo "[OLMS] Setup complete."
echo "  - Run verification:  ${REPO_ROOT}/config/scripts/test_complete_system.sh"
echo "  - Probe USB audio:   olms probe-usb --test-jack"
echo "  - Set active tier:   olms set-profile --tier 16 --buffer 64:3"
echo "  - Start headless:    olms prod"
echo "  - Start local mode:  olms local"
echo "  - Start GUI test:    olms test"
echo "  - Optional boot auto-start (DIY opt-in): sudo systemctl enable olms-prod.target"

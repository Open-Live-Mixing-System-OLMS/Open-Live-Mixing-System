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

# OLMS JACK System Reset (v2.0 — clean systemd restart, zero chmod 777)

set -euo pipefail

BACKEND="${1:-alsa}"

run_ctl() {
    if [[ "${EUID}" -eq 0 ]]; then
        systemctl "$@"
    else
        sudo systemctl "$@"
    fi
}

echo "=== OLMS JACK System Reset (backend=${BACKEND}) ==="
run_ctl stop olms-engine.service olms-ardour.service || true
run_ctl stop "olms-jack@*.service" || true
run_ctl start olms-audio-prep.service
run_ctl start "olms-jack@${BACKEND}.service"
JACK_DEFAULT_SERVER=olms JACK_PROMISCUOUS_SERVER=audio jack_wait -s olms -w -t 15
echo "[PASS] olms-jack@${BACKEND}.service is up and ready."

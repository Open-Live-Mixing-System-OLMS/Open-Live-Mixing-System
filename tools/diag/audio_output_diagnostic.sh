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

# OLMS Audio Output Diagnostic (v2.0 — username-agnostic, JACK_PROMISCUOUS_SERVER=audio)

set -euo pipefail

export JACK_DEFAULT_SERVER="olms"
export JACK_PROMISCUOUS_SERVER="audio"
export JACK_NO_START_SERVER="1"

echo "=== OLMS Audio Output Diagnostic ==="
echo "--- ALSA Playback Devices ---"
aplay -l || true
echo ""
echo "--- ALSA Capture Devices ---"
arecord -l || true
echo ""
echo "--- USB Audio Mixer Controls ---"
for card_dir in /proc/asound/card*; do
    [[ -d "${card_dir}" ]] || continue
    card_id="$(basename "${card_dir}" | sed 's/card//')"
    [[ -f "${card_dir}/usbid" ]] || continue
    echo "Card ${card_id} ($(cat "${card_dir}/usbid")):"
    amixer -c "${card_id}" || true
done
echo ""
echo "--- JACK Ports (server=${JACK_DEFAULT_SERVER}) ---"
if jack_lsp >/dev/null 2>&1; then
    jack_lsp -c | head -n 80
else
    echo "JACK server '${JACK_DEFAULT_SERVER}' is not running or inaccessible to $(id -un)."
fi
echo ""
echo "--- OLMS Runtime Status ---"
if [[ -f /run/olms/status.json ]]; then
    cat /run/olms/status.json
else
    echo "/run/olms/status.json not present."
fi

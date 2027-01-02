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

# OLMS JACK Connectivity Diagnostic (v2.0 — JACK_PROMISCUOUS_SERVER=audio, zero chmod 777)

set -euo pipefail

export JACK_DEFAULT_SERVER="olms"
export JACK_PROMISCUOUS_SERVER="audio"
export JACK_NO_START_SERVER="1"

echo "=== OLMS JACK Connectivity Test ==="
echo "User: $(id -un) | Groups: $(id -Gn)"
echo "Server: ${JACK_DEFAULT_SERVER} | Promiscuous: ${JACK_PROMISCUOUS_SERVER}"

if ! id -Gn | tr ' ' '\n' | grep -qx "audio"; then
    echo "[WARN] Current user is not in group 'audio'." >&2
fi

if ! jack_wait -s "${JACK_DEFAULT_SERVER}" -c -t 2 2>/dev/null | grep -qx "running"; then
    echo "[FAIL] JACK server '${JACK_DEFAULT_SERVER}' is not running." >&2
    exit 1
fi

echo "[PASS] JACK server '${JACK_DEFAULT_SERVER}' is reachable."
echo "--- Sample rate / Buffer ---"
jack_samplerate 2>/dev/null || true
jack_bufsize 2>/dev/null || true
echo "--- Port count ---"
echo "Total ports: $(jack_lsp | wc -l)"
echo "System ports:"
jack_lsp system: || true
echo "olms-engine ports ($(jack_lsp olms-engine: 2>/dev/null | wc -l) total, first 30):"
jack_lsp olms-engine: 2>/dev/null | head -n 30 || echo "  (none)"
echo "Ardour ports (first 30):"
jack_lsp ardour: 2>/dev/null | head -n 30 || echo "  (none)"

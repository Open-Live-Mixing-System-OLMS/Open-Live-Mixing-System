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

# systemd ExecCondition helper for two-tier Core 0 mirroring:
#   - primary|standby             : USB-less dsp-node|plugin-rack ONLY (Hot-Standby AoIP)
#   - state-primary|state-standby : master|dsp-node|plugin-rack (Warm-Standby state-only)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${SCRIPT_DIR}/common.sh"

olms_load_network_conf
[[ "${OLMS_NET_AOIP_ACTIVE}" == "1" ]] || exit 1
case "${OLMS_NET_REDUNDANCY_MODE}" in
    primary|standby)
        case "${OLMS_NET_NODE_ROLE}" in
            dsp-node|plugin-rack) exit 0 ;;
            *) exit 1 ;;
        esac
        ;;
    state-primary|state-standby)
        case "${OLMS_NET_NODE_ROLE}" in
            master|dsp-node|plugin-rack) exit 0 ;;
            *) exit 1 ;;
        esac
        ;;
    *) exit 1 ;;
esac

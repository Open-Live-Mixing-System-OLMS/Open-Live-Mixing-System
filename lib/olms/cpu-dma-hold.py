#!/usr/bin/env python3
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

"""Hold /dev/cpu_dma_latency open at 0 us while OLMS audio engine is active."""

import os
import signal
import struct
import sys

DEVICE = "/dev/cpu_dma_latency"
_stop = False


def _handle_stop(_signum, _frame):
    global _stop
    _stop = True


def main() -> int:
    signal.signal(signal.SIGTERM, _handle_stop)
    signal.signal(signal.SIGINT, _handle_stop)

    if not os.path.exists(DEVICE):
        sys.stderr.write(f"[OLMS WARN] {DEVICE} not present; skipping DMA latency lock.\n")
        return 0

    fd = os.open(DEVICE, os.O_RDWR)
    try:
        os.write(fd, struct.pack("<i", 0))
        sys.stdout.write("[OLMS] Holding /dev/cpu_dma_latency = 0 us.\n")
        sys.stdout.flush()
        while not _stop:
            signal.pause()
    finally:
        os.close(fd)
        sys.stdout.write("[OLMS] Released /dev/cpu_dma_latency.\n")
        sys.stdout.flush()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

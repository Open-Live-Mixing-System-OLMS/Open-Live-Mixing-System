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

# OLMS USB Bus Topology Probe (v2.0).
# Maps PCI USB host controllers to attached USB audio & storage devices,
# detecting shared-controller collisions (consumed by X-OLMS wizards in P4-01).

set -euo pipefail

AS_JSON=0
if [[ "${1:-}" == "--json" ]]; then
    AS_JSON=1
fi

python3 - "${AS_JSON}" <<'EOF_PY'
import json
import re
import subprocess
import sys
from pathlib import Path

as_json = sys.argv[1] == "1"


def find_pci_usb_controller(dev_path: Path):
    cur = dev_path.resolve()
    while cur != cur.parent:
        if re.match(r"^[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-9]$", cur.name):
            return cur.name
        cur = cur.parent
    return "unknown"


controllers = {}
try:
    out = subprocess.check_output(["lspci", "-D"], text=True, stderr=subprocess.DEVNULL)
    for line in out.splitlines():
        if re.search(r"USB controller", line, re.IGNORECASE):
            parts = line.split(" ", 1)
            controllers[parts[0]] = {"pci": parts[0], "desc": parts[1] if len(parts) > 1 else "", "audio": [], "storage": []}
except Exception:
    pass

# Map USB audio interfaces via /proc/asound/card*/usbid
for card_dir in sorted(Path("/proc/asound").glob("card*")):
    usbid_file = card_dir / "usbid"
    if not usbid_file.is_file():
        continue
    vid_pid = usbid_file.read_text(encoding="utf-8").strip().lower()
    name = (card_dir / "id").read_text(encoding="utf-8").strip() if (card_dir / "id").is_file() else card_dir.name
    dev_link = card_dir / "device"
    # Fallback lookup through /sys/class/sound
    m = re.match(r"card(\d+)$", card_dir.name)
    pci = "unknown"
    if m:
        sys_card = Path(f"/sys/class/sound/card{m.group(1)}/device")
        if sys_card.exists():
            pci = find_pci_usb_controller(sys_card)
    elif dev_link.exists():
        pci = find_pci_usb_controller(dev_link)
    controllers.setdefault(pci, {"pci": pci, "desc": "USB Host Controller", "audio": [], "storage": []})
    controllers[pci]["audio"].append({"card": card_dir.name, "name": name, "vid_pid": vid_pid})

# Map USB storage block devices via /sys/block
for blk in sorted(Path("/sys/block").iterdir()):
    if blk.name.startswith(("loop", "ram", "zram", "dm-")):
        continue
    dev_path = (blk / "device").resolve() if (blk / "device").exists() else None
    if not dev_path:
        continue
    if "/usb" not in str(dev_path):
        continue
    pci = find_pci_usb_controller(dev_path)
    model = ""
    if (blk / "device/model").is_file():
        model = (blk / "device/model").read_text(encoding="utf-8").strip()
    controllers.setdefault(pci, {"pci": pci, "desc": "USB Host Controller", "audio": [], "storage": []})
    controllers[pci]["storage"].append({"device": f"/dev/{blk.name}", "model": model})

collisions = []
for pci, info in controllers.items():
    if info["audio"] and info["storage"]:
        collisions.append(f"PCI {pci}: USB audio shares controller with USB storage")
    if len(info["audio"]) > 1:
        collisions.append(f"PCI {pci}: multiple USB audio interfaces share controller")

report = {"controllers": list(controllers.values()), "collisions": collisions}

if as_json:
    print(json.dumps(report, indent=2))
else:
    print("=== OLMS USB Host Controller Topology ===")
    for info in controllers.values():
        print(f"Controller {info['pci']}: {info['desc']}")
        if not info["audio"] and not info["storage"]:
            print("  (no USB audio/storage attached)")
        for a in info["audio"]:
            print(f"  [AUDIO]   {a['card']} {a['name']} ({a['vid_pid']})")
        for s in info["storage"]:
            print(f"  [STORAGE] {s['device']} {s['model']}")
    if collisions:
        print("\nWARNINGS:")
        for c in collisions:
            print(f"  - {c}")
    else:
        print("\nNo USB audio/storage controller collisions detected.")
EOF_PY

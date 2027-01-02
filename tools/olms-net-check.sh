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

# OLMS Core v2.0 — Pre-Show Network Doctor (olms net-check).
# Evaluates 6 RT/AoIP network checks and writes structured JSON to /run/olms/network.json
# with overall GREEN / YELLOW / RED status and actionable plain-language remediation.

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

olms_load_network_conf

CLI_NIC=""
CLI_TOPOLOGY=""
CLI_AOIP=""
CLI_PEER=""
CLI_MULTICAST=0
CLI_PTP=""
CLI_PASSIVE=""
CLI_ACTIVE=0
CLI_LAB_100M=""
CLI_OUT="${OLMS_NETWORK_RUN_FILE}"
CLI_JSON=0
CLI_STRICT=0

usage() {
    cat <<USAGE
Usage: olms net-check [options]

Options:
  --nic <iface>          Audio Ethernet NIC to inspect (default: /etc/olms/network.conf)
  --topology <A|B|C|D>   Override stage topology
  --aoip                 Force AoIP checks ON
  --no-aoip              Force AoIP checks OFF
  --peer <host_or_ip>    Run Check #5 active burst RTT/jitter/loss probe against peer
  --multicast            Enable Check #6 multicast/IGMP probe outside Topology D
  --ptp <off|auto|strict>
                         Override PTPv2 verification policy
  --passive              Skip active probes (auto-enabled in SHOW MODE)
  --active               Force active probes even in SHOW MODE
  --lab-allow-100m       Downgrade 100Mb/s Full Duplex from RED to YELLOW (lab only)
  --out <path>           Output JSON path (default: ${OLMS_NETWORK_RUN_FILE})
  --json                 Print JSON only to stdout
  --strict               Exit 1 on YELLOW (always exits 2 on RED)
  -h, --help             Show this help
USAGE
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --nic) CLI_NIC="$2"; shift 2 ;;
        --topology) CLI_TOPOLOGY="${2^^}"; shift 2 ;;
        --aoip) CLI_AOIP="1"; shift ;;
        --no-aoip) CLI_AOIP="0"; shift ;;
        --peer) CLI_PEER="$2"; shift 2 ;;
        --multicast) CLI_MULTICAST=1; shift ;;
        --ptp) CLI_PTP="${2,,}"; shift 2 ;;
        --passive) CLI_PASSIVE="1"; shift ;;
        --active) CLI_ACTIVE=1; shift ;;
        --lab-allow-100m) CLI_LAB_100M="1"; shift ;;
        --out) CLI_OUT="$2"; shift 2 ;;
        --json) CLI_JSON=1; shift ;;
        --strict) CLI_STRICT=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) log_err "Unknown option: $1"; usage; exit 1 ;;
    esac
done

OP_STATE="$(olms_get_status_field op_state show)"
TARGET_TOPO="${CLI_TOPOLOGY:-${OLMS_NET_TOPOLOGY}}"
TARGET_AOIP="${CLI_AOIP:-${OLMS_NET_AOIP_ACTIVE}}"
TARGET_PTP="${CLI_PTP:-${OLMS_NET_PTP_MODE}}"
TARGET_LAB_100M="${CLI_LAB_100M:-${OLMS_NET_LAB_ALLOW_100M}}"
TARGET_NIC="${CLI_NIC:-${OLMS_NET_AUDIO_NIC}}"
if [[ -z "${TARGET_NIC}" && -n "${OLMS_NET_AUDIO_MAC}" ]]; then
    TARGET_NIC="$(olms_resolve_nic_by_mac "${OLMS_NET_AUDIO_MAC}" || true)"
fi
TARGET_CTRL_NIC="${OLMS_NET_CONTROL_NIC}"
if [[ -z "${TARGET_CTRL_NIC}" && -n "${OLMS_NET_CONTROL_MAC}" ]]; then
    TARGET_CTRL_NIC="$(olms_resolve_nic_by_mac "${OLMS_NET_CONTROL_MAC}" || true)"
fi

PASSIVE_MODE=0
if [[ "${CLI_PASSIVE}" == "1" ]]; then
    PASSIVE_MODE=1
elif [[ "${OP_STATE}" == "show" && "${CLI_ACTIVE}" -eq 0 && -z "${CLI_PEER}" && "${CLI_MULTICAST}" -eq 0 ]]; then
    PASSIVE_MODE=1
fi

export OLMS_NC_NIC="${TARGET_NIC}"
export OLMS_NC_CTRL_NIC="${TARGET_CTRL_NIC}"
export OLMS_NC_TOPOLOGY="${TARGET_TOPO}"
export OLMS_NC_AOIP="${TARGET_AOIP}"
export OLMS_NC_PEER="${CLI_PEER}"
export OLMS_NC_MULTICAST="${CLI_MULTICAST}"
export OLMS_NC_PTP="${TARGET_PTP}"
export OLMS_NC_PASSIVE="${PASSIVE_MODE}"
export OLMS_NC_LAB_100M="${TARGET_LAB_100M}"
export OLMS_NC_OP_STATE="${OP_STATE}"
export OLMS_NC_OUT="${CLI_OUT}"
export OLMS_NC_JSON="${CLI_JSON}"
export OLMS_NC_STRICT="${CLI_STRICT}"

python3 - <<'EOF_PY'
import datetime
import grp
import json
import os
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

RANK = {"GREEN": 0, "YELLOW": 1, "RED": 2}

def worst(statuses):
    best = "GREEN"
    for s in statuses:
        if RANK.get(s, 0) > RANK[best]:
            best = s
    return best

def run_cmd(args, timeout=5.0):
    try:
        cp = subprocess.run(
            args,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=timeout,
            check=False,
        )
        return cp.returncode, cp.stdout
    except (FileNotFoundError, subprocess.TimeoutExpired) as exc:
        return -1, str(exc)

def is_wireless(iface):
    if not iface:
        return False
    p = Path(f"/sys/class/net/{iface}")
    if (p / "wireless").exists():
        return True
    ue = p / "uevent"
    if ue.is_file():
        try:
            if "DEVTYPE=wlan" in ue.read_text(encoding="utf-8", errors="ignore"):
                return True
        except OSError:
            pass
    return False

def get_iface_ipv4s(iface):
    rc, out = run_cmd(["ip", "-j", "-4", "addr", "show", "dev", iface])
    ips = []
    if rc == 0 and out.strip():
        try:
            data = json.loads(out)
            for item in data:
                for info in item.get("addr_info", []):
                    if info.get("family") == "inet" and info.get("local"):
                        ips.append((info["local"], int(info.get("prefixlen", 32))))
        except Exception:
            pass
    return ips

def get_default_routes():
    rc, out = run_cmd(["ip", "-j", "-4", "route", "show", "default"])
    routes = []
    if rc == 0 and out.strip():
        try:
            routes = json.loads(out)
        except Exception:
            pass
    return routes

def detect_default_audio_nic():
    for entry in sorted(Path("/sys/class/net").iterdir()):
        name = entry.name
        if name == "lo" or is_wireless(name):
            continue
        if (entry / "bridge").is_dir():
            continue
        try:
            if (entry / "type").read_text().strip() == "1":
                return name
        except OSError:
            continue
    return ""

def parse_cpu_list(spec):
    cpus = set()
    for part in spec.strip().split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            a, b = part.split("-", 1)
            cpus.update(range(int(a), int(b) + 1))
        else:
            cpus.add(int(part))
    return cpus

def get_irq_cpu_target():
    ncpu = os.cpu_count() or 1
    if ncpu >= 3:
        return 1
    return 0

def get_rt_audio_cpus():
    ncpu = os.cpu_count() or 1
    if ncpu >= 3:
        return set(range(2, ncpu))
    return set()

def check_link(nic, aoip, lab_allow_100m):
    if not nic or not Path(f"/sys/class/net/{nic}").is_dir():
        return {
            "id": "link_speed_duplex",
            "name": "Physical Link Speed & Duplex",
            "status": "RED" if aoip else "YELLOW",
            "summary": f"Audio NIC '{nic or '<unset>'}' not found.",
            "remediation": "Assign a wired Ethernet NIC with 'olms net-setup --audio-nic <iface>'.",
            "details": {"nic": nic},
        }
    rc, out = run_cmd(["ethtool", nic])
    if rc != 0:
        return {
            "id": "link_speed_duplex",
            "name": "Physical Link Speed & Duplex",
            "status": "YELLOW",
            "summary": f"Could not query link via ethtool on {nic}.",
            "remediation": "Ensure 'ethtool' is installed and NIC driver supports link reporting.",
            "details": {"nic": nic, "raw": out.strip()},
        }
    m_speed = re.search(r"Speed:\s*(\d+)Mb/s", out)
    m_dup = re.search(r"Duplex:\s*(\S+)", out)
    m_auto = re.search(r"Auto-negotiation:\s*(\S+)", out)
    m_link = re.search(r"Link detected:\s*(\S+)", out)
    speed = int(m_speed.group(1)) if m_speed else 0
    duplex = m_dup.group(1) if m_dup else "Unknown"
    autoneg = m_auto.group(1).lower() if m_auto else "unknown"
    link = m_link.group(1).lower() if m_link else "no"
    details = {"nic": nic, "speed_mbps": speed, "duplex": duplex, "autoneg": autoneg, "link": link}

    if link != "yes":
        return {
            "id": "link_speed_duplex",
            "name": "Physical Link Speed & Duplex",
            "status": "RED" if aoip else "YELLOW",
            "summary": f"No Ethernet link detected on {nic}.",
            "remediation": "Check the Ethernet cable and confirm the peer PC or switch is powered on.",
            "details": details,
        }
    if duplex.lower() != "full" or speed < 100:
        return {
            "id": "link_speed_duplex",
            "name": "Physical Link Speed & Duplex",
            "status": "RED",
            "summary": f"Degraded link on {nic}: {speed}Mb/s {duplex}.",
            "remediation": "Replace damaged cable/patch panel with Cat5e/Cat6 Gigabit cable.",
            "details": details,
        }
    if speed < 1000:
        if lab_allow_100m:
            return {
                "id": "link_speed_duplex",
                "name": "Physical Link Speed & Duplex",
                "status": "YELLOW",
                "summary": f"{nic} running at {speed}Mb/s Full Duplex (lab override active).",
                "remediation": "100Mb/s is allowed for lab logic tests only; use Gigabit (1000Mb/s) on stage.",
                "details": details,
            }
        return {
            "id": "link_speed_duplex",
            "name": "Physical Link Speed & Duplex",
            "status": "RED",
            "summary": f"{nic} negotiated only {speed}Mb/s Full Duplex (requires 1000Mb/s).",
            "remediation": "Replace the Ethernet cable or switch port — 100Mb/s is unsafe for live AoIP.",
            "details": details,
        }
    if autoneg != "on":
        return {
            "id": "link_speed_duplex",
            "name": "Physical Link Speed & Duplex",
            "status": "YELLOW",
            "summary": f"{nic} is {speed}Mb/s Full Duplex but auto-negotiation is '{autoneg}'.",
            "remediation": "Enable auto-negotiation (IEEE 802.3 Gigabit requires autoneg).",
            "details": details,
        }
    return {
        "id": "link_speed_duplex",
        "name": "Physical Link Speed & Duplex",
        "status": "GREEN",
        "summary": f"{nic} linked at {speed}Mb/s Full Duplex (autoneg on).",
        "remediation": "",
        "details": details,
    }

def check_eee_and_flow_control(nic, aoip):
    if not nic or not Path(f"/sys/class/net/{nic}").is_dir():
        return {
            "id": "eee_and_flow_control",
            "name": "EEE (802.3az) & Flow Control (802.3x)",
            "status": "YELLOW",
            "summary": "Skipped (no valid audio NIC).",
            "remediation": "Specify --audio-nic <iface>.",
            "details": {},
        }
    statuses = []
    notes = []
    remediations = []
    details = {"nic": nic}

    # EEE check
    rc_e, out_e = run_cmd(["ethtool", "--show-eee", nic])
    if rc_e != 0:
        statuses.append("YELLOW")
        notes.append("EEE status unavailable from driver")
        remediations.append("Verify manually that Energy Efficient Ethernet is disabled on NIC and switch.")
        details["eee_supported"] = False
    else:
        m_st = re.search(r"EEE status:\s*(.+)", out_e)
        eee_state = m_st.group(1).strip() if m_st else "unknown"
        partner_section = ""
        if "Link partner advertised EEE link modes:" in out_e:
            partner_section = out_e.split("Link partner advertised EEE link modes:", 1)[1]
        partner_eee = bool(re.search(r"\b(100|1000|2500|5000|10000)base", partner_section))
        details["eee_status"] = eee_state
        details["eee_partner_advertised"] = partner_eee
        if "enabled" in eee_state.lower():
            statuses.append("RED" if aoip else "YELLOW")
            notes.append(f"local EEE is '{eee_state}'")
            remediations.append(f"Disable local EEE: sudo ethtool --set-eee {nic} eee off (or run olms net-setup --apply).")
        elif partner_eee:
            statuses.append("YELLOW")
            notes.append("local EEE off, but link partner still advertises EEE")
            remediations.append("Disable EEE on the peer PC or managed switch port too.")
        else:
            notes.append("EEE off (local & partner)")

    # Flow control (802.3x) check
    rc_p, out_p = run_cmd(["ethtool", "-a", nic])
    if rc_p != 0:
        statuses.append("YELLOW")
        notes.append("Flow Control status unavailable from driver")
        details["flow_control_supported"] = False
    else:
        rx_m = re.search(r"^RX:\s*(\S+)", out_p, re.M)
        tx_m = re.search(r"^TX:\s*(\S+)", out_p, re.M)
        rx_neg_m = re.search(r"^RX negotiated:\s*(\S+)", out_p, re.M)
        tx_neg_m = re.search(r"^TX negotiated:\s*(\S+)", out_p, re.M)
        rx = rx_m.group(1).lower() if rx_m else "unknown"
        tx = tx_m.group(1).lower() if tx_m else "unknown"
        rx_neg = rx_neg_m.group(1).lower() if rx_neg_m else rx
        tx_neg = tx_neg_m.group(1).lower() if tx_neg_m else tx
        details["flow_control"] = {"rx": rx, "tx": tx, "rx_negotiated": rx_neg, "tx_negotiated": tx_neg}
        if aoip and (rx == "on" or tx == "on" or rx_neg == "on" or tx_neg == "on"):
            statuses.append("RED")
            notes.append(f"802.3x Flow Control active (RX={rx}/neg={rx_neg}, TX={tx}/neg={tx_neg})")
            remediations.append(f"Disable Flow Control: sudo ethtool -A {nic} autoneg off rx off tx off (and on peer/switch).")
        elif rx == "on" or tx == "on":
            statuses.append("YELLOW")
            notes.append(f"Flow Control on (RX={rx}, TX={tx})")
        else:
            notes.append("Flow Control off")

    return {
        "id": "eee_and_flow_control",
        "name": "EEE (802.3az) & Flow Control (802.3x)",
        "status": worst(statuses),
        "summary": "; ".join(notes),
        "remediation": " ".join(remediations),
        "details": details,
    }

def check_irq_and_ptp(nic, aoip, topo, ptp_mode):
    if not nic or not Path(f"/sys/class/net/{nic}").is_dir():
        return {
            "id": "irq_affinity_and_ptp",
            "name": "NIC IRQ Affinity & PTPv2 Readiness",
            "status": "YELLOW",
            "summary": "Skipped (no valid audio NIC).",
            "remediation": "Specify --audio-nic <iface>.",
            "details": {},
        }
    statuses = []
    notes = []
    remediations = []
    irq_cpu = get_irq_cpu_target()
    rt_cpus = get_rt_audio_cpus()
    irqs = []
    try:
        for line in Path("/proc/interrupts").read_text(encoding="utf-8", errors="ignore").splitlines():
            if re.search(rf"(^|[\s_-]){re.escape(nic)}([\s-]|$)", line):
                irq_num = line.split(":", 1)[0].strip()
                if irq_num.isdigit():
                    aff_path = Path(f"/proc/irq/{irq_num}/smp_affinity_list")
                    aff = aff_path.read_text().strip() if aff_path.is_file() else "unknown"
                    cpus = parse_cpu_list(aff) if aff != "unknown" else set()
                    irqs.append({"irq": int(irq_num), "affinity": aff, "cpus": sorted(cpus)})
    except OSError:
        pass

    details = {"nic": nic, "target_irq_cpu": irq_cpu, "rt_audio_cpus": sorted(rt_cpus), "irqs": irqs}
    if not irqs:
        statuses.append("YELLOW")
        notes.append(f"No dedicated IRQ line matched '{nic}'")
    else:
        bad_rt = [i for i in irqs if set(i["cpus"]) & rt_cpus]
        unpinned = [i for i in irqs if i["cpus"] != [irq_cpu]]
        if aoip and bad_rt:
            statuses.append("RED")
            notes.append(f"IRQ {[i['irq'] for i in bad_rt]} allowed on RT audio cores {sorted(rt_cpus)}")
            remediations.append("Run 'sudo olms net-setup --apply' or pin NIC IRQ to Core 1 via irq-pinning.sh.")
        elif aoip and unpinned:
            statuses.append("YELLOW")
            notes.append(f"IRQ {[i['irq'] for i in unpinned]} not exclusively pinned to Core {irq_cpu}")
            remediations.append(f"Pin NIC IRQ to Core {irq_cpu} via 'sudo olms net-setup --apply'.")
        else:
            notes.append(f"IRQ {[i['irq'] for i in irqs]} pinned to Core {irq_cpu}")

    # PTP hardware timestamping check
    rc_t, out_t = run_cmd(["ethtool", "-T", nic])
    hw_tx = "SOF_TIMESTAMPING_TX_HARDWARE" in out_t if rc_t == 0 else False
    hw_rx = "SOF_TIMESTAMPING_RX_HARDWARE" in out_t if rc_t == 0 else False
    sw_tx = "SOF_TIMESTAMPING_TX_SOFTWARE" in out_t if rc_t == 0 else False
    sw_rx = "SOF_TIMESTAMPING_RX_SOFTWARE" in out_t if rc_t == 0 else False
    m_phc = re.search(r"PTP Hardware Clock:\s*(\S+)", out_t) if rc_t == 0 else None
    phc = m_phc.group(1) if m_phc else "none"
    hw_ptp = hw_tx and hw_rx and phc.lower() != "none"
    details["ptp"] = {
        "hw_ptp": hw_ptp,
        "hw_tx": hw_tx,
        "hw_rx": hw_rx,
        "sw_ptp": sw_tx and sw_rx,
        "phc": phc,
        "mode": ptp_mode,
    }

    if ptp_mode != "off" and (topo == "D" or ptp_mode == "strict"):
        if hw_ptp:
            notes.append(f"HW PTP ready (PHC={phc})")
            # Check pmc lock if ptp4l is running
            rc_p, out_p = run_cmd(["pgrep", "-x", "ptp4l"])
            if rc_p == 0 and shutil.which("pmc"):
                rc_pmc, out_pmc = run_cmd(["pmc", "-u", "-b", "0", "GET PORT_DATA_SET"], timeout=3.0)
                if rc_pmc == 0 and ("SLAVE" in out_pmc or "MASTER" in out_pmc):
                    notes.append("ptp4l active")
                else:
                    statuses.append("RED" if ptp_mode == "strict" else "YELLOW")
                    notes.append("ptp4l running but lock state unconfirmed")
                    remediations.append("Verify PTPv2 Grandmaster reachability and 'pmc -u -b 0 GET PORT_DATA_SET'.")
            elif ptp_mode == "strict":
                statuses.append("RED")
                notes.append("ptp4l not running in strict PTP mode")
                remediations.append("Start ptp4l/phc2sys before enabling strict AES67 mode.")
        else:
            if ptp_mode == "strict":
                statuses.append("RED")
                notes.append("SW-only PTP (missing HW PHC timestamping) in strict mode")
                remediations.append("Use an IEEE 1588 HW-timestamping NIC (e.g. Intel i210/i225) for strict AES67.")
            else:
                statuses.append("YELLOW")
                notes.append("Software PTP only (OK for lab/NetJACK2, warn for stage AES67)")
                remediations.append("For stage AES67/Dante subnets, prefer an Intel i210/i225 NIC with HW PTP.")
    else:
        notes.append("HW PTP" if hw_ptp else "SW PTP (not required for NetJACK2/non-AES67)")

    return {
        "id": "irq_affinity_and_ptp",
        "name": "NIC IRQ Affinity & PTPv2 Readiness",
        "status": worst(statuses),
        "summary": "; ".join(notes),
        "remediation": " ".join(remediations),
        "details": details,
    }

def check_ip_ports_isolation(nic, ctrl_nic, aoip, topo):
    statuses = []
    notes = []
    remediations = []
    details = {"nic": nic, "control_nic": ctrl_nic}

    if not nic or not Path(f"/sys/class/net/{nic}").is_dir():
        return {
            "id": "ip_ports_isolation",
            "name": "IP, Ports & Audio/Wi-Fi Isolation",
            "status": "RED" if aoip else "YELLOW",
            "summary": "Audio NIC missing or unassigned.",
            "remediation": "Run 'olms net-setup --audio-nic <iface>'.",
            "details": details,
        }

    if is_wireless(nic):
        statuses.append("RED")
        notes.append(f"Audio NIC '{nic}' is a Wi-Fi interface")
        remediations.append("Never run AoIP over Wi-Fi; assign a wired Gigabit Ethernet NIC.")

    # Bridge check against wireless
    master_link = Path(f"/sys/class/net/{nic}/master")
    if master_link.is_symlink():
        br = master_link.resolve().name
        brif = Path(f"/sys/class/net/{br}/brif")
        if brif.is_dir():
            wlan_members = [m.name for m in brif.iterdir() if is_wireless(m.name)]
            if wlan_members:
                statuses.append("RED")
                notes.append(f"{nic} shares bridge '{br}' with Wi-Fi {wlan_members}")
                remediations.append("Remove the bridge between Audio Ethernet and Wi-Fi control interfaces.")

    ips = get_iface_ipv4s(nic)
    details["audio_ipv4"] = [f"{ip}/{p}" for ip, p in ips]
    if aoip and not ips:
        statuses.append("RED")
        notes.append(f"No IPv4 address assigned on {nic}")
        remediations.append("Run 'sudo olms net-setup --apply' (IPv4LL) or '--emergency-direct'.")
    elif ips:
        notes.append(f"IPv4 {ips[0][0]}/{ips[0][1]}")

    # Check subnet overlap with control NIC
    if ctrl_nic and ctrl_nic != nic and Path(f"/sys/class/net/{ctrl_nic}").is_dir():
        import ipaddress
        c_ips = get_iface_ipv4s(ctrl_nic)
        details["control_ipv4"] = [f"{ip}/{p}" for ip, p in c_ips]
        for a_ip, a_pref in ips:
            a_net = ipaddress.ip_network(f"{a_ip}/{a_pref}", strict=False)
            for c_ip, c_pref in c_ips:
                c_net = ipaddress.ip_network(f"{c_ip}/{c_pref}", strict=False)
                if a_net.overlaps(c_net):
                    statuses.append("RED")
                    notes.append(f"Subnet overlap between audio ({a_net}) and control ({c_net})")
                    remediations.append("Use distinct non-overlapping subnets for Audio and Control/Wi-Fi.")

    # Check conflicting default gateway on isolated audio link
    def_routes = get_default_routes()
    audio_gw = [r.get("gateway") for r in def_routes if r.get("dev") == nic]
    details["audio_default_gateways"] = audio_gw
    if aoip and audio_gw and topo in ("B", "C"):
        statuses.append("YELLOW")
        notes.append(f"Default gateway {audio_gw} attached to isolated audio NIC {nic}")
        remediations.append("Remove default gateway on isolated Audio NIC (expected for zero-router Topology B/C).")

    # Check Avahi & nss-mdns
    rc_av, out_av = run_cmd(["systemctl", "is-active", "avahi-daemon.service"])
    avahi_active = (rc_av == 0 and out_av.strip() == "active")
    nss_mdns = False
    try:
        for line in Path("/etc/nsswitch.conf").read_text(encoding="utf-8", errors="ignore").splitlines():
            if line.strip().startswith("hosts:") and "mdns" in line:
                nss_mdns = True
    except OSError:
        pass
    details["avahi_active"] = avahi_active
    details["nss_mdns"] = nss_mdns
    if aoip and not avahi_active:
        statuses.append("YELLOW")
        notes.append("avahi-daemon not active")
        remediations.append("Enable Avahi for zero-conf node discovery: sudo systemctl enable --now avahi-daemon.")
    if aoip and not nss_mdns:
        statuses.append("YELLOW")
        notes.append("nss-mdns missing from /etc/nsswitch.conf")
        remediations.append("Install nss-mdns and enable 'mdns_minimal [NOTFOUND=return]' in /etc/nsswitch.conf.")

    # Check key OLMS ports in use
    olms_ports = {5353: "mDNS", 19000: "NetJACK2", 319: "PTP-evt", 320: "PTP-gen", 9875: "SAP", 5004: "RTP", 8090: "ControlHub-WS", 8091: "ControlHub-OSC"}
    rc_ss, out_ss = run_cmd(["ss", "-H", "-tulnp"])
    in_use = {}
    if rc_ss == 0:
        for line in out_ss.splitlines():
            parts = line.split()
            if len(parts) < 5:
                continue
            local = parts[4]
            m = re.search(r":(\d+)$", local)
            if m:
                port = int(m.group(1))
                if port in olms_ports:
                    in_use[str(port)] = olms_ports[port]
    details["observed_ports"] = in_use
    if in_use:
        notes.append("active ports: " + ", ".join(f"{p}({n})" for p, n in sorted(in_use.items(), key=lambda kv: int(kv[0]))))

    return {
        "id": "ip_ports_isolation",
        "name": "IP, Ports & Audio/Wi-Fi Isolation",
        "status": worst(statuses),
        "summary": "; ".join(notes),
        "remediation": " ".join(remediations),
        "details": details,
    }

def check_peer_burst(peer, topo, passive):
    if passive:
        return {
            "id": "peer_burst_probe",
            "name": "Active Peer Burst Test (RTT / Jitter / Loss)",
            "status": "GREEN",
            "summary": "Skipped in passive mode (SHOW MODE safe).",
            "remediation": "",
            "details": {"skipped": True, "reason": "passive"},
        }
    if not peer:
        return {
            "id": "peer_burst_probe",
            "name": "Active Peer Burst Test (RTT / Jitter / Loss)",
            "status": "GREEN",
            "summary": "Skipped (no --peer target specified).",
            "remediation": "",
            "details": {"skipped": True, "reason": "no_peer"},
        }
    if os.geteuid() == 0:
        count, interval = 30, 0.02
    else:
        count, interval = 15, 0.2
    rc, out = run_cmd(["ping", "-n", "-c", str(count), "-i", str(interval), "-W", "1", peer], timeout=12.0)
    rtts = [float(m.group(1)) for m in re.finditer(r"time=([0-9.]+)\s*ms", out)]
    m_loss = re.search(r"([0-9.]+)%\s*packet loss", out)
    loss_pct = float(m_loss.group(1)) if m_loss else 100.0
    if not rtts:
        return {
            "id": "peer_burst_probe",
            "name": "Active Peer Burst Test (RTT / Jitter / Loss)",
            "status": "RED",
            "summary": f"Peer {peer} unreachable (100% loss).",
            "remediation": "Verify peer IP/link, cable integrity, and firewall ICMP rules.",
            "details": {"peer": peer, "loss_pct": loss_pct, "samples": 0},
        }
    s_rtts = sorted(rtts)
    p99_idx = min(len(s_rtts) - 1, int(round(0.99 * (len(s_rtts) - 1))))
    rtt_min = s_rtts[0]
    rtt_avg = sum(rtts) / len(rtts)
    rtt_p99 = s_rtts[p99_idx]
    rtt_max = s_rtts[-1]
    jitters = [abs(rtts[i] - rtts[i - 1]) for i in range(1, len(rtts))]
    if jitters:
        s_jit = sorted(jitters)
        j_p99_idx = min(len(s_jit) - 1, int(round(0.99 * (len(s_jit) - 1))))
        jit_p99 = s_jit[j_p99_idx]
        jit_max = s_jit[-1]
    else:
        jit_p99 = 0.0
        jit_max = 0.0
    details = {
        "peer": peer,
        "samples": len(rtts),
        "interval_s": interval,
        "loss_pct": round(loss_pct, 2),
        "rtt_min_ms": round(rtt_min, 3),
        "rtt_avg_ms": round(rtt_avg, 3),
        "rtt_p99_ms": round(rtt_p99, 3),
        "rtt_max_ms": round(rtt_max, 3),
        "jitter_p99_ms": round(jit_p99, 3),
        "jitter_max_ms": round(jit_max, 3),
    }
    rtt_thresh = 0.5 if topo == "B" else 1.0
    if loss_pct > 0.0 or rtt_max > 5.0:
        return {
            "id": "peer_burst_probe",
            "name": "Active Peer Burst Test (RTT / Jitter / Loss)",
            "status": "RED",
            "summary": f"Peer {peer}: loss={loss_pct:.1f}%, avg={rtt_avg:.3f} ms, max={rtt_max:.3f} ms, jitter_max={jit_max:.3f} ms",
            "remediation": "Inspect cabling, switch load, powerline/Wi-Fi adapters, or NIC errors.",
            "details": details,
        }
    if jit_max > 1.0 or rtt_avg > rtt_thresh:
        return {
            "id": "peer_burst_probe",
            "name": "Active Peer Burst Test (RTT / Jitter / Loss)",
            "status": "YELLOW",
            "summary": f"Elevated latency/jitter to {peer}: avg={rtt_avg:.3f} ms, p99={rtt_p99:.3f} ms, max={rtt_max:.3f} ms, jitter_max={jit_max:.3f} ms",
            "remediation": "Check EEE on peer/switch, cable quality, or avoid shared/noisy switches.",
            "details": details,
        }
    return {
        "id": "peer_burst_probe",
        "name": "Active Peer Burst Test (RTT / Jitter / Loss)",
        "status": "GREEN",
        "summary": f"Peer {peer}: 0% loss, avg={rtt_avg:.3f} ms, p99={rtt_p99:.3f} ms, max={rtt_max:.3f} ms, jitter_max={jit_max:.3f} ms",
        "remediation": "",
        "details": details,
    }

def check_multicast_igmp(nic, ctrl_nic, topo, force_mcast, passive):
    if topo != "D" and not force_mcast:
        return {
            "id": "multicast_igmp_probe",
            "name": "Multicast & IGMP Snooping / Querier",
            "status": "GREEN",
            "summary": f"Skipped (not required for Topology {topo}).",
            "remediation": "",
            "details": {"skipped": True},
        }
    if passive:
        return {
            "id": "multicast_igmp_probe",
            "name": "Multicast & IGMP Snooping / Querier",
            "status": "GREEN",
            "summary": "Skipped in passive mode (SHOW MODE safe).",
            "remediation": "",
            "details": {"skipped": True, "reason": "passive"},
        }
    if not nic or not Path(f"/sys/class/net/{nic}").is_dir():
        return {
            "id": "multicast_igmp_probe",
            "name": "Multicast & IGMP Snooping / Querier",
            "status": "RED",
            "summary": "Audio NIC unavailable for multicast probe.",
            "remediation": "Assign a wired Gigabit Ethernet NIC first.",
            "details": {},
        }
    statuses = []
    notes = []
    remediations = []
    details = {"nic": nic, "sap_group": "239.255.255.255", "sap_port": 9875}
    flags_val = 0
    try:
        flags_val = int((Path(f"/sys/class/net/{nic}/flags").read_text().strip()), 16)
    except Exception:
        pass
    mcast_flag = bool(flags_val & 0x1000)  # IFF_MULTICAST
    details["nic_multicast_flag"] = mcast_flag
    if not mcast_flag:
        statuses.append("RED")
        notes.append(f"MULTICAST flag disabled on {nic}")
        remediations.append(f"Enable multicast: sudo ip link set {nic} multicast on.")

    ips = get_iface_ipv4s(nic)
    if not ips:
        statuses.append("RED")
        notes.append("No IPv4 address for multicast join")
        return {
            "id": "multicast_igmp_probe",
            "name": "Multicast & IGMP Snooping / Querier",
            "status": worst(statuses),
            "summary": "; ".join(notes),
            "remediation": "Assign an IPv4 address to audio NIC before testing multicast.",
            "details": details,
        }

    local_ip = ips[0][0]
    sap_packets = 0
    igmp_joined = False
    sock = None
    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind(("0.0.0.0", 9875))
        mreq = socket.inet_aton("239.255.255.255") + socket.inet_aton(local_ip)
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
        igmp_joined = True
        deadline = time.monotonic() + 1.5
        while time.monotonic() < deadline:
            rem = max(0.05, deadline - time.monotonic())
            r, _, _ = select.select([sock], [], [], rem)
            if r:
                sock.recvfrom(2048)
                sap_packets += 1
    except OSError as exc:
        statuses.append("YELLOW")
        notes.append(f"Multicast bind/join note: {exc}")
    finally:
        if sock is not None:
            sock.close()

    # Read /proc/net/igmp querier version hint
    igmp_text = ""
    try:
        igmp_text = Path("/proc/net/igmp").read_text(encoding="utf-8", errors="ignore")
    except OSError:
        pass
    querier_seen = bool(re.search(rf"\b{re.escape(nic)}\b.*:\s+V[123]", igmp_text))
    details["igmp_joined"] = igmp_joined
    details["sap_packets_seen"] = sap_packets
    details["igmp_querier_hint"] = querier_seen

    if igmp_joined:
        notes.append("SAP multicast join OK (239.255.255.255:9875)")
    if sap_packets > 0:
        notes.append(f"received {sap_packets} SAP packet(s)")
    else:
        statuses.append("YELLOW")
        notes.append("no IGMP Querier/SAP traffic observed in 1.5s probe (~4-min dropout risk on snooped VLANs)")
        remediations.append("On managed AES67/Dante switches, verify IGMP Snooping v2/v3 AND IGMP Querier are both ON.")

    if ctrl_nic and is_wireless(ctrl_nic):
        rc_r, out_r = run_cmd(["ip", "route", "show", "224.0.0.0/4"])
        if rc_r == 0 and ctrl_nic in out_r:
            statuses.append("RED")
            notes.append(f"Multicast route points to Wi-Fi interface {ctrl_nic}")
            remediations.append("Keep multicast AoIP routes strictly on the wired Audio NIC.")

    return {
        "id": "multicast_igmp_probe",
        "name": "Multicast & IGMP Snooping / Querier",
        "status": worst(statuses),
        "summary": "; ".join(notes),
        "remediation": " ".join(remediations),
        "details": details,
    }

def main():
    nic = os.environ.get("OLMS_NC_NIC", "").strip()
    if not nic:
        nic = detect_default_audio_nic()
    ctrl_nic = os.environ.get("OLMS_NC_CTRL_NIC", "").strip()
    topo = os.environ.get("OLMS_NC_TOPOLOGY", "A").strip().upper()
    aoip = os.environ.get("OLMS_NC_AOIP", "0") == "1"
    peer = os.environ.get("OLMS_NC_PEER", "").strip()
    force_mcast = os.environ.get("OLMS_NC_MULTICAST", "0") == "1"
    ptp_mode = os.environ.get("OLMS_NC_PTP", "auto").strip().lower()
    passive = os.environ.get("OLMS_NC_PASSIVE", "0") == "1"
    lab_100m = os.environ.get("OLMS_NC_LAB_100M", "0") == "1"
    op_state = os.environ.get("OLMS_NC_OP_STATE", "show")
    out_path = Path(os.environ.get("OLMS_NC_OUT", "/run/olms/network.json"))
    json_only = os.environ.get("OLMS_NC_JSON", "0") == "1"
    strict = os.environ.get("OLMS_NC_STRICT", "0") == "1"

    checks = [
        check_link(nic, aoip, lab_100m),
        check_eee_and_flow_control(nic, aoip),
        check_irq_and_ptp(nic, aoip, topo, ptp_mode),
        check_ip_ports_isolation(nic, ctrl_nic, aoip, topo),
        check_peer_burst(peer, topo, passive),
        check_multicast_igmp(nic, ctrl_nic, topo, force_mcast, passive),
    ]
    overall = worst([c["status"] for c in checks])
    remediations = [c["remediation"] for c in checks if c.get("remediation")]

    report = {
        "status": overall,
        "timestamp": datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="seconds"),
        "hostname": socket.gethostname(),
        "topology": topo,
        "aoip_active": aoip,
        "audio_nic": nic,
        "control_nic": ctrl_nic,
        "op_state": op_state,
        "passive_mode": passive,
        "lab_allow_100m": lab_100m,
        "checks": checks,
        "summary_remediations": remediations,
    }

    # Atomic write
    try:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp_name = tempfile.mkstemp(dir=str(out_path.parent), prefix=f".{out_path.name}.")
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(report, fh, indent=2)
            fh.write("\n")
        os.chmod(tmp_name, 0o664)
        if os.geteuid() == 0:
            try:
                audio_gid = grp.getgrnam("audio").gr_gid
                os.chown(tmp_name, -1, audio_gid)
            except (KeyError, OSError):
                pass
        os.replace(tmp_name, out_path)
    except PermissionError:
        sys.stderr.write(f"[OLMS WARN] Cannot write {out_path} (permission denied; run with sudo or --out /tmp/...).\n")

    if json_only:
        print(json.dumps(report, indent=2))
    else:
        print(f"=== OLMS Network Doctor: [{overall}] ===")
        print(f"  host={report['hostname']}  nic={nic or '<none>'}  topology={topo}  aoip={aoip}  passive={passive}")
        for idx, c in enumerate(checks, 1):
            print(f"  {idx}. [{c['status']:6s}] {c['name']}: {c['summary']}")
            if c.get("remediation"):
                print(f"     -> Fix: {c['remediation']}")
        print(f"  report: {out_path}")

    if overall == "RED":
        sys.exit(2)
    if overall == "YELLOW" and strict:
        sys.exit(1)
    sys.exit(0)

if __name__ == "__main__":
    main()
EOF_PY

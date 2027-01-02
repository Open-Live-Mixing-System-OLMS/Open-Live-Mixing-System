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

"""Headless OLMS AoIP Auto-Patcher, Dual-Profile Bridge & 1 Hz Telemetry (Core 0).

Implements ADR-015 hybrid OLMS<->OLMS transport:
  - Profile 1 (netjack2): USB-less --dsp-node remote insert workers (2.67 ms @ 64/-l 1)
  - Profile 2 (zita-njbridge): Local-audio stagebox Slaves (~8.19 ms @ --buff 4, Mix-Minus)
  - Local multi-USB zita-ajbridge (-Q 48) strictly confined to non-dsp-node local USB cards
  - 1 Hz UDP telemetry aggregated atomically to /run/olms/nodes.json

Pitfall compliance (ADR-015 §4):
  - Never passes `-s <server>` to JACK CLI tools (uses JACK_DEFAULT_SERVER=olms env var).
  - Always uses explicit unicast IPv4 addresses discovered via Avahi (_olms._tcp).
"""

import collections
import fcntl
import json
import os
import re
import shlex
import signal
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple

JACK_SERVER = os.environ.get("JACK_DEFAULT_SERVER", "olms")
JACK_ENV = dict(os.environ)
JACK_ENV["JACK_DEFAULT_SERVER"] = JACK_SERVER
if "JACK_PROMISCUOUS_SERVER" in os.environ:
    JACK_ENV["JACK_PROMISCUOUS_SERVER"] = os.environ["JACK_PROMISCUOUS_SERVER"]
JACK_ENV["JACK_NO_AUDIO_RESERVATION"] = "1"

OSC_HOST = "127.0.0.1"
OSC_PORT = int(os.environ.get("OLMS_OSC_PORT", "3819"))
NODES_FILE = Path(os.environ.get("OLMS_NODES_FILE", "/run/olms/nodes.json"))
NETWORK_CONF = Path(os.environ.get("OLMS_NETWORK_CONF", "/etc/olms/network.conf"))
DSP_NODE_STATUS = Path("/run/olms/dsp-node.json")
MIRROR_STATUS = Path(os.environ.get("OLMS_MIRROR_STATUS_FILE", "/run/olms/mirror.json"))

SPEED_OF_SOUND_M_PER_MS = 0.340  # 340 m/s -> 0.340 m/ms
RATIO_RE = re.compile(r"ratio[:=\s]+([0-9]+\.[0-9]+)", re.IGNORECASE)

g_stop = False


def compute_rt_cpus() -> Set[int]:
    """Match olms-cpu-shield.sh: Core 2+ on >=4c, {2} on 3c, {1} on 2c, else {0}."""
    n = os.cpu_count() or 1
    if n >= 4:
        return set(range(2, n))
    if n == 3:
        return {2}
    if n == 2:
        return {1}
    return {0}


def _pin_affinity(cpus: Optional[Set[int]]) -> None:
    if not cpus or not hasattr(os, "sched_setaffinity"):
        return
    try:
        os.sched_setaffinity(0, cpus)
    except OSError:
        pass


def _tune_zita_threads(pid: int, rt_cpus: Set[int], io_cpus: Optional[Set[int]] = None, net_prio: int = 65) -> Optional[Set[int]]:
    """Keep zita JACK callback RT threads on rt_cpus (FF 75) while isolating
    UDP net threads (demoted from FF 80 -> net_prio) and TS threads onto io_cpus ({0})."""
    if io_cpus is None:
        io_cpus = {0}
    task_dir = Path(f"/proc/{pid}/task")
    if not task_dir.is_dir():
        return None
    try:
        tids = {int(e.name) for e in task_dir.iterdir() if e.name.isdigit()}
    except OSError:
        return None
    has_sched = hasattr(os, "sched_getscheduler") and hasattr(os, "sched_setscheduler") and hasattr(os, "sched_param")
    for tid in tids:
        try:
            if not has_sched:
                continue
            pol = os.sched_getscheduler(tid)
            prio = os.sched_getparam(tid).sched_priority
            if pol == os.SCHED_FIFO:
                if prio > 75:
                    os.sched_setscheduler(tid, os.SCHED_FIFO, os.sched_param(net_prio))
                    os.sched_setaffinity(tid, io_cpus)
                elif 68 <= prio <= 75:
                    os.sched_setaffinity(tid, rt_cpus)
                else:
                    os.sched_setaffinity(tid, io_cpus)
            else:
                os.sched_setaffinity(tid, io_cpus)
        except (ProcessLookupError, PermissionError, OSError):
            continue
    return tids


def _handle_sig(_sig, _frame):
    global g_stop
    g_stop = True


def load_shell_conf(path: Path) -> Dict[str, str]:
    cfg: Dict[str, str] = {
        "OLMS_NET_TOPOLOGY": "A",
        "OLMS_NET_AOIP_ACTIVE": "0",
        "OLMS_NET_NODE_ROLE": "master",
        "OLMS_NET_AUDIO_NIC": "",
        "OLMS_NET_TRANSPORT": "auto",
        "OLMS_NET_MASTER_IP": "",
        "OLMS_NET_NETJACK_PORT": "19000",
        "OLMS_NET_NETJACK_LATENCY": "1",
        "OLMS_NET_NETJACK_CHANNELS": "8",
        "OLMS_NET_ZITA_BASE_PORT": "20000",
        "OLMS_NET_ZITA_BUFF_MS": "4",
        "OLMS_NET_ZITA_CHANNELS_UP": "8",
        "OLMS_NET_ZITA_CHANNELS_DOWN": "2",
        "OLMS_NET_SLAVE_LOCAL_CHANNELS": "",
        "OLMS_NET_SLAVE_POST_INST_FX_CHANNELS": "",
        "OLMS_NET_SLAVE_RETURN_AUX": "1",
        "OLMS_NET_INSERT_SLOTS": "4",
        "OLMS_NET_TELEMETRY_PORT": "8095",
        "OLMS_NET_USB_SECONDARY_CARDS": "",
        "OLMS_NET_REDUNDANCY_MODE": "off",
        "OLMS_NET_MIRROR_TARGET": "",
        "OLMS_NET_MIRROR_PORT": "8096",
    }
    if path.is_file():
        for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            k = k.strip()
            v = v.strip().strip('"').strip("'")
            cfg[k] = v
    # Allow env overrides for isolated tests
    for k in list(cfg.keys()):
        if k in os.environ:
            cfg[k] = os.environ[k]
    return cfg


def resolve_transport(role: str, configured: str) -> str:
    if configured in ("netjack2", "zita-njbridge"):
        return configured
    if role == "dsp-node":
        return "netjack2"
    if role == "slave-stagebox":
        return "zita-njbridge"
    return "hybrid"


def default_osc_port(role: str, cfg: Optional[Dict[str, str]] = None) -> int:
    """Return default OSC UDP port for an OLMS node role (0 when disabled)."""
    c = cfg or {}
    if role in ("master", "slave-stagebox"):
        raw = c.get("OLMS_OSC_PORT") or os.environ.get("OLMS_OSC_PORT") or "3819"
        try:
            return max(0, int(raw))
        except ValueError:
            return 3819
    if role == "plugin-rack":
        raw = c.get("OLMS_RACK_OSC_PORT") or os.environ.get("OLMS_RACK_OSC_PORT") or "8098"
        try:
            return max(0, int(raw))
        except ValueError:
            return 8098
    return 0


def parse_channel_range(spec: str) -> List[int]:
    """Parse '1-8' or '1,2,5-6' into sorted unique 1-based channel indices (1..48)."""
    out: Set[int] = set()
    for part in (spec or "").replace(" ", "").split(","):
        if not part:
            continue
        if "-" in part:
            a_s, b_s = part.split("-", 1)
            if a_s.isdigit() and b_s.isdigit():
                a, b = int(a_s), int(b_s)
                if a > b:
                    a, b = b, a
                for ch in range(max(1, a), min(48, b) + 1):
                    out.add(ch)
        elif part.isdigit():
            ch = int(part)
            if 1 <= ch <= 48:
                out.add(ch)
    return sorted(out)


def _osc_pad(b: bytes) -> bytes:
    pad = (4 - (len(b) % 4)) % 4
    return b + (b"\x00" * pad)


def send_osc(addr: str, types: str, *args, host: str = OSC_HOST, port: Optional[int] = None) -> None:
    if port is None:
        port = OSC_PORT
    """Minimal zero-dependency OSC 1.0 UDP sender (supports i, f, s)."""
    pkt = bytearray()
    pkt += _osc_pad(addr.encode("ascii") + b"\x00")
    pkt += _osc_pad(("," + types).encode("ascii") + b"\x00")
    for t, val in zip(types, args):
        if t == "i":
            pkt += struct.pack(">i", int(val))
        elif t == "f":
            pkt += struct.pack(">f", float(val))
        elif t == "s":
            pkt += _osc_pad(str(val).encode("utf-8") + b"\x00")
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.sendto(bytes(pkt), (host, port))
    except OSError:
        pass


def get_nic_ipv4(nic: str) -> str:
    if not nic:
        return "127.0.0.1"
    try:
        out = subprocess.check_output(
            ["ip", "-4", "-j", "addr", "show", "dev", nic],
            stderr=subprocess.DEVNULL, text=True, timeout=2
        )
        data = json.loads(out)
        for iface in data:
            for ai in iface.get("addr_info", []):
                if ai.get("family") == "inet" and ai.get("local"):
                    return str(ai["local"])
    except Exception:
        pass
    return ""


def get_nic_link(nic: str) -> Tuple[bool, int]:
    if not nic:
        return False, 0
    base = Path("/sys/class/net") / nic
    up = False
    speed = 0
    try:
        up = (base / "carrier").read_text(encoding="utf-8").strip() == "1"
    except Exception:
        pass
    try:
        raw = int((base / "speed").read_text(encoding="utf-8").strip())
        if raw > 0:
            speed = raw
    except Exception:
        pass
    return up, speed


def read_cpu_sample() -> Tuple[int, int]:
    try:
        parts = Path("/proc/stat").read_text(encoding="utf-8").splitlines()[0].split()[1:]
        vals = [int(x) for x in parts[:8]]
        total = sum(vals)
        idle = vals[3] + (vals[4] if len(vals) > 4 else 0)
        return total, idle
    except Exception:
        return 0, 0


def alsa_card_present(dev: str) -> bool:
    """Return True if an ALSA device string like 'hw:2,0' or 'hw:Loopback,0' exists."""
    if not dev:
        return False
    m = re.match(r"^(?:plug)?hw:([^,]+)", dev)
    if not m:
        return True
    ident = m.group(1)
    cards_txt = ""
    try:
        cards_txt = Path("/proc/asound/cards").read_text(encoding="utf-8", errors="replace")
    except Exception:
        return False
    if ident.isdigit():
        return re.search(rf"^\s*{re.escape(ident)}\s+\[", cards_txt, re.MULTILINE) is not None
    return ident.lower() in cards_txt.lower()


def jack_list_ports() -> Set[str]:
    """List JACK ports using JACK_DEFAULT_SERVER (never `-s`, avoids Arch jack2 crash)."""
    try:
        out = subprocess.check_output(
            ["jack_lsp"], env=JACK_ENV, stderr=subprocess.DEVNULL, text=True, timeout=2
        )
        return {ln.strip() for ln in out.splitlines() if ln.strip()}
    except Exception:
        return set()


def jack_list_connections() -> Dict[str, Set[str]]:
    conns: Dict[str, Set[str]] = {}
    try:
        out = subprocess.check_output(
            ["jack_lsp", "-c"], env=JACK_ENV, stderr=subprocess.DEVNULL, text=True, timeout=2
        )
        cur: Optional[str] = None
        for line in out.splitlines():
            if not line:
                continue
            if line[0].isspace():
                if cur:
                    conns.setdefault(cur, set()).add(line.strip())
            else:
                cur = line.strip()
                conns.setdefault(cur, set())
    except Exception:
        pass
    return conns


def jack_ensure_connected(src: str, dst: str, ports: Set[str], conns: Dict[str, Set[str]]) -> bool:
    if src not in ports or dst not in ports:
        return False
    if dst in conns.get(src, ()):
        return True
    try:
        rc = subprocess.call(
            ["jack_connect", src, dst],
            env=JACK_ENV, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=2
        )
        if rc == 0:
            conns.setdefault(src, set()).add(dst)
            return True
    except Exception:
        pass
    return False


def format_zita_chan_range(count: int) -> str:
    """Format zita-n2j --chan range using hyphen syntax (1 or 1-N)."""
    n = max(1, int(count))
    return "1" if n == 1 else f"1-{n}"


def jack_load_netmanager(master_ip: str, port: str) -> bool:
    """Idempotently load NetJACK2 netmanager bound to explicit unicast master_ip."""
    if not master_ip:
        return False
    try:
        out = subprocess.check_output(
            ["jack_lsp"], env=JACK_ENV, stderr=subprocess.DEVNULL, text=True, timeout=2
        )
        # If netmanager is already active, do not double-load
        if "netmanager" in out:
            return True
    except Exception:
        return False
    try:
        res = subprocess.run(
            ["jack_load", "-i", f"-a {master_ip} -p {port}", "netmanager"],
            env=JACK_ENV, capture_output=True, text=True, timeout=3
        )
        if res.returncode == 0:
            print(f"[aoip-bridge] Loaded netmanager on {master_ip}:{port}", flush=True)
            return True
        msg = " ".join(((res.stdout or "") + " " + (res.stderr or "")).split())
        low = msg.lower()
        m = re.search(r"status\s*=\s*0x\s*([0-9a-fA-F]+)", msg)
        name_not_unique = m is not None and (int(m.group(1), 16) & 0x04) != 0
        if "already" in low or "name not unique" in low or "exists" in low or name_not_unique:
            print("[aoip-bridge] netmanager already active on JACK server", flush=True)
            return True
        print(f"[aoip-bridge] WARN: jack_load netmanager returned rc={res.returncode}: {msg[:160]}", flush=True)
        return False
    except Exception as exc:
        print(f"[aoip-bridge] WARN: jack_load netmanager failed: {exc}", flush=True)
        return False


def parse_avahi_peers(audio_nic: str, self_node_id: str) -> Dict[str, Dict[str, str]]:
    """Discover OLMS peers via Avahi _olms._tcp returning dict keyed by node_id."""
    peers: Dict[str, Dict[str, str]] = {}
    static_raw = os.environ.get("OLMS_NET_STATIC_PEERS", "").strip()
    if static_raw:
        try:
            for item in json.loads(static_raw):
                nid = str(item.get("node_id", ""))
                if nid and nid != self_node_id:
                    peers[nid] = {k: str(v) for k, v in item.items()}
            return peers
        except Exception:
            pass
    try:
        out = subprocess.check_output(
            ["avahi-browse", "-r", "-p", "-t", "_olms._tcp"],
            stderr=subprocess.DEVNULL, text=True, timeout=4
        )
    except Exception:
        return peers

    for line in out.splitlines():
        if not line.startswith("="):
            continue
        parts = line.split(";")
        if len(parts) < 10 or parts[2] != "IPv4":
            continue
        iface = parts[1]
        if audio_nic and iface != audio_nic:
            continue
        ip = parts[7].strip()
        txt_field = parts[9]
        kv: Dict[str, str] = {"ip": ip, "iface": iface, "hostname": parts[6].strip()}
        for tok in shlex.split(txt_field):
            if "=" in tok:
                k, v = tok.split("=", 1)
                kv[k.strip()] = v.strip()
        nid = kv.get("node_id") or kv.get("hostname", "").split(".")[0]
        if not nid or nid == self_node_id:
            continue
        kv["node_id"] = nid
        peers[nid] = kv
    return peers


class ManagedProc:
    """Non-blocking supervised subprocess with stdout/stderr ASRC ratio scraping."""

    def __init__(self, key: str, cmd: List[str], cpu_affinity: Optional[Set[int]] = None):
        self.key = key
        self.cmd = cmd
        self.cpu_affinity = set(cpu_affinity) if cpu_affinity else None
        self.proc: Optional[subprocess.Popen] = None
        self.last_start = 0.0
        self.asrc_ratio: Optional[float] = None
        self.recent_lines: collections.deque = collections.deque(maxlen=20)
        self._tuned_tids: Set[int] = set()
        self._last_tune_ts = 0.0

    def _maybe_tune_threads(self, force: bool = False) -> None:
        if self.proc is None or not self.key.startswith("zita_") or not self.cpu_affinity:
            return
        now = time.monotonic()
        if not force and (now - self.last_start) >= 4.0 and (now - self._last_tune_ts) < 1.0:
            return
        task_dir = Path(f"/proc/{self.proc.pid}/task")
        try:
            cur_tids = {int(e.name) for e in task_dir.iterdir() if e.name.isdigit()}
        except OSError:
            return
        if force or cur_tids != self._tuned_tids or (now - self.last_start) < 4.0:
            res = _tune_zita_threads(self.proc.pid, self.cpu_affinity, {0}, net_prio=65)
            if res is not None:
                self._tuned_tids = res
                self._last_tune_ts = now

    def ensure_running(self) -> bool:
        if self.proc is not None and self.proc.poll() is None:
            self._drain_output()
            self._maybe_tune_threads()
            return True
        now = time.monotonic()
        if now - self.last_start < 1.5:
            return False
        self.last_start = now
        self._tuned_tids = set()
        self._last_tune_ts = 0.0
        try:
            aff = self.cpu_affinity
            preexec = (lambda: _pin_affinity(aff)) if aff else None
            self.proc = subprocess.Popen(
                self.cmd,
                env=JACK_ENV,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                bufsize=1,
                preexec_fn=preexec,
            )
            if self.proc.stdout is not None:
                fd = self.proc.stdout.fileno()
                flags = fcntl.fcntl(fd, fcntl.F_GETFL)
                fcntl.fcntl(fd, fcntl.F_SETFL, flags | os.O_NONBLOCK)
            self._maybe_tune_threads(force=True)
            return True
        except Exception as exc:
            self.recent_lines.append(f"spawn failed: {exc}")
            self.proc = None
            return False

    def _drain_output(self) -> None:
        if self.proc is None or self.proc.stdout is None:
            return
        while True:
            try:
                chunk = self.proc.stdout.read(4096)
            except (BlockingIOError, OSError):
                break
            if not chunk:
                break
            for line in chunk.splitlines():
                line = line.strip()
                if not line:
                    continue
                self.recent_lines.append(line)
                m = RATIO_RE.search(line)
                if m:
                    try:
                        self.asrc_ratio = float(m.group(1))
                    except ValueError:
                        pass

    def stop(self) -> None:
        if self.proc is not None and self.proc.poll() is None:
            try:
                self.proc.terminate()
                self.proc.wait(timeout=2.0)
            except Exception:
                try:
                    self.proc.kill()
                except Exception:
                    pass
        self.proc = None


class AoipBridgeDaemon:
    def __init__(self, cfg: Dict[str, str]):
        self.cfg = cfg
        self.node_id = socket.gethostname().split(".")[0]
        self.role = cfg["OLMS_NET_NODE_ROLE"]
        self.transport = resolve_transport(self.role, cfg["OLMS_NET_TRANSPORT"])
        self.audio_nic = cfg["OLMS_NET_AUDIO_NIC"]
        self.insert_slots = max(0, min(8, int(cfg.get("OLMS_NET_INSERT_SLOTS", "4") or "4")))
        self.telem_port = int(cfg.get("OLMS_NET_TELEMETRY_PORT", "8095") or "8095")
        self.osc_port = default_osc_port(self.role, cfg)
        self.local_channels = parse_channel_range(cfg.get("OLMS_NET_SLAVE_LOCAL_CHANNELS", ""))
        self.post_inst_fx_channels = set(parse_channel_range(cfg.get("OLMS_NET_SLAVE_POST_INST_FX_CHANNELS", "")))
        self.slave_tap_applied: Set[int] = set()
        try:
            self.return_aux = int(cfg.get("OLMS_NET_SLAVE_RETURN_AUX", "1") or "1")
        except ValueError:
            self.return_aux = 1
        self.nj_port = cfg.get("OLMS_NET_NETJACK_PORT", "19000")
        self.nj_lat = int(cfg.get("OLMS_NET_NETJACK_LATENCY", "1") or "1")
        self.zita_base = int(cfg.get("OLMS_NET_ZITA_BASE_PORT", "20000") or "20000")
        self.zita_buff = int(cfg.get("OLMS_NET_ZITA_BUFF_MS", "4") or "4")
        self.ch_up = int(cfg.get("OLMS_NET_ZITA_CHANNELS_UP", "8") or "8")
        self.ch_down = int(cfg.get("OLMS_NET_ZITA_CHANNELS_DOWN", "2") or "2")

        self.procs: Dict[str, ManagedProc] = {}
        self.peers: Dict[str, Dict[str, str]] = {}
        self.remote_telem: Dict[str, Dict] = {}
        self.slave_port_idx: Dict[str, int] = {}
        self.mix_minus_applied: Dict[str, List[int]] = {}
        self.insert_enabled_sent: Set[int] = set()
        self.netmanager_attempted = False
        self.netmanager_retry_after = 0.0
        self.last_cpu_tot, self.last_cpu_idle = read_cpu_sample()
        self.cpu_pct = 0.0
        self.rt_cpus = compute_rt_cpus()
        self.redundancy_mode = cfg.get("OLMS_NET_REDUNDANCY_MODE", "off")
        self.self_ip = get_nic_ipv4(self.audio_nic) or "127.0.0.1"

        self.telem_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.telem_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            self.telem_sock.bind(("0.0.0.0", self.telem_port))
        except OSError:
            pass
        self.telem_sock.setblocking(False)

    def _update_cpu(self) -> None:
        tot, idle = read_cpu_sample()
        dt = tot - self.last_cpu_tot
        di = idle - self.last_cpu_idle
        if dt > 0:
            self.cpu_pct = round(100.0 * (1.0 - (di / dt)), 1)
        self.last_cpu_tot, self.last_cpu_idle = tot, idle

    def _drain_telem(self) -> None:
        while True:
            try:
                data, addr = self.telem_sock.recvfrom(4096)
            except (BlockingIOError, OSError):
                break
            try:
                pkt = json.loads(data.decode("utf-8"))
                nid = str(pkt.get("node_id", ""))
                if nid and nid != self.node_id:
                    pkt["ip"] = pkt.get("ip") or addr[0]
                    pkt["_rx_monotonic"] = time.monotonic()
                    self.remote_telem[nid] = pkt
            except Exception:
                continue

    def _manage_usb_secondary(self) -> List[Dict[str, object]]:
        """Confine zita-ajbridge (-Q 48) to secondary USB cards or ADR-016 hybrid_aoip_primary slave local cards."""
        results: List[Dict[str, object]] = []
        cards: List[str] = []
        if self.role != "dsp-node":
            raw_cards = self.cfg.get("OLMS_NET_USB_SECONDARY_CARDS", "").strip()
            cards.extend([c.strip() for c in raw_cards.split(",") if c.strip()])
        if self.role in ("dsp-node", "plugin-rack"):
            rio_path = Path(os.environ.get("OLMS_RACK_IO_CONF", "/etc/olms/rack-io.json"))
            if rio_path.is_file():
                try:
                    rio = json.loads(rio_path.read_text(encoding="utf-8"))
                    if rio.get("host_io_mode") == "hybrid_aoip_primary":
                        for d in rio.get("local_devices", []):
                            if isinstance(d, dict) and not d.get("hw_clock_synced", False):
                                dev = str(d.get("alsa_device", "")).strip()
                                if dev and dev not in cards:
                                    cards.append(dev)
                except Exception:
                    pass
        if not cards:
            return results
        for dev in cards:
            safe = re.sub(r"[^a-zA-Z0-9]+", "_", dev).strip("_")
            present = alsa_card_present(dev)
            in_key = f"usb_in_{safe}"
            out_key = f"usb_out_{safe}"
            if present:
                if in_key not in self.procs:
                    self.procs[in_key] = ManagedProc(
                        in_key,
                        ["zita-a2j", "-j", f"olms-usb-in-{safe}", "-d", dev,
                         "-r", "48000", "-p", "64", "-n", "3", "-Q", "48"],
                        cpu_affinity=self.rt_cpus,
                    )
                if out_key not in self.procs:
                    self.procs[out_key] = ManagedProc(
                        out_key,
                        ["zita-j2a", "-j", f"olms-usb-out-{safe}", "-d", dev,
                         "-r", "48000", "-p", "64", "-n", "3", "-Q", "48"],
                        cpu_affinity=self.rt_cpus,
                    )
                self.procs[in_key].ensure_running()
                self.procs[out_key].ensure_running()
            else:
                if in_key in self.procs:
                    self.procs.pop(in_key).stop()
                if out_key in self.procs:
                    self.procs.pop(out_key).stop()
            results.append({
                "device": dev,
                "present": present,
                "asrc_ratio": self.procs[in_key].asrc_ratio if in_key in self.procs else None,
            })
        return results

    def _find_netjack_clients(self, ports: Set[str]) -> List[Tuple[str, str, str]]:
        """Discover remote NetJACK2 client prefixes -> (client, to_prefix, from_prefix).
        Real jack2 netmanager names ports '<name>:to_slave_<n>' / '<name>:from_slave_<n>'.
        """
        found: List[Tuple[str, str, str]] = []
        seen: Set[str] = set()
        for p in sorted(ports):
            if p.startswith(("system:", "olms-")):
                continue
            if p.endswith(":to_slave_1"):
                cname = p.split(":", 1)[0]
                if cname not in seen:
                    seen.add(cname)
                    found.append((cname, "to_slave_", "from_slave_"))
            elif p.endswith(":playback_1"):
                cname = p.split(":", 1)[0]
                if cname not in seen:
                    seen.add(cname)
                    found.append((cname, "playback_", "capture_"))
        return found

    def _enforce_mix_minus(self, peer_id: str, local_ch_spec: str, ret_aux: int) -> List[int]:
        excluded = parse_channel_range(local_ch_spec)
        if not excluded:
            return []
        if self.mix_minus_applied.get(peer_id) != excluded:
            for ch in excluded:
                # Mute send from local Slave channel -> Master return Aux (L & R stereo pair)
                send_osc("/strip/send/enable", "iii", ch, ret_aux, 0)
                if ret_aux + 1 <= 16:
                    send_osc("/strip/send/enable", "iii", ch, ret_aux + 1, 0)
            self.mix_minus_applied[peer_id] = excluded
            print(f"[aoip-bridge] Mix-Minus applied for {peer_id}: excluded ch={excluded} from Aux {ret_aux}-{min(16, ret_aux + 1)}", flush=True)
        return excluded

    def _reconcile_master(self, ports: Set[str], conns: Dict[str, Set[str]]) -> None:
        # Profile 1: NetJACK2 unicast manager for USB-less --dsp-node peers
        dsp_peers = [p for p in self.peers.values() if p.get("role") == "dsp-node"]
        if dsp_peers or self.insert_slots > 0:
            if self.self_ip and self.self_ip != "127.0.0.1" and not self.netmanager_attempted:
                now_m = time.monotonic()
                if now_m >= self.netmanager_retry_after:
                    if jack_load_netmanager(self.self_ip, self.nj_port):
                        self.netmanager_attempted = True
                    else:
                        self.netmanager_retry_after = now_m + 15.0

        nj_clients = self._find_netjack_clients(ports)
        def _nj_rank(item: Tuple[str, str, str]) -> Tuple[int, str]:
            cname = item[0]
            rmode = self.peers.get(cname, {}).get("redundancy_mode", "off")
            if rmode == "primary":
                return (0, cname)
            if rmode == "standby":
                return (2, cname)
            return (1, cname)
        nj_clients.sort(key=_nj_rank)
        pri_client = nj_clients[0] if len(nj_clients) >= 1 else None
        stb_client = nj_clients[1] if len(nj_clients) >= 2 else None

        for s in range(1, self.insert_slots + 1):
            send_l = f"olms-engine:net_ins_{s}_send_L"
            send_r = f"olms-engine:net_ins_{s}_send_R"
            ret_l = f"olms-engine:net_ins_{s}_ret_L"
            ret_r = f"olms-engine:net_ins_{s}_ret_R"
            stb_l = f"olms-engine:net_ins_{s}_stb_L"
            stb_r = f"olms-engine:net_ins_{s}_stb_R"

            pri_ok = False
            stb_ok = False
            if pri_client:
                cname, to_pfx, from_pfx = pri_client
                p_in_l = f"{cname}:{to_pfx}{2*s - 1}"
                p_in_r = f"{cname}:{to_pfx}{2*s}"
                p_out_l = f"{cname}:{from_pfx}{2*s - 1}"
                p_out_r = f"{cname}:{from_pfx}{2*s}"
                ok1 = jack_ensure_connected(send_l, p_in_l, ports, conns)
                ok2 = jack_ensure_connected(send_r, p_in_r, ports, conns)
                ok3 = jack_ensure_connected(p_out_l, ret_l, ports, conns)
                ok4 = jack_ensure_connected(p_out_r, ret_r, ports, conns)
                pri_ok = ok1 and ok2 and ok3 and ok4
            if stb_client:
                cname, to_pfx, from_pfx = stb_client
                s_in_l = f"{cname}:{to_pfx}{2*s - 1}"
                s_in_r = f"{cname}:{to_pfx}{2*s}"
                s_out_l = f"{cname}:{from_pfx}{2*s - 1}"
                s_out_r = f"{cname}:{from_pfx}{2*s}"
                ok1 = jack_ensure_connected(send_l, s_in_l, ports, conns)
                ok2 = jack_ensure_connected(send_r, s_in_r, ports, conns)
                ok3 = jack_ensure_connected(s_out_l, stb_l, ports, conns)
                ok4 = jack_ensure_connected(s_out_r, stb_r, ports, conns)
                stb_ok = ok1 and ok2 and ok3 and ok4

            if send_l in ports and (s - 1) not in self.insert_enabled_sent:
                send_osc("/olms/net_insert/enable", "ii", s - 1, 1)
                self.insert_enabled_sent.add(s - 1)
            send_osc("/olms/net_insert/health", "iii", s - 1, 1 if pri_ok else 0, 1 if stb_ok else 0)

        # Profile 2: zita-njbridge for local-audio stagebox Slaves + Mix-Minus
        active_slave_keys: Set[str] = set()
        for nid, p in sorted(self.peers.items()):
            if p.get("role") != "slave-stagebox":
                continue
            if nid not in self.slave_port_idx:
                self.slave_port_idx[nid] = len(self.slave_port_idx)
            idx = self.slave_port_idx[nid]
            base = int(p.get("zita_base_port", str(self.zita_base)) or str(self.zita_base))
            port_up = base + 2 * idx
            port_dn = base + 2 * idx + 1
            ch_up = max(1, int(p.get("ch_up", str(self.ch_up)) or str(self.ch_up)))
            ch_dn = max(1, int(p.get("ch_down", str(self.ch_down)) or str(self.ch_down)))
            peer_ip = p.get("ip", "")
            ret_aux = max(1, min(15, int(p.get("return_aux", "1") or "1")))
            rx_name = f"olms-rx-{nid}"
            tx_name = f"olms-tx-{nid}"
            rx_key = f"zita_rx_{nid}"
            tx_key = f"zita_tx_{nid}"
            active_slave_keys.update((rx_key, tx_key))

            if rx_key not in self.procs:
                self.procs[rx_key] = ManagedProc(
                    rx_key,
                    ["zita-n2j", "--jname", rx_name, "--chan", format_zita_chan_range(ch_up),
                     "--buff", str(self.zita_buff), "--ipv4", self.self_ip, str(port_up)],
                    cpu_affinity=self.rt_cpus,
                )
            if tx_key not in self.procs and peer_ip:
                self.procs[tx_key] = ManagedProc(
                    tx_key,
                    ["zita-j2n", "--jname", tx_name, "--chan", str(ch_dn),
                     "--24bit", "--ipv4", peer_ip, str(port_dn)],
                    cpu_affinity=self.rt_cpus,
                )
            if rx_key in self.procs:
                self.procs[rx_key].ensure_running()
            if tx_key in self.procs:
                self.procs[tx_key].ensure_running()

            local_chs = parse_channel_range(p.get("local_channels", ""))
            for i in range(1, ch_up + 1):
                dst_ch = local_chs[i - 1] if i - 1 < len(local_chs) else i
                jack_ensure_connected(f"{rx_name}:out_{i}", f"olms-engine:ch_{dst_ch:02d}", ports, conns)
            for j in range(1, ch_dn + 1):
                aux_idx = ret_aux + (j - 1)
                if aux_idx <= 16:
                    jack_ensure_connected(f"olms-engine:aux_{aux_idx:02d}", f"{tx_name}:in_{j}", ports, conns)

            self._enforce_mix_minus(nid, p.get("local_channels", ""), ret_aux)

        # Clean up zita bridges for gone slave-stagebox peers
        for k in list(self.procs.keys()):
            if k.startswith(("zita_rx_", "zita_tx_")) and k not in active_slave_keys:
                self.procs.pop(k).stop()

    def _reconcile_dsp_node(self, ports: Set[str], conns: Dict[str, Set[str]]) -> None:
        # Auto-patch NetJACK2 system:{capture,playback}_* <-> olms-dsp-node:slot_k_{in,out}_{L,R}
        for s in range(1, self.insert_slots + 1):
            jack_ensure_connected(f"system:capture_{2*s - 1}", f"olms-dsp-node:slot_{s}_in_L", ports, conns)
            jack_ensure_connected(f"system:capture_{2*s}", f"olms-dsp-node:slot_{s}_in_R", ports, conns)
            jack_ensure_connected(f"olms-dsp-node:slot_{s}_out_L", f"system:playback_{2*s - 1}", ports, conns)
            jack_ensure_connected(f"olms-dsp-node:slot_{s}_out_R", f"system:playback_{2*s}", ports, conns)

    def _reconcile_slave_stagebox(self, ports: Set[str], conns: Dict[str, Set[str]]) -> None:
        # Independent local hardware-clocked JACK server bridged via zita-njbridge
        master_ip = self.cfg.get("OLMS_NET_MASTER_IP", "")
        if not master_ip:
            for p in self.peers.values():
                if p.get("role") == "master" and p.get("ip"):
                    master_ip = p["ip"]
                    break
        if not master_ip:
            return
        port_up = self.zita_base
        port_dn = self.zita_base + 1
        if "zita_tx_master" not in self.procs:
            self.procs["zita_tx_master"] = ManagedProc(
                "zita_tx_master",
                ["zita-j2n", "--jname", "olms-tx-master", "--chan", str(self.ch_up),
                 "--24bit", "--ipv4", master_ip, str(port_up)],
                cpu_affinity=self.rt_cpus,
            )
        if "zita_rx_master" not in self.procs:
            self.procs["zita_rx_master"] = ManagedProc(
                "zita_rx_master",
                ["zita-n2j", "--jname", "olms-rx-master", "--chan", format_zita_chan_range(self.ch_down),
                 "--buff", str(self.zita_buff), "--ipv4", self.self_ip, str(port_dn)],
                cpu_affinity=self.rt_cpus,
            )
        self.procs["zita_tx_master"].ensure_running()
        self.procs["zita_rx_master"].ensure_running()

        for i in range(1, self.ch_up + 1):
            ch_port = f"olms-engine:ch_{i:02d}"
            tap_port = f"olms-engine:ch_{i:02d}_tap"
            if ch_port in ports:
                jack_ensure_connected(f"system:capture_{i}", ch_port, ports, conns)
            # Single clean Pre-DSP (or per-channel Post-Instrument-FX) tap to Master
            if tap_port in ports:
                jack_ensure_connected(tap_port, f"olms-tx-master:in_{i}", ports, conns)
                if i in self.post_inst_fx_channels and i not in self.slave_tap_applied:
                    send_osc("/olms/ch/slave_tap", "ii", i, 1)
                    self.slave_tap_applied.add(i)
            else:
                jack_ensure_connected(f"system:capture_{i}", f"olms-tx-master:in_{i}", ports, conns)
        # Return Band Mix to olms-engine media/aux or local monitor outputs (never looped back to tx)
        for j in range(1, self.ch_down + 1):
            if f"olms-engine:media_b_in_{'L' if j == 1 else 'R'}" in ports:
                jack_ensure_connected(f"olms-rx-master:out_{j}", f"olms-engine:media_b_in_{'L' if j == 1 else 'R'}", ports, conns)
            else:
                jack_ensure_connected(f"olms-rx-master:out_{j}", f"system:playback_{j}", ports, conns)

    def _build_self_telemetry(self, usb_sec: List[Dict[str, object]]) -> Dict[str, object]:
        link_up, speed = get_nic_link(self.audio_nic)
        xruns = 0
        jack_load = 0.0
        if DSP_NODE_STATUS.is_file():
            try:
                ds = json.loads(DSP_NODE_STATUS.read_text(encoding="utf-8"))
                xruns = int(ds.get("xruns", 0))
                jack_load = float(ds.get("cpu_load_pct", 0.0))
            except Exception:
                pass

        if self.transport == "netjack2":
            est_ms = round((self.nj_lat + 1) * (64.0 / 48.0), 2)
        elif self.transport == "zita-njbridge":
            est_ms = round(self.zita_buff * 2.0 + 0.19, 2)
        else:
            est_ms = round((self.nj_lat + 1) * (64.0 / 48.0), 2)

        mirror_info: Dict[str, object] = {}
        if MIRROR_STATUS.is_file():
            try:
                mirror_info = json.loads(MIRROR_STATUS.read_text(encoding="utf-8"))
            except Exception:
                mirror_info = {}
        asrc_ratio = None
        for proc in self.procs.values():
            if proc.asrc_ratio is not None:
                asrc_ratio = proc.asrc_ratio
                break

        return {
            "node_id": self.node_id,
            "role": self.role,
            "transport": self.transport,
            "ip": self.self_ip,
            "osc_port": self.osc_port,
            "local_channels": self.local_channels,
            "return_aux": self.return_aux,
            "state": "online",
            "ts_epoch": round(time.time(), 2),
            "cpu_pct": self.cpu_pct,
            "jack_load_pct": jack_load,
            "xruns": xruns,
            "buffer": "64:3",
            "sample_rate": 48000,
            "eth_link_up": link_up,
            "eth_speed_mbps": speed,
            "usb_secondary": usb_sec,
            "asrc_ratio": asrc_ratio,
            "est_latency_ms": est_ms,
            "est_air_meters": round(est_ms * SPEED_OF_SOUND_M_PER_MS, 2),
            "mix_minus_excluded": self.mix_minus_applied,
            "redundancy_mode": self.redundancy_mode,
            "mirror_state": mirror_info.get("state", "off"),
            "standby_ready": bool(mirror_info.get("standby_ready", False)),
        }

    def _broadcast_and_write(self, self_telem: Dict[str, object]) -> None:
        payload = json.dumps(self_telem).encode("utf-8")
        targets = {p["ip"] for p in self.peers.values() if p.get("ip")}
        cfg_master = self.cfg.get("OLMS_NET_MASTER_IP", "")
        if cfg_master:
            targets.add(cfg_master)
        for ip in targets:
            try:
                self.telem_sock.sendto(payload, (ip, self.telem_port))
            except OSError:
                pass

        now_m = time.monotonic()
        nodes_list = [self_telem]
        all_peer_ids = sorted(set(self.peers.keys()) | set(self.remote_telem.keys()))
        for nid in all_peer_ids:
            rt = dict(self.remote_telem.get(nid, {}))
            av = self.peers.get(nid, {})
            rx_m = float(rt.pop("_rx_monotonic", 0.0))
            age = (now_m - rx_m) if rx_m > 0 else 999.0
            state = "online" if age <= 3.0 else ("discovered" if nid in self.peers else "offline")
            peer_role = rt.get("role") or av.get("role", "unknown")
            raw_osc = rt.get("osc_port")
            if raw_osc is None:
                raw_osc = av.get("osc_port")
            try:
                peer_osc_port = int(raw_osc) if raw_osc is not None and str(raw_osc) != "" else default_osc_port(peer_role)
            except (TypeError, ValueError):
                peer_osc_port = default_osc_port(peer_role)
            raw_lc = rt.get("local_channels")
            if isinstance(raw_lc, list):
                peer_local_ch = [int(c) for c in raw_lc if isinstance(c, (int, str)) and str(c).isdigit()]
            else:
                peer_local_ch = parse_channel_range(av.get("local_channels", ""))
            raw_raux = rt.get("return_aux")
            if raw_raux is None:
                raw_raux = av.get("return_aux")
            try:
                peer_return_aux = int(raw_raux) if raw_raux is not None and str(raw_raux) != "" else 0
            except (TypeError, ValueError):
                peer_return_aux = 0
            entry = {
                "node_id": nid,
                "role": peer_role,
                "transport": rt.get("transport") or av.get("transport", "unknown"),
                "ip": rt.get("ip") or av.get("ip", ""),
                "osc_port": max(0, peer_osc_port),
                "local_channels": peer_local_ch,
                "return_aux": peer_return_aux,
                "state": state,
                "cpu_pct": rt.get("cpu_pct", 0.0),
                "jack_load_pct": rt.get("jack_load_pct", 0.0),
                "xruns": rt.get("xruns", 0),
                "eth_link_up": rt.get("eth_link_up", False),
                "eth_speed_mbps": rt.get("eth_speed_mbps", 0),
                "asrc_ratio": rt.get("asrc_ratio"),
                "est_latency_ms": rt.get("est_latency_ms", 0.0),
                "est_air_meters": rt.get("est_air_meters", 0.0),
                "mix_minus_excluded": self.mix_minus_applied.get(nid, []),
                "redundancy_mode": rt.get("redundancy_mode") or av.get("redundancy_mode", "off"),
                "mirror_state": rt.get("mirror_state", "off"),
                "standby_ready": bool(rt.get("standby_ready", False)),
            }
            nodes_list.append(entry)

        doc = {
            "updated_at": round(time.time(), 2),
            "self_node_id": self.node_id,
            "self_role": self.role,
            "aoip_active": True,
            "nodes": nodes_list,
        }
        NODES_FILE.parent.mkdir(parents=True, exist_ok=True)
        tmp = NODES_FILE.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")
        os.replace(tmp, NODES_FILE)

    def run(self, once: bool = False) -> int:
        signal.signal(signal.SIGTERM, _handle_sig)
        signal.signal(signal.SIGINT, _handle_sig)
        last_avahi = 0.0
        last_telem = 0.0
        _pin_affinity({0})
        print(f"[aoip-bridge] Started (node={self.node_id}, role={self.role}, transport={self.transport}, nic={self.audio_nic}, rt_cpus={sorted(self.rt_cpus)})", flush=True)

        while not g_stop:
            now = time.monotonic()
            if not self.self_ip or self.self_ip == "127.0.0.1":
                self.self_ip = get_nic_ipv4(self.audio_nic) or "127.0.0.1"

            if now - last_avahi >= 2.0:
                self.peers = parse_avahi_peers(self.audio_nic, self.node_id)
                last_avahi = now

            self._drain_telem()
            ports = jack_list_ports()
            conns = jack_list_connections() if ports else {}

            if ports:
                if self.role == "master":
                    self._reconcile_master(ports, conns)
                elif self.role == "dsp-node":
                    self._reconcile_dsp_node(ports, conns)
                elif self.role == "slave-stagebox":
                    self._reconcile_slave_stagebox(ports, conns)

            usb_sec = self._manage_usb_secondary()

            if now - last_telem >= 1.0:
                self._update_cpu()
                self_telem = self._build_self_telemetry(usb_sec)
                self._broadcast_and_write(self_telem)
                last_telem = now

            if once:
                break
            time.sleep(0.25)

        for p in self.procs.values():
            p.stop()
        self.telem_sock.close()
        return 0


def main() -> int:
    once = "--once" in sys.argv[1:]
    cfg = load_shell_conf(NETWORK_CONF)
    if cfg.get("OLMS_NET_AOIP_ACTIVE", "0") != "1" and not once:
        print("[aoip-bridge] OLMS_NET_AOIP_ACTIVE=0; exiting cleanly.", flush=True)
        return 0
    daemon = AoipBridgeDaemon(cfg)
    return daemon.run(once=once)


if __name__ == "__main__":
    sys.exit(main())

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

"""Core 0 OLMS State & AoIP Node Mirroring Daemon (P3-01).

Two strictly separated tiers:
  1. Hot-Standby AoIP (`primary` | `standby`):
       - Allowed roles: USB-less `dsp-node` | `plugin-rack` ONLY.
       - Replicates plugin manifests, binary states, params & scenes over TCP
         plus 15 ms UDP heartbeat -> ~45 ms audio takeover trigger
         (`audio_failover=true`).
  2. Warm-Standby State-Only Mirror (`state-primary` | `state-standby`):
       - Allowed roles: `master` | `dsp-node` | `plugin-rack`.
       - Replicates console state (`scenes/*.json`, `master/auth.json`,
         `master/hardware-profile.json`, and rack state if present) over TCP
         on Core 0 with ZERO audio takeover (`audio_failover=false`).
       - Complements `OLMS-KEY` today for rapid single-cable USB swap recovery
         and provides the forward-compatible state plane for future external
         `USB-to-AES67` / `OpenStageNet` hardware adapters.

Hard boundary: USB-attached OLMS Master consoles NEVER run dual-engine
automatic software failover (`primary`/`standby` is rejected with exit 2).
"""

import base64
import hashlib
import json
import os
import shlex
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple

HOT_MODES = ("primary", "standby")
WARM_MODES = ("state-primary", "state-standby")
HOT_ROLES = ("dsp-node", "plugin-rack")
WARM_ROLES = ("master", "dsp-node", "plugin-rack")

HEARTBEAT_INTERVAL_S = 0.015  # 15 ms (Hot-Standby only)
HEARTBEAT_TIMEOUT_MS = float(os.environ.get("OLMS_MIRROR_HB_TIMEOUT_MS", "45.0"))
SCAN_INTERVAL_S = 0.100       # 100 ms
STATUS_INTERVAL_S = 1.0       # 1 Hz
MAX_BUNDLE_BYTES = 16 * 1024 * 1024

g_stop = False


def _handle_sig(_sig, _frame) -> None:
    global g_stop
    g_stop = True


def _pin_core0() -> None:
    if hasattr(os, "sched_setaffinity"):
        try:
            os.sched_setaffinity(0, {0})
        except OSError:
            pass


def _osc_pad(b: bytes) -> bytes:
    pad = (4 - (len(b) % 4)) % 4
    return b + (b"\x00" * pad)


def send_nmos_is05_takeover(url: str, sender_id: str = "", sdp_text: str = "", timeout_s: float = 1.0) -> Tuple[bool, str]:
    """Send an IS-05 v1.1 activate_immediate PATCH for Hot-Standby AoIP takeover.

    IMPORTANT: NOT LAB-CERTIFIED yet (unit/simulation verified only).
    Restricted strictly to USB-less Hot-Standby dsp-node/plugin-rack nodes.
    """
    payload: Dict[str, object] = {
        "master_enable": True,
        "activation": {"mode": "activate_immediate"},
    }
    if sender_id:
        payload["sender_id"] = sender_id
    if sdp_text:
        payload["transport_file"] = {"type": "application/sdp", "data": sdp_text}
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=data,
        headers={"Content-Type": "application/json"},
        method="PATCH",
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout_s) as resp:
            return (200 <= resp.status < 300), f"http_{resp.status}"
    except urllib.error.HTTPError as exc:
        return False, f"http_{exc.code}"
    except Exception as exc:
        return False, f"error:{exc}"


def send_osc(addr: str, types: str, *args, host: str, port: int) -> None:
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


def parse_host_port(spec: str) -> Optional[Tuple[str, int]]:
    spec = (spec or "").strip()
    if not spec or ":" not in spec:
        return None
    h, p = spec.rsplit(":", 1)
    try:
        port = int(p)
        if 1 <= port <= 65535 and h:
            return h.strip(), port
    except ValueError:
        pass
    return None


def load_shell_conf(path: Path) -> Dict[str, str]:
    cfg: Dict[str, str] = {
        "OLMS_NET_AOIP_ACTIVE": "0",
        "OLMS_NET_NODE_ROLE": "master",
        "OLMS_NET_AUDIO_NIC": "",
        "OLMS_NET_REDUNDANCY_MODE": "off",
        "OLMS_NET_MIRROR_TARGET": "",
        "OLMS_NET_MIRROR_PORT": "8096",
        "OLMS_NET_MIRROR_TARGET_IP": "",
        "OLMS_NET_FAILOVER_OSC_TARGET": "",
    }
    if path.is_file():
        for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            cfg[k.strip()] = v.strip().strip('"').strip("'")
    for k in list(cfg.keys()):
        if k in os.environ:
            cfg[k] = os.environ[k]
    return cfg


def write_status(path: Path, payload: Dict[str, object]) -> None:
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        os.replace(tmp, path)
    except OSError:
        pass


def canonical_bundle_sha256(files: Dict[str, str]) -> str:
    h = hashlib.sha256()
    for rel in sorted(files.keys()):
        h.update(rel.encode("utf-8"))
        h.update(b"\x00")
        h.update(files[rel].encode("ascii"))
        h.update(b"\x00")
    return h.hexdigest()


def collect_bundle_files(rack_dir: Path,
                         scenes_dir: Path,
                         etc_dir: Optional[Path],
                         include_master_etc: bool) -> Dict[str, str]:
    """Scan rack/scenes and (in Warm-Standby mode) readable Master console files."""
    files: Dict[str, str] = {}
    for name in ("manifest.json", "params.json"):
        p = rack_dir / name
        if p.is_file():
            files[f"rack/{name}"] = base64.b64encode(p.read_bytes()).decode("ascii")
    states_dir = rack_dir / "states"
    if states_dir.is_dir():
        for p in sorted(states_dir.glob("*.bin")):
            if p.is_file():
                files[f"rack/states/{p.name}"] = base64.b64encode(p.read_bytes()).decode("ascii")
    if scenes_dir.is_dir():
        for p in sorted(scenes_dir.glob("*.json")):
            if p.is_file():
                files[f"scenes/{p.name}"] = base64.b64encode(p.read_bytes()).decode("ascii")
    if include_master_etc and etc_dir is not None:
        for fname in ("auth.json", "hardware-profile.json"):
            ep = etc_dir / fname
            try:
                if ep.is_file():
                    files[f"master/{fname}"] = base64.b64encode(ep.read_bytes()).decode("ascii")
            except OSError:
                continue
    return files


def _safe_rel_target(rel: str, rack_dir: Path, scenes_dir: Path) -> Optional[Path]:
    parts = Path(rel).parts
    if any(part in ("", ".", "..") for part in parts):
        return None
    if rel.startswith("rack/states/") and len(parts) == 3 and parts[2].endswith(".bin"):
        return rack_dir / "states" / parts[2]
    if rel in ("rack/manifest.json", "rack/params.json"):
        return rack_dir / parts[1]
    if rel.startswith("scenes/") and len(parts) == 2 and parts[1].endswith(".json"):
        return scenes_dir / parts[1]
    if rel in ("master/auth.json", "master/hardware-profile.json"):
        # Staged under olms-owned rack/master-state/ (never writes /etc/olms as root).
        return rack_dir / "master-state" / parts[1]
    return None


def apply_bundle_files(files: Dict[str, str], rack_dir: Path, scenes_dir: Path) -> int:
    count = 0
    for rel, b64 in files.items():
        dst = _safe_rel_target(rel, rack_dir, scenes_dir)
        if dst is None:
            continue
        raw = base64.b64decode(b64.encode("ascii"))
        dst.parent.mkdir(parents=True, exist_ok=True)
        tmp = dst.with_suffix(dst.suffix + ".tmp")
        tmp.write_bytes(raw)
        os.replace(tmp, dst)
        count += 1
    return count


def send_frame(sock: socket.socket, obj: Dict[str, object]) -> None:
    raw = json.dumps(obj, separators=(",", ":")).encode("utf-8")
    if len(raw) > MAX_BUNDLE_BYTES:
        raise ValueError(f"bundle too large: {len(raw)} bytes")
    sock.sendall(struct.pack(">I", len(raw)) + raw)


def recv_exact(sock: socket.socket, n: int) -> Optional[bytes]:
    buf = bytearray()
    while len(buf) < n and not g_stop:
        try:
            chunk = sock.recv(n - len(buf))
        except socket.timeout:
            return None
        except OSError:
            return None
        if not chunk:
            return b""
        buf += chunk
    return bytes(buf) if len(buf) == n else b""


def discover_primary_ip(target_node_id: str, audio_nic: str, expected_mode: str) -> str:
    try:
        out = subprocess.check_output(
            ["avahi-browse", "-r", "-p", "-t", "_olms._tcp"],
            stderr=subprocess.DEVNULL, text=True, timeout=4,
        )
    except Exception:
        return ""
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
        kv: Dict[str, str] = {"hostname": parts[6].strip()}
        for tok in shlex.split(parts[9]):
            if "=" in tok:
                k, v = tok.split("=", 1)
                kv[k.strip()] = v.strip()
        nid = kv.get("node_id") or kv.get("hostname", "").split(".")[0]
        if kv.get("redundancy_mode") != expected_mode:
            continue
        if target_node_id and nid != target_node_id:
            continue
        return ip
    return ""


class PrimaryMirror:
    def __init__(self, node_id: str, role: str, mode: str, audio_failover: bool,
                 port: int, rack_dir: Path, scenes_dir: Path, etc_dir: Path, status_file: Path):
        self.node_id = node_id
        self.role = role
        self.mode = mode
        self.audio_failover = audio_failover
        self.mode_kind = "hot-standby-aoip" if audio_failover else "warm-standby-state-only"
        self.port = port
        self.hb_port = port + 1
        self.rack_dir = rack_dir
        self.scenes_dir = scenes_dir
        self.etc_dir = etc_dir
        self.status_file = status_file
        self.clients: List[Tuple[socket.socket, str]] = []
        self.peer_ips: Set[str] = set()
        self.revision = 0
        self.bundle_sha256 = ""
        self.last_bundle: Optional[Dict[str, object]] = None
        self.last_sync_epoch = 0.0

    def _status(self, state: str) -> None:
        write_status(self.status_file, {
            "node_id": self.node_id,
            "role": self.role,
            "redundancy_mode": self.mode,
            "mode_kind": self.mode_kind,
            "audio_failover": self.audio_failover,
            "ready_for_usb_swap": not self.audio_failover,
            "ready_for_external_aoip_hw": True,
            "mirror_target": "",
            "target_ip": sorted(self.peer_ips)[0] if self.peer_ips else "",
            "connected_peers": len(self.clients),
            "state": state,
            "standby_ready": len(self.clients) > 0,
            "revision": self.revision,
            "bundle_sha256": self.bundle_sha256,
            "last_sync_epoch": round(self.last_sync_epoch, 3),
            "heartbeat_age_ms": 0.0,
            "primary_alive": True,
            "takeover_triggered": False,
        })

    def _refresh_bundle(self) -> bool:
        files = collect_bundle_files(
            self.rack_dir,
            self.scenes_dir,
            self.etc_dir,
            include_master_etc=not self.audio_failover,
        )
        sha = canonical_bundle_sha256(files)
        if self.last_bundle is not None and sha == self.bundle_sha256:
            return False
        self.revision += 1
        self.bundle_sha256 = sha
        self.last_bundle = {
            "type": "bundle",
            "node_id": self.node_id,
            "mode_kind": self.mode_kind,
            "audio_failover": self.audio_failover,
            "revision": self.revision,
            "bundle_sha256": sha,
            "files": files,
        }
        return True

    def run(self) -> int:
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("0.0.0.0", self.port))
        srv.listen(8)
        srv.setblocking(False)

        hb_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM) if self.audio_failover else None
        self._refresh_bundle()
        self._status("waiting")
        print(f"[aoip-mirror] Primary ready (node={self.node_id}, role={self.role}, mode={self.mode}, kind={self.mode_kind}, tcp={self.port})", flush=True)

        last_scan = 0.0
        last_hb = 0.0
        last_status = 0.0
        try:
            while not g_stop:
                now = time.monotonic()
                while True:
                    try:
                        conn, addr = srv.accept()
                    except (BlockingIOError, OSError):
                        break
                    conn.settimeout(2.0)
                    peer_ip = addr[0]
                    self.clients.append((conn, peer_ip))
                    self.peer_ips.add(peer_ip)
                    if self.last_bundle is not None:
                        try:
                            send_frame(conn, self.last_bundle)
                            self.last_sync_epoch = time.time()
                        except Exception:
                            try:
                                conn.close()
                            except OSError:
                                pass
                            self.clients.pop()
                            continue
                    print(f"[aoip-mirror] Standby connected from {peer_ip} (rev={self.revision})", flush=True)
                    self._status("synced")

                if now - last_scan >= SCAN_INTERVAL_S:
                    last_scan = now
                    if self._refresh_bundle() and self.last_bundle is not None:
                        alive_clients: List[Tuple[socket.socket, str]] = []
                        for conn, pip in self.clients:
                            try:
                                send_frame(conn, self.last_bundle)
                                alive_clients.append((conn, pip))
                                self.last_sync_epoch = time.time()
                            except Exception:
                                try:
                                    conn.close()
                                except OSError:
                                    pass
                        self.clients = alive_clients
                        self.peer_ips = {p for _, p in self.clients}
                        self._status("synced" if self.clients else "waiting")

                # 15 ms UDP heartbeat strictly for Hot-Standby AoIP (never Warm-Standby state-only)
                if hb_sock is not None and (now - last_hb >= HEARTBEAT_INTERVAL_S):
                    last_hb = now
                    if self.peer_ips:
                        pkt = json.dumps({
                            "node_id": self.node_id,
                            "revision": self.revision,
                            "ts_mono_ms": round(now * 1000.0, 2),
                        }).encode("utf-8")
                        for pip in list(self.peer_ips):
                            try:
                                hb_sock.sendto(pkt, (pip, self.hb_port))
                            except OSError:
                                pass

                if now - last_status >= STATUS_INTERVAL_S:
                    last_status = now
                    self._status("synced" if self.clients else "waiting")

                time.sleep(0.005)
        finally:
            for conn, _ in self.clients:
                try:
                    conn.close()
                except OSError:
                    pass
            srv.close()
            if hb_sock is not None:
                hb_sock.close()
        return 0


class StandbyMirror:
    def __init__(self, node_id: str, role: str, mode: str, audio_failover: bool,
                 target_id: str, target_ip_override: str, audio_nic: str, port: int,
                 rack_dir: Path, scenes_dir: Path, status_file: Path,
                 local_osc_port: int, failover_osc: Optional[Tuple[str, int]],
                 nmos_takeover_url: str = "", nmos_sender_id: str = "", nmos_sdp_file: str = ""):
        self.node_id = node_id
        self.role = role
        self.mode = mode
        self.audio_failover = audio_failover
        self.mode_kind = "hot-standby-aoip" if audio_failover else "warm-standby-state-only"
        self.expected_primary_mode = "primary" if audio_failover else "state-primary"
        self.target_id = target_id
        self.target_ip_override = target_ip_override
        self.audio_nic = audio_nic
        self.port = port
        self.hb_port = port + 1
        self.rack_dir = rack_dir
        self.scenes_dir = scenes_dir
        self.status_file = status_file
        self.local_osc_port = local_osc_port
        self.failover_osc = failover_osc if audio_failover else None
        self.nmos_takeover_url = nmos_takeover_url if audio_failover else ""
        self.nmos_sender_id = nmos_sender_id if audio_failover else ""
        self.nmos_sdp_file = nmos_sdp_file if audio_failover else ""
        self.nmos_takeover_status = "disabled"

        self.target_ip = target_ip_override
        self.state = "waiting"
        self.standby_ready = False
        self.revision = 0
        self.bundle_sha256 = ""
        self.last_sync_epoch = 0.0
        self.last_hb_mono = 0.0
        self.primary_alive = False
        self.takeover_triggered = False
        self.lock = threading.Lock()
        self.demoted_from: str = ""
        self.demotion_reason: str = ""
        self.tcp_connected = False

    def _status(self, hb_age_ms: float) -> None:
        write_status(self.status_file, {
            "node_id": self.node_id,
            "role": self.role,
            "redundancy_mode": self.mode,
            "mode_kind": self.mode_kind,
            "audio_failover": self.audio_failover,
            "ready_for_usb_swap": (not self.audio_failover) and self.standby_ready,
            "ready_for_external_aoip_hw": self.standby_ready,
            "mirror_target": self.target_id,
            "target_ip": self.target_ip,
            "state": self.state,
            "standby_ready": self.standby_ready,
            "revision": self.revision,
            "bundle_sha256": self.bundle_sha256,
            "last_sync_epoch": round(self.last_sync_epoch, 3),
            "heartbeat_age_ms": round(hb_age_ms, 2) if self.audio_failover else 0.0,
            "primary_alive": self.primary_alive,
            "takeover_triggered": self.takeover_triggered if self.audio_failover else False,
            "nmos_takeover_configured": bool(self.nmos_takeover_url),
            "nmos_takeover_status": self.nmos_takeover_status if self.audio_failover else "disabled",
            "nmos_lab_certified": False,
        })

    def _tcp_reader_loop(self) -> None:
        last_discover = 0.0
        while not g_stop:
            ip = self.target_ip_override
            if not ip:
                now = time.monotonic()
                if now - last_discover >= 2.0 or not self.target_ip:
                    last_discover = now
                    ip = discover_primary_ip(self.target_id, self.audio_nic, self.expected_primary_mode)
                    if ip:
                        self.target_ip = ip
                else:
                    ip = self.target_ip
            if not ip:
                time.sleep(0.25)
                continue
            self.target_ip = ip
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.settimeout(1.5)
            try:
                sock.connect((ip, self.port))
            except OSError:
                sock.close()
                time.sleep(0.25)
                continue
            with self.lock:
                self.tcp_connected = True
                if not self.standby_ready:
                    self.state = "syncing"
            print(f"[aoip-mirror] Connected to {self.expected_primary_mode} {ip}:{self.port}", flush=True)
            sock.settimeout(0.5)
            try:
                while not g_stop:
                    hdr = recv_exact(sock, 4)
                    if hdr is None:
                        continue
                    if len(hdr) < 4:
                        break
                    (length,) = struct.unpack(">I", hdr)
                    if length == 0 or length > MAX_BUNDLE_BYTES:
                        break
                    body = bytearray()
                    ok = True
                    while len(body) < length and not g_stop:
                        try:
                            chunk = sock.recv(length - len(body))
                        except socket.timeout:
                            continue
                        except OSError:
                            ok = False
                            break
                        if not chunk:
                            ok = False
                            break
                        body += chunk
                    if not ok or len(body) != length:
                        break
                    msg = json.loads(body.decode("utf-8"))
                    if msg.get("type") != "bundle":
                        continue
                    files = msg.get("files", {})
                    if not isinstance(files, dict):
                        continue
                    expected_sha = str(msg.get("bundle_sha256", ""))
                    actual_sha = canonical_bundle_sha256(files)
                    if actual_sha != expected_sha:
                        print(f"[aoip-mirror] WARN: SHA-256 mismatch (got {actual_sha[:12]}, expected {expected_sha[:12]})", flush=True)
                        continue
                    written = apply_bundle_files(files, self.rack_dir, self.scenes_dir)
                    now = time.monotonic()
                    with self.lock:
                        self.revision = int(msg.get("revision", self.revision + 1))
                        self.bundle_sha256 = actual_sha
                        self.last_sync_epoch = time.time()
                        self.last_hb_mono = now
                        self.primary_alive = True
                        self.takeover_triggered = False
                        self.standby_ready = True
                        self.state = "synced"
                    self._status(0.0)
                    if self.local_osc_port > 0:
                        send_osc("/olms/rack/mirror_sync", "is", self.revision, actual_sha,
                                 host="127.0.0.1", port=self.local_osc_port)
                    print(f"[aoip-mirror] Synced rev={self.revision} files={written} sha={actual_sha[:12]}", flush=True)
            except Exception as exc:
                print(f"[aoip-mirror] WARN: TCP sync error: {exc}", flush=True)
            finally:
                with self.lock:
                    self.tcp_connected = False
                    if not self.audio_failover and self.standby_ready:
                        self.primary_alive = False
                        self.takeover_triggered = False
                        self.state = "standby-disconnected"
                        print("[aoip-mirror] Primary disconnected; mirrored state preserved (Warm-Standby, audio_failover=false).", flush=True)
                        self._status(0.0)
                sock.close()
                time.sleep(0.1)

    def run(self) -> int:
        hb_sock = None
        if self.audio_failover:
            hb_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            hb_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            hb_sock.bind(("0.0.0.0", self.hb_port))
            hb_sock.setblocking(False)

        self._status(999.0 if self.audio_failover else 0.0)
        t = threading.Thread(target=self._tcp_reader_loop, daemon=True)
        t.start()
        print(f"[aoip-mirror] Standby active (node={self.node_id}, role={self.role}, mode={self.mode}, kind={self.mode_kind}, target={self.target_id or self.target_ip_override})", flush=True)

        last_status = 0.0
        try:
            while not g_stop:
                now = time.monotonic()
                transitioned = False

                if hb_sock is not None:
                    got_hb = False
                    while True:
                        try:
                            data, addr = hb_sock.recvfrom(4096)
                        except (BlockingIOError, OSError):
                            break
                        try:
                            pkt = json.loads(data.decode("utf-8"))
                            if self.target_ip and addr[0] != self.target_ip and self.target_ip_override:
                                continue
                            if not self.target_id or pkt.get("node_id") == self.target_id or self.target_ip_override:
                                got_hb = True
                        except Exception:
                            continue

                    with self.lock:
                        if got_hb:
                            was_dead = self.takeover_triggered
                            self.last_hb_mono = now
                            self.primary_alive = True
                            if was_dead:
                                self.takeover_triggered = False
                                if self.standby_ready:
                                    self.state = "synced"
                                transitioned = True
                        hb_age_ms = (now - self.last_hb_mono) * 1000.0 if self.last_hb_mono > 0 else 999.0
                        if self.standby_ready and self.primary_alive and hb_age_ms >= HEARTBEAT_TIMEOUT_MS:
                            self.primary_alive = False
                            self.takeover_triggered = True
                            self.state = "takeover"
                            transitioned = True
                            print(f"[aoip-mirror] TAKEOVER TRIGGERED: primary heartbeat lost ({hb_age_ms:.1f} ms >= {HEARTBEAT_TIMEOUT_MS:.1f} ms)", flush=True)
                            if self.failover_osc is not None:
                                fh, fp = self.failover_osc
                                send_osc("/olms/rack/failover", "si", self.node_id, 1, host=fh, port=fp)
                            if self.nmos_takeover_url:
                                def _do_nmos_takeover(url: str, sid: str, sdp_path: str) -> None:
                                    sdp_txt = ""
                                    if sdp_path:
                                        try:
                                            sdp_txt = Path(sdp_path).read_text(encoding="utf-8")
                                        except OSError:
                                            sdp_txt = ""
                                    ok, detail = send_nmos_is05_takeover(url, sid, sdp_txt, timeout_s=1.0)
                                    with self.lock:
                                        self.nmos_takeover_status = f"ok:{detail}" if ok else f"failed:{detail}"
                                    print(f"[aoip-mirror] NMOS IS-05 takeover -> {self.nmos_takeover_status} (NOT LAB-CERTIFIED)", flush=True)
                                threading.Thread(
                                    target=_do_nmos_takeover,
                                    args=(self.nmos_takeover_url, self.nmos_sender_id, self.nmos_sdp_file),
                                    daemon=True,
                                ).start()

                if transitioned or (now - last_status >= STATUS_INTERVAL_S):
                    last_status = now
                    with self.lock:
                        age = (now - self.last_hb_mono) * 1000.0 if (self.audio_failover and self.last_hb_mono > 0) else 0.0
                        self._status(age)

                time.sleep(0.010 if self.audio_failover else 0.050)
        finally:
            if hb_sock is not None:
                hb_sock.close()
        return 0


def _rack_io_has_active_local_card(role: str) -> bool:
    """Return True if ADR-016 slave-host rack-io activates a local physical soundcard."""
    if role not in HOT_ROLES:
        return False
    local_modes = ("local_only", "hybrid_aoip_primary", "hybrid_local_primary")
    for env_key, default_p, field in (
        ("OLMS_RACK_IO_STATUS", "/run/olms/rack-io.json", "active_mode"),
        ("OLMS_RACK_IO_CONF", "/etc/olms/rack-io.json", "host_io_mode"),
    ):
        p = Path(os.environ.get(env_key, default_p))
        if p.is_file():
            try:
                data = json.loads(p.read_text(encoding="utf-8"))
                if str(data.get(field, "")) in local_modes:
                    return True
            except Exception:
                continue
    return False


def main() -> int:
    signal.signal(signal.SIGTERM, _handle_sig)
    signal.signal(signal.SIGINT, _handle_sig)
    _pin_core0()

    conf_path = Path(os.environ.get("OLMS_NETWORK_CONF", "/etc/olms/network.conf"))
    cfg = load_shell_conf(conf_path)
    role = cfg.get("OLMS_NET_NODE_ROLE", "master")
    mode = cfg.get("OLMS_NET_REDUNDANCY_MODE", "off")
    status_file = Path(os.environ.get("OLMS_MIRROR_STATUS_FILE", "/run/olms/mirror.json"))
    rack_dir = Path(os.environ.get("OLMS_RACK_STATE_DIR", "/var/lib/olms/rack"))
    scenes_dir = Path(os.environ.get("OLMS_SCENES_DIR", "/var/lib/olms/scenes"))
    etc_dir = Path(os.environ.get("OLMS_ETC_DIR", "/etc/olms"))
    node_id = os.environ.get("OLMS_NODE_ID") or socket.gethostname().split(".")[0]

    if mode == "off" or not mode:
        print("[aoip-mirror] OLMS_NET_REDUNDANCY_MODE=off; exiting cleanly.", flush=True)
        return 0

    if mode in HOT_MODES:
        if role not in HOT_ROLES:
            print(f"[aoip-mirror] ERROR: Hot-Standby mode '{mode}' is restricted strictly to USB-less {HOT_ROLES} (got '{role}').", file=sys.stderr, flush=True)
            write_status(status_file, {
                "node_id": node_id,
                "role": role,
                "redundancy_mode": mode,
                "audio_failover": False,
                "state": "rejected",
                "standby_ready": False,
                "error": "Hot-Standby automatic audio takeover is restricted strictly to USB-less dsp-node/plugin-rack roles.",
            })
            return 2
        if _rack_io_has_active_local_card(role):
            demoted_from = mode
            mode = "state-primary" if mode == "primary" else "state-standby"
            audio_failover = False
            print(f"[aoip-mirror] ADR-016: local physical soundcard active on {role}; demoting '{demoted_from}' -> '{mode}' (audio_failover=false).", flush=True)
            write_status(status_file, {
                "node_id": node_id,
                "role": role,
                "redundancy_mode": mode,
                "demoted_from": demoted_from,
                "demotion_reason": "local_physical_soundcard_active_no_auto_failover",
                "audio_failover": False,
                "state": "demoted_warm_standby",
                "standby_ready": False,
            })
        else:
            audio_failover = True
    elif mode in WARM_MODES:
        if role not in WARM_ROLES:
            print(f"[aoip-mirror] ERROR: Warm-Standby mode '{mode}' is allowed only on {WARM_ROLES} (got '{role}').", file=sys.stderr, flush=True)
            write_status(status_file, {
                "node_id": node_id,
                "role": role,
                "redundancy_mode": mode,
                "audio_failover": False,
                "state": "rejected",
                "standby_ready": False,
                "error": "Warm-Standby state-only mirroring is not supported for slave-stagebox.",
            })
            return 2
        audio_failover = False
    else:
        print(f"[aoip-mirror] ERROR: unknown redundancy mode '{mode}'.", file=sys.stderr, flush=True)
        return 2

    port = int(cfg.get("OLMS_NET_MIRROR_PORT", "8096") or "8096")
    if mode in ("primary", "state-primary"):
        return PrimaryMirror(node_id, role, mode, audio_failover, port, rack_dir, scenes_dir, etc_dir, status_file).run()

    local_osc_port = int(os.environ.get("OLMS_RACK_OSC_PORT", "0") or "0")
    failover_osc = parse_host_port(cfg.get("OLMS_NET_FAILOVER_OSC_TARGET", ""))
    return StandbyMirror(
        node_id=node_id,
        role=role,
        mode=mode,
        audio_failover=audio_failover,
        target_id=cfg.get("OLMS_NET_MIRROR_TARGET", ""),
        target_ip_override=cfg.get("OLMS_NET_MIRROR_TARGET_IP", ""),
        audio_nic=cfg.get("OLMS_NET_AUDIO_NIC", ""),
        port=port,
        rack_dir=rack_dir,
        scenes_dir=scenes_dir,
        status_file=status_file,
        local_osc_port=local_osc_port,
        failover_osc=failover_osc,
        nmos_takeover_url=cfg.get("OLMS_NET_NMOS_TAKEOVER_URL", ""),
        nmos_sender_id=cfg.get("OLMS_NET_NMOS_SENDER_ID", ""),
        nmos_sdp_file=cfg.get("OLMS_NET_NMOS_SDP_FILE", ""),
    ).run()


if __name__ == "__main__":
    sys.exit(main())

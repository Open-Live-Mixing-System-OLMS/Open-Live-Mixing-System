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

"""Hot-plug safe ALSA Sequencer MIDI/MCU & USB HID "More Me" bridge (Core 0).

Zero third-party Python packages required: uses ctypes against libasound.so.2
and stdlib struct/fcntl/select for opt-in /dev/input/by-path HID controllers.
Translates profiles loaded from /etc/olms/controllers/*.json (MCU, Generic MIDI,
and HID "More Me") bidirectionally against the OLMS external OSC hub (:8001) or
direct Slave olms-engine (:3819) for headless HID nodes.
"""

import argparse
import ctypes
import json
import os
import re
import select
import signal
import socket
import sys
import time
from pathlib import Path

_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

from hid_more_me import HidMoreMeManager, osc_decode, osc_encode, probe_hid

# ALSA sequencer constants (linux/sound/asequencer.h)
SND_SEQ_OPEN_DUPLEX = 3
SND_SEQ_PORT_CAP_READ = 1 << 0
SND_SEQ_PORT_CAP_WRITE = 1 << 1
SND_SEQ_PORT_CAP_SUBS_READ = 1 << 5
SND_SEQ_PORT_CAP_SUBS_WRITE = 1 << 6
SND_SEQ_PORT_TYPE_MIDI_GENERIC = 1 << 1
SND_SEQ_PORT_TYPE_APPLICATION = 1 << 20

SND_SEQ_EVENT_NOTEON = 6
SND_SEQ_EVENT_NOTEOFF = 7
SND_SEQ_EVENT_CONTROLLER = 10
SND_SEQ_EVENT_PITCHBEND = 13
SND_SEQ_EVENT_START = 30
SND_SEQ_EVENT_CONTINUE = 31
SND_SEQ_EVENT_STOP = 32
SND_SEQ_EVENT_CLOCK = 36
SND_SEQ_ADDRESS_UNKNOWN = 253
SND_SEQ_ADDRESS_SUBSCRIBERS = 254
SND_SEQ_QUEUE_DIRECT = 253


class SndSeqAddr(ctypes.Structure):
    _fields_ = [("client", ctypes.c_ubyte), ("port", ctypes.c_ubyte)]


class SndSeqEvNote(ctypes.Structure):
    _fields_ = [
        ("channel", ctypes.c_ubyte),
        ("note", ctypes.c_ubyte),
        ("velocity", ctypes.c_ubyte),
        ("off_velocity", ctypes.c_ubyte),
        ("duration", ctypes.c_uint32),
    ]


class SndSeqEvCtrl(ctypes.Structure):
    _fields_ = [
        ("channel", ctypes.c_ubyte),
        ("unused", ctypes.c_ubyte * 3),
        ("param", ctypes.c_uint32),
        ("value", ctypes.c_int32),
    ]


class SndSeqEvData(ctypes.Union):
    _fields_ = [
        ("note", SndSeqEvNote),
        ("control", SndSeqEvCtrl),
        ("raw8", ctypes.c_ubyte * 12),
    ]


class SndSeqEvent(ctypes.Structure):
    _fields_ = [
        ("type", ctypes.c_ubyte),
        ("flags", ctypes.c_ubyte),
        ("tag", ctypes.c_ubyte),
        ("queue", ctypes.c_ubyte),
        ("time", ctypes.c_uint64),
        ("source", SndSeqAddr),
        ("dest", SndSeqAddr),
        ("data", SndSeqEvData),
    ]



class MidiClockTracker:
    """Jitter-smoothed MIDI Clock (0xF8, 24 PPQN) BPM tracker with outlier rejection.

    Produces throttled UDP BPM updates (max 5 Hz on >=0.15 BPM delta) plus a 2 Hz
    heartbeat while active. Stops heartbeats on STOP or disconnect so olms-control-hub
    triggers loss-of-clock BPM freeze cleanly.
    """

    PPQN = 24
    MIN_BPM = 30.0
    MAX_BPM = 300.0
    DEADBAND_BPM = 0.15
    MIN_SEND_INTERVAL_S = 0.20
    HEARTBEAT_INTERVAL_S = 0.50
    OUTLIER_RATIO = 0.35
    EMA_ALPHA = 0.25

    def __init__(self):
        self.last_pulse_ns = None
        self.intervals_ns = []
        self.bpm = None
        self.last_sent_bpm = None
        self.last_sent_s = 0.0
        self.active = False

    def reset(self):
        self.last_pulse_ns = None
        self.intervals_ns.clear()
        self.active = False

    def on_stop(self):
        self.reset()

    def on_start(self):
        self.intervals_ns.clear()
        self.last_pulse_ns = None
        self.active = True

    def on_clock(self, now_ns: int):
        """Ingest a single 0xF8 MIDI Clock pulse. Returns BPM float if hub should be updated."""
        self.active = True
        if self.last_pulse_ns is None:
            self.last_pulse_ns = now_ns
            return None
        dt = now_ns - self.last_pulse_ns
        self.last_pulse_ns = now_ns
        # Valid 24 PPQN pulse interval for 30..300 BPM is 8.33 ms .. 83.33 ms
        if dt < 6_000_000 or dt > 120_000_000:
            return None

        if len(self.intervals_ns) >= 6:
            ordered = sorted(self.intervals_ns)
            med = ordered[len(ordered) // 2]
            if med > 0 and abs(dt - med) > self.OUTLIER_RATIO * med:
                return None

        self.intervals_ns.append(dt)
        if len(self.intervals_ns) > self.PPQN:
            del self.intervals_ns[0]
        if len(self.intervals_ns) < 4:
            return None

        avg_dt_s = (sum(self.intervals_ns) / len(self.intervals_ns)) * 1e-9
        inst_bpm = 60.0 / (avg_dt_s * self.PPQN)
        if inst_bpm < self.MIN_BPM or inst_bpm > self.MAX_BPM:
            return None

        if self.bpm is None:
            self.bpm = inst_bpm
        else:
            self.bpm = (1.0 - self.EMA_ALPHA) * self.bpm + self.EMA_ALPHA * inst_bpm

        now_s = now_ns * 1e-9
        if self.last_sent_bpm is None:
            self.last_sent_bpm = self.bpm
            self.last_sent_s = now_s
            return self.bpm
        delta = abs(self.bpm - self.last_sent_bpm)
        elapsed = now_s - self.last_sent_s
        if (delta >= self.DEADBAND_BPM and elapsed >= self.MIN_SEND_INTERVAL_S) or elapsed >= self.HEARTBEAT_INTERVAL_S:
            self.last_sent_bpm = self.bpm
            self.last_sent_s = now_s
            return self.bpm
        return None


class AlsaMidiBridge:
    def __init__(self, ctrl_dir: Path, osc_host: str, osc_port: int, tempo_osc_port: int = 8091):
        self.ctrl_dir = ctrl_dir
        self.osc_target = (osc_host, osc_port)
        self.tempo_osc_target = ("127.0.0.1", tempo_osc_port)
        self.midi_clock = MidiClockTracker()
        self.running = True
        self.profiles = []
        self.connected = {}  # (client, port) -> {"profile": dict, "name": str}
        self.mute_state = {}  # slot 1..8 -> int 0/1
        self.solo_state = {}  # slot 1..8 -> int 0/1
        self.master_mute = 0
        self.last_scan = 0.0
        self.last_reg = 0.0

        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.setblocking(False)

        self.alsa = ctypes.CDLL("libasound.so.2")
        self._bind_alsa()
        self.seq = ctypes.c_void_p()
        rc = self.alsa.snd_seq_open(ctypes.byref(self.seq), b"default", SND_SEQ_OPEN_DUPLEX, 0)
        if rc < 0:
            raise RuntimeError(f"snd_seq_open failed: {rc}")
        self.alsa.snd_seq_nonblock(self.seq, 1)
        self.alsa.snd_seq_set_client_name(self.seq, b"OLMS Controller Bridge")
        self.client_id = self.alsa.snd_seq_client_id(self.seq)
        caps = (
            SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_WRITE |
            SND_SEQ_PORT_CAP_SUBS_READ | SND_SEQ_PORT_CAP_SUBS_WRITE
        )
        ptype = SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION
        self.port_id = self.alsa.snd_seq_create_simple_port(self.seq, b"OLMS-MIDI-IO", caps, ptype)
        if self.port_id < 0:
            raise RuntimeError(f"snd_seq_create_simple_port failed: {self.port_id}")

        self.status_file = Path(os.environ.get("OLMS_CONTROLLERS_STATUS_FILE", "/run/olms/controllers.json"))
        self.last_status_sig = ""
        self.last_status_ts = 0.0
        self.hid = HidMoreMeManager(ctrl_dir)

        self.load_profiles()
        self.hid.load_profiles(force=True)

    def _bind_alsa(self):
        a = self.alsa
        a.snd_seq_open.argtypes = [ctypes.POINTER(ctypes.c_void_p), ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
        a.snd_seq_open.restype = ctypes.c_int
        a.snd_seq_close.argtypes = [ctypes.c_void_p]
        a.snd_seq_close.restype = ctypes.c_int
        a.snd_seq_nonblock.argtypes = [ctypes.c_void_p, ctypes.c_int]
        a.snd_seq_set_client_name.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        a.snd_seq_client_id.argtypes = [ctypes.c_void_p]
        a.snd_seq_client_id.restype = ctypes.c_int
        a.snd_seq_create_simple_port.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_uint, ctypes.c_uint]
        a.snd_seq_create_simple_port.restype = ctypes.c_int
        a.snd_seq_client_info_sizeof.restype = ctypes.c_size_t
        a.snd_seq_port_info_sizeof.restype = ctypes.c_size_t
        a.snd_seq_port_subscribe_sizeof.restype = ctypes.c_size_t
        a.snd_seq_client_info_get_client.argtypes = [ctypes.c_void_p]
        a.snd_seq_client_info_get_client.restype = ctypes.c_int
        a.snd_seq_client_info_get_name.argtypes = [ctypes.c_void_p]
        a.snd_seq_client_info_get_name.restype = ctypes.c_char_p
        a.snd_seq_client_info_set_client.argtypes = [ctypes.c_void_p, ctypes.c_int]
        a.snd_seq_port_info_get_client.argtypes = [ctypes.c_void_p]
        a.snd_seq_port_info_get_client.restype = ctypes.c_int
        a.snd_seq_port_info_get_port.argtypes = [ctypes.c_void_p]
        a.snd_seq_port_info_get_port.restype = ctypes.c_int
        a.snd_seq_port_info_get_name.argtypes = [ctypes.c_void_p]
        a.snd_seq_port_info_get_name.restype = ctypes.c_char_p
        a.snd_seq_port_info_get_capability.argtypes = [ctypes.c_void_p]
        a.snd_seq_port_info_get_capability.restype = ctypes.c_uint
        a.snd_seq_port_info_set_client.argtypes = [ctypes.c_void_p, ctypes.c_int]
        a.snd_seq_port_info_set_port.argtypes = [ctypes.c_void_p, ctypes.c_int]
        a.snd_seq_query_next_client.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        a.snd_seq_query_next_client.restype = ctypes.c_int
        a.snd_seq_query_next_port.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        a.snd_seq_query_next_port.restype = ctypes.c_int
        a.snd_seq_port_subscribe_set_sender.argtypes = [ctypes.c_void_p, ctypes.POINTER(SndSeqAddr)]
        a.snd_seq_port_subscribe_set_dest.argtypes = [ctypes.c_void_p, ctypes.POINTER(SndSeqAddr)]
        a.snd_seq_subscribe_port.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        a.snd_seq_subscribe_port.restype = ctypes.c_int
        a.snd_seq_unsubscribe_port.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        a.snd_seq_unsubscribe_port.restype = ctypes.c_int
        a.snd_seq_event_input.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.POINTER(SndSeqEvent))]
        a.snd_seq_event_input.restype = ctypes.c_int
        a.snd_seq_event_output_direct.argtypes = [ctypes.c_void_p, ctypes.POINTER(SndSeqEvent)]
        a.snd_seq_event_output_direct.restype = ctypes.c_int

    def load_profiles(self):
        loaded = []
        if not self.ctrl_dir.is_dir():
            self.profiles = []
            return
        for f in sorted(self.ctrl_dir.glob("*.json")):
            try:
                obj = json.loads(f.read_text(encoding="utf-8"))
                if obj.get("enabled", True) and obj.get("protocol") in ("mcu", "generic_midi", "midi_clock"):
                    pat = obj.get("match_name", "")
                    obj["_re"] = re.compile(pat, re.IGNORECASE) if pat else None
                    loaded.append(obj)
            except Exception as exc:
                print(f"[OLMS CTRL BRIDGE] Ignoring invalid {f.name}: {exc}", flush=True)
        self.profiles = loaded

    def _subscribe_pair(self, sender: SndSeqAddr, dest: SndSeqAddr, unsub: bool = False):
        sub = ctypes.create_string_buffer(self.alsa.snd_seq_port_subscribe_sizeof())
        self.alsa.snd_seq_port_subscribe_set_sender(sub, ctypes.byref(sender))
        self.alsa.snd_seq_port_subscribe_set_dest(sub, ctypes.byref(dest))
        if unsub:
            return self.alsa.snd_seq_unsubscribe_port(self.seq, sub)
        return self.alsa.snd_seq_subscribe_port(self.seq, sub)

    def scan_hotplug(self):
        cinfo = ctypes.create_string_buffer(self.alsa.snd_seq_client_info_sizeof())
        pinfo = ctypes.create_string_buffer(self.alsa.snd_seq_port_info_sizeof())
        self.alsa.snd_seq_client_info_set_client(cinfo, -1)
        present = {}
        while self.alsa.snd_seq_query_next_client(self.seq, cinfo) >= 0:
            cid = self.alsa.snd_seq_client_info_get_client(cinfo)
            if cid in (0, self.client_id):
                continue
            cname = (self.alsa.snd_seq_client_info_get_name(cinfo) or b"").decode("utf-8", errors="ignore")
            self.alsa.snd_seq_port_info_set_client(pinfo, cid)
            self.alsa.snd_seq_port_info_set_port(pinfo, -1)
            while self.alsa.snd_seq_query_next_port(self.seq, pinfo) >= 0:
                pid = self.alsa.snd_seq_port_info_get_port(pinfo)
                pname = (self.alsa.snd_seq_port_info_get_name(pinfo) or b"").decode("utf-8", errors="ignore")
                caps = self.alsa.snd_seq_port_info_get_capability(pinfo)
                full_name = f"{cname}:{pname}"
                if not (caps & (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_WRITE)):
                    continue
                for prof in self.profiles:
                    rx = prof.get("_re")
                    if rx and rx.search(full_name):
                        present[(cid, pid)] = {"profile": prof, "name": full_name, "caps": caps}
                        break

        # Disconnect gone devices cleanly
        for key in list(self.connected.keys()):
            if key not in present:
                info = self.connected.pop(key)
                if info["profile"].get("midi_clock_enabled", info["profile"].get("protocol") == "midi_clock"):
                    self.midi_clock.reset()
                print(f"[OLMS CTRL BRIDGE] Disconnected {info['name']} ({key[0]}:{key[1]})", flush=True)

        # Connect newly appeared devices
        me = SndSeqAddr(self.client_id, self.port_id)
        for key, info in present.items():
            if key in self.connected:
                continue
            peer = SndSeqAddr(key[0], key[1])
            caps = info["caps"]
            if caps & SND_SEQ_PORT_CAP_SUBS_READ:
                self._subscribe_pair(peer, me)
            if caps & SND_SEQ_PORT_CAP_SUBS_WRITE:
                self._subscribe_pair(me, peer)
            self.connected[key] = info
            print(f"[OLMS CTRL BRIDGE] Connected {info['name']} -> profile={info['profile']['id']}", flush=True)
            self.register_osc(info["profile"]["id"])

    def register_osc(self, profile_id="mcu-8ch"):
        try:
            pkt = osc_encode("/olms/ext/register", profile_id)
            self.sock.sendto(pkt, self.osc_target)
        except OSError:
            pass

    def send_osc(self, address: str, *args):
        try:
            pkt = osc_encode(address, *args)
            self.sock.sendto(pkt, self.osc_target)
        except OSError:
            pass

    def send_tempo_osc(self, address: str, *args):
        try:
            pkt = osc_encode(address, *args)
            self.sock.sendto(pkt, self.tempo_osc_target)
        except OSError:
            pass

    def send_midi_event(self, ev_type: int, channel: int, param: int, value: int):
        ev = SndSeqEvent()
        ev.type = ev_type
        ev.flags = 0
        ev.queue = SND_SEQ_QUEUE_DIRECT
        ev.source = SndSeqAddr(self.client_id, self.port_id)
        ev.dest = SndSeqAddr(SND_SEQ_ADDRESS_SUBSCRIBERS, 0)
        if ev_type in (SND_SEQ_EVENT_NOTEON, SND_SEQ_EVENT_NOTEOFF):
            ev.data.note.channel = channel & 0x0F
            ev.data.note.note = param & 0x7F
            ev.data.note.velocity = max(0, min(127, value))
        else:
            ev.data.control.channel = channel & 0x0F
            ev.data.control.param = param
            ev.data.control.value = value
        self.alsa.snd_seq_event_output_direct(self.seq, ctypes.byref(ev))

    def handle_midi_event(self, ev: SndSeqEvent):
        key = (ev.source.client, ev.source.port)
        conn = self.connected.get(key)
        if not conn:
            return
        prof = conn["profile"]
        proto = prof.get("protocol")

        # Optional MIDI Clock (0xF8) ingestion on Core 0
        clock_on = bool(prof.get("midi_clock_enabled", proto == "midi_clock"))
        if clock_on:
            if ev.type == SND_SEQ_EVENT_CLOCK:
                bpm = self.midi_clock.on_clock(time.monotonic_ns())
                if bpm is not None:
                    self.send_tempo_osc("/olms/tempo/midi_clock_bpm", float(bpm))
                return
            if ev.type in (SND_SEQ_EVENT_START, SND_SEQ_EVENT_CONTINUE):
                self.midi_clock.on_start()
                return
            if ev.type == SND_SEQ_EVENT_STOP:
                self.midi_clock.on_stop()
                return

        # Optional MIDI Note/CC Tap Tempo trigger
        tap_note = prof.get("tap_tempo_note")
        tap_cc = prof.get("tap_tempo_cc")
        if tap_note is not None and ev.type == SND_SEQ_EVENT_NOTEON and ev.data.note.velocity > 0:
            if int(ev.data.note.note) == int(tap_note):
                self.send_tempo_osc("/olms/tempo/tap")
                return
        if tap_cc is not None and ev.type == SND_SEQ_EVENT_CONTROLLER:
            if int(ev.data.control.param) == int(tap_cc) and int(ev.data.control.value) >= 64:
                self.send_tempo_osc("/olms/tempo/tap")
                return

        if proto == "midi_clock":
            return

        if proto == "mcu":
            faders = int(prof.get("fader_count", 8))
            mch = int(prof.get("master_channel", 8))
            mute_base = int(prof.get("mute_note_base", 16))
            solo_base = int(prof.get("solo_note_base", 8))
            bprev = int(prof.get("bank_prev_note", 46))
            bnext = int(prof.get("bank_next_note", 47))

            if ev.type == SND_SEQ_EVENT_PITCHBEND:
                ch = ev.data.control.channel
                norm = max(0.0, min(1.0, (ev.data.control.value + 8192) / 16383.0))
                if 0 <= ch < faders:
                    self.send_osc(f"/olms/ext/ch/{ch + 1}/fader", float(norm))
                elif ch == mch:
                    self.send_osc("/olms/ext/master/fader", float(norm))
            elif ev.type == SND_SEQ_EVENT_NOTEON and ev.data.note.velocity > 0:
                note = ev.data.note.note
                if mute_base <= note < mute_base + faders:
                    slot = note - mute_base + 1
                    nxt = 0 if self.mute_state.get(slot, 0) else 1
                    self.mute_state[slot] = nxt
                    self.send_osc(f"/olms/ext/ch/{slot}/mute", int(nxt))
                elif solo_base <= note < solo_base + faders:
                    slot = note - solo_base + 1
                    nxt = 0 if self.solo_state.get(slot, 0) else 1
                    self.solo_state[slot] = nxt
                    self.send_osc(f"/olms/ext/ch/{slot}/solo", int(nxt))
                elif note == bprev:
                    self.send_osc("/olms/ext/bank/prev", 1)
                elif note == bnext:
                    self.send_osc("/olms/ext/bank/next", 1)

        elif proto == "generic_midi":
            faders = int(prof.get("fader_count", 8))
            fbase = int(prof.get("fader_cc_base", 1))
            mcc = int(prof.get("master_cc", 9))
            mbase = int(prof.get("mute_cc_base", 16))
            mnote_base = int(prof.get("mute_note_base", 0))
            sbase = int(prof.get("solo_cc_base", 24))
            bprev_cc = int(prof.get("bank_prev_cc", 32))
            bnext_cc = int(prof.get("bank_next_cc", 33))

            if ev.type == SND_SEQ_EVENT_CONTROLLER:
                cc = ev.data.control.param
                val = ev.data.control.value
                norm = max(0.0, min(1.0, val / 127.0))
                if fbase <= cc < fbase + faders:
                    self.send_osc(f"/olms/ext/ch/{cc - fbase + 1}/fader", float(norm))
                elif cc == mcc:
                    self.send_osc("/olms/ext/master/fader", float(norm))
                elif mbase <= cc < mbase + faders:
                    slot = cc - mbase + 1
                    iv = 1 if val >= 64 else 0
                    self.mute_state[slot] = iv
                    self.send_osc(f"/olms/ext/ch/{slot}/mute", int(iv))
                elif sbase <= cc < sbase + faders:
                    slot = cc - sbase + 1
                    iv = 1 if val >= 64 else 0
                    self.solo_state[slot] = iv
                    self.send_osc(f"/olms/ext/ch/{slot}/solo", int(iv))
                elif cc == bprev_cc and val >= 64:
                    self.send_osc("/olms/ext/bank/prev", 1)
                elif cc == bnext_cc and val >= 64:
                    self.send_osc("/olms/ext/bank/next", 1)
            elif ev.type == SND_SEQ_EVENT_NOTEON and ev.data.note.velocity > 0:
                note = ev.data.note.note
                if mnote_base <= note < mnote_base + faders:
                    slot = note - mnote_base + 1
                    nxt = 0 if self.mute_state.get(slot, 0) else 1
                    self.mute_state[slot] = nxt
                    self.send_osc(f"/olms/ext/ch/{slot}/mute", int(nxt))

    def handle_osc_feedback(self, data: bytes):
        parsed = osc_decode(data)
        if not parsed:
            return
        addr, args = parsed
        if not args:
            return
        v0 = args[0]

        m = re.match(r"^/olms/ext/ch/(\d+)/(fader|mute|solo)$", addr)
        if m:
            slot = int(m.group(1))
            act = m.group(2)
            if act == "mute":
                self.mute_state[slot] = 1 if float(v0) >= 0.5 else 0
            elif act == "solo":
                self.solo_state[slot] = 1 if float(v0) >= 0.5 else 0
            for conn in list(self.connected.values()):
                prof = conn["profile"]
                if prof.get("feedback", True) is False:
                    continue
                if prof.get("protocol") == "mcu":
                    if act == "fader":
                        pb = int(round(max(0.0, min(1.0, float(v0))) * 16383.0)) - 8192
                        self.send_midi_event(SND_SEQ_EVENT_PITCHBEND, slot - 1, 0, pb)
                    elif act == "mute":
                        vel = 127 if self.mute_state[slot] else 0
                        self.send_midi_event(SND_SEQ_EVENT_NOTEON, 0, int(prof.get("mute_note_base", 16)) + slot - 1, vel)
                    elif act == "solo":
                        vel = 127 if self.solo_state[slot] else 0
                        self.send_midi_event(SND_SEQ_EVENT_NOTEON, 0, int(prof.get("solo_note_base", 8)) + slot - 1, vel)
                elif prof.get("protocol") == "generic_midi":
                    mch = int(prof.get("midi_channel", 0))
                    if act == "fader":
                        ccv = int(round(max(0.0, min(1.0, float(v0))) * 127.0))
                        self.send_midi_event(SND_SEQ_EVENT_CONTROLLER, mch, int(prof.get("fader_cc_base", 1)) + slot - 1, ccv)
                    elif act == "mute":
                        ccv = 127 if self.mute_state[slot] else 0
                        self.send_midi_event(SND_SEQ_EVENT_CONTROLLER, mch, int(prof.get("mute_cc_base", 16)) + slot - 1, ccv)
            return

        m = re.match(r"^/olms/ext/master/(fader|mute)$", addr)
        if m:
            act = m.group(1)
            if act == "mute":
                self.master_mute = 1 if float(v0) >= 0.5 else 0
            for conn in list(self.connected.values()):
                prof = conn["profile"]
                if prof.get("feedback", True) is False:
                    continue
                if prof.get("protocol") == "mcu" and act == "fader":
                    pb = int(round(max(0.0, min(1.0, float(v0))) * 16383.0)) - 8192
                    self.send_midi_event(SND_SEQ_EVENT_PITCHBEND, int(prof.get("master_channel", 8)), 0, pb)
                elif prof.get("protocol") == "generic_midi" and act == "fader":
                    ccv = int(round(max(0.0, min(1.0, float(v0))) * 127.0))
                    self.send_midi_event(SND_SEQ_EVENT_CONTROLLER, int(prof.get("midi_channel", 0)), int(prof.get("master_cc", 9)), ccv)

    def write_status(self, force: bool = False, running: bool = True):
        now = time.monotonic()
        if not force and (now - self.last_status_ts) < 0.5:
            return
        hid_status = self.hid.get_status()
        sig = json.dumps({
            "running": running,
            "midi": sorted(v["name"] for v in self.connected.values()),
            "hid": hid_status,
        }, sort_keys=True)
        if not force and sig == self.last_status_sig and (now - self.last_status_ts) < 5.0:
            return
        payload = {
            "updated_at": time.time(),
            "running": running,
            "osc_hub": f"{self.osc_target[0]}:{self.osc_target[1]}",
            "midi_connected": [
                {"name": v["name"], "profile": v["profile"].get("id", "")}
                for v in self.connected.values()
            ],
            "hid": hid_status,
        }
        try:
            self.status_file.parent.mkdir(parents=True, exist_ok=True)
            tmp = self.status_file.with_suffix(".tmp")
            tmp.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
            os.replace(tmp, self.status_file)
            self.last_status_sig = sig
            self.last_status_ts = now
        except OSError:
            pass

    def run(self):
        print(f"[OLMS CTRL BRIDGE] Started ALSA seq {self.client_id}:{self.port_id} -> OSC {self.osc_target[0]}:{self.osc_target[1]}", flush=True)
        self.register_osc("mcu-8ch")
        self.hid.scan_hotplug()
        self.write_status(force=True, running=True)
        ev_ptr = ctypes.POINTER(SndSeqEvent)()
        while self.running:
            now = time.monotonic()
            if now - self.last_scan >= 0.8:
                self.last_scan = now
                self.scan_hotplug()
                self.hid.load_profiles()
                self.hid.scan_hotplug()
                self.write_status(force=False, running=True)
            if now - self.last_reg >= 30.0:
                self.last_reg = now
                self.register_osc("mcu-8ch")
                self.hid.refresh_registrations()

            # Drain ALSA MIDI events (non-blocking)
            while True:
                rc = self.alsa.snd_seq_event_input(self.seq, ctypes.byref(ev_ptr))
                if rc < 0 or not ev_ptr:
                    break
                try:
                    self.handle_midi_event(ev_ptr.contents)
                except Exception as exc:
                    print(f"[OLMS CTRL BRIDGE] MIDI handle error: {exc}", flush=True)

            # Drain OSC feedback packets and opt-in HID events
            sock_fd = self.sock.fileno()
            watch_fds = [sock_fd] + self.hid.select_fds()
            try:
                rlist, _, _ = select.select(watch_fds, [], [], 0.02)
            except (OSError, ValueError):
                rlist = []
            hid_activity = False
            for rfd in rlist:
                if rfd == sock_fd:
                    while True:
                        try:
                            pkt, _ = self.sock.recvfrom(4096)
                            self.handle_osc_feedback(pkt)
                        except BlockingIOError:
                            break
                        except OSError:
                            break
                else:
                    self.hid.handle_readable(rfd)
                    hid_activity = True
            if hid_activity:
                self.write_status(force=False, running=True)

        try:
            self.hid.close_all()
            self.write_status(force=True, running=False)
            self.send_osc("/olms/ext/unregister", 1)
            self.sock.close()
            self.alsa.snd_seq_close(self.seq)
        except Exception:
            pass
        print("[OLMS CTRL BRIDGE] Stopped cleanly.", flush=True)


def main():
    parser = argparse.ArgumentParser(add_help=True)
    parser.add_argument("--probe-hid", action="store_true", help="List /dev/input/by-path HID devices")
    parser.add_argument("--listen", type=float, default=0.0, help="Listen N seconds for scroll wheel events")
    parser.add_argument("--json", action="store_true", help="Output JSON for --probe-hid")
    parser.add_argument("--tempo-osc-port", type=int, default=int(os.environ.get("OLMS_CONTROL_HUB_OSC_PORT", "8091")), help="Control Hub OSC UDP port for tempo")
    args = parser.parse_args()
    if args.probe_hid:
        sys.exit(probe_hid(listen_secs=max(0.0, args.listen), as_json=args.json))

    ctrl_dir = Path(os.environ.get("OLMS_CONTROLLERS_DIR", "/etc/olms/controllers"))
    osc_port = int(os.environ.get("OLMS_CTRL_OSC_PORT", "8001"))
    bridge = AlsaMidiBridge(ctrl_dir, "127.0.0.1", osc_port, tempo_osc_port=args.tempo_osc_port)

    def _stop(_signum, _frame):
        bridge.running = False

    signal.signal(signal.SIGTERM, _stop)
    signal.signal(signal.SIGINT, _stop)
    bridge.run()


if __name__ == "__main__":
    main()

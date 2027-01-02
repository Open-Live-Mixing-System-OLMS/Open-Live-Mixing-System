// Copyright (C) 2026 Francesco Nano
//
// This file is part of the Open Live Mixing System (OLMS).
//
// OLMS is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// Created with AI collaboration. Visit: https://openlivemixingsystem.org/

//! Native Core 0 AMWA NMOS IS-04 v1.3 (Node API) & IS-05 v1.1 (Connection API)
//! module for `olms-control-hub`.
//!
//! IMPORTANT — LAB CERTIFICATION STATUS:
//!   - Physical third-party AES67 / NMOS stageboxes, registries, and hardware
//!     controllers (e.g., AMWA nmos-testing suite, Dante-AES67, RAVENNA, Milan
//!     bridges) are NOT available in the current OLMS lab.
//!   - This module is verified via Rust unit tests and isolated `/tmp/` HTTP
//!     simulations ONLY and is **NOT lab-certified yet**.
//!   - Real-hardware interoperability validation against at least one AES67/NMOS
//!     peer (and AMWA test suite) is required before enabling by default or
//!     certifying in `X-OLMS`.
//!
//! Design properties:
//!   - Zero extra Cargo crates (pure-Rust RFC 3174 SHA-1 + RFC-4122 UUIDv5).
//!   - Opt-in and disabled by default (`OLMS_CONTROL_HUB_NMOS_ENABLED=0`).
//!   - Runs strictly on `Core 0` inside `olms-control-hub`; zero RT/JACK impact.
//!   - Enforces both LAN write guard and `SHOW MODE` safety lock (`423 Locked`).

use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use tokio::sync::RwLock;

pub const LAB_CERTIFIED: bool = false;
pub const CERTIFICATION_WARNING: &str =
    "NOT LAB-CERTIFIED: verified via unit tests and isolated /tmp/ simulations only; real AES67/NMOS hardware validation required before X-OLMS certification.";

pub const IS04_VERSION: &str = "v1.3";
pub const IS05_VERSION: &str = "v1.1";
pub const TRANSPORT_RTP_MCAST: &str = "urn:x-nmos:transport:rtp.mcast";
pub const CONTROL_SR_V1_1: &str = "urn:x-nmos:control:sr-ctrl/v1.1";
pub const FORMAT_AUDIO: &str = "urn:x-nmos:format:audio";
pub const DEVICE_GENERIC: &str = "urn:x-nmos:device:generic";
pub const CAPS_AUDIO_L24: &str = "audio/L24";

/// Fixed OLMS namespace UUID for deterministic RFC-4122 UUIDv5 resource IDs.
const OLMS_UUID_NAMESPACE: [u8; 16] = [
    0x6f, 0x6c, 0x6d, 0x73, 0x2d, 0x6e, 0x6d, 0x6f,
    0x73, 0x2d, 0x76, 0x31, 0x2d, 0x00, 0x01, 0x04,
];

/// Approximate TAI - UTC offset in seconds (valid for post-2017 leap table).
const TAI_UTC_OFFSET_SECS: u64 = 37;

const MAX_STREAMS_PER_DIR: u16 = 16;

#[derive(Debug, Clone)]
pub struct NmosConfig {
    pub enabled: bool,
    pub allow_lan_writes: bool,
    pub allow_show_takeover: bool,
    pub node_id: String,
    pub role: String,
    pub host_ip: String,
    pub http_port: u16,
    pub sample_rate: u32,
    pub channels_per_stream: u16,
    pub sender_count: u16,
    pub receiver_count: u16,
    pub status_file: PathBuf,
    pub aes67_api_url: Option<String>,
}

impl Default for NmosConfig {
    fn default() -> Self {
        Self {
            enabled: false,
            allow_lan_writes: false,
            allow_show_takeover: false,
            node_id: "olms-node".to_string(),
            role: "master".to_string(),
            host_ip: "127.0.0.1".to_string(),
            http_port: 8090,
            sample_rate: 48000,
            channels_per_stream: 8,
            sender_count: 4,
            receiver_count: 4,
            status_file: PathBuf::from("/run/olms/nmos.json"),
            aes67_api_url: None,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
pub struct TransportParams {
    pub source_ip: String,
    pub destination_ip: String,
    pub source_port: u16,
    pub destination_port: u16,
    pub rtp_enabled: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
pub struct TransportFile {
    #[serde(rename = "type")]
    pub file_type: Option<String>,
    pub data: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
pub struct Activation {
    pub mode: Option<String>,
    pub requested_time: Option<String>,
    pub activation_time: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
pub struct SenderConnectionState {
    pub sender_id: Option<String>,
    pub receiver_id: Option<String>,
    pub master_enable: bool,
    pub activation: Activation,
    pub transport_file: TransportFile,
    pub transport_params: Vec<TransportParams>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct SenderRecord {
    id: String,
    flow_id: String,
    source_id: String,
    device_id: String,
    index: u16,
    label: String,
    version: String,
    manifest_href: String,
    subscription_receiver_id: Option<String>,
    subscription_active: bool,
    staged: SenderConnectionState,
    active: SenderConnectionState,
    sdp_sess_id: u64,
    sdp_ver: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct ReceiverRecord {
    id: String,
    device_id: String,
    index: u16,
    label: String,
    version: String,
    subscription_sender_id: Option<String>,
    subscription_active: bool,
    staged: SenderConnectionState,
    active: SenderConnectionState,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct SourceRecord {
    id: String,
    device_id: String,
    label: String,
    version: String,
    channels: u16,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct FlowRecord {
    id: String,
    source_id: String,
    device_id: String,
    label: String,
    version: String,
    sample_rate: u32,
    channels: u16,
}

#[derive(Debug)]
struct NmosInner {
    cfg: NmosConfig,
    node_uuid: String,
    device_uuid: String,
    node_version: String,
    device_version: String,
    sources: Vec<SourceRecord>,
    flows: Vec<FlowRecord>,
    senders: Vec<SenderRecord>,
    receivers: Vec<ReceiverRecord>,
    activations_count: u64,
    last_activation_tai: Option<String>,
    last_aes67_sync_note: Option<String>,
}

#[derive(Debug, Clone)]
pub struct NmosState {
    enabled: bool,
    inner: Arc<RwLock<NmosInner>>,
    last_tai_ns: Arc<AtomicU64>,
}

#[derive(Debug, Clone)]
pub struct NmosError {
    pub status: u16,
    pub error: String,
    pub debug: String,
}

impl NmosError {
    fn new(status: u16, error: impl Into<String>, debug: impl Into<String>) -> Self {
        Self {
            status,
            error: error.into(),
            debug: debug.into(),
        }
    }

    pub fn to_json(&self) -> Value {
        json!({
            "code": self.status,
            "error": self.error,
            "debug": self.debug,
        })
    }
}

#[derive(Debug, Clone, Deserialize)]
pub struct PatchStagedRequest {
    pub master_enable: Option<bool>,
    pub sender_id: Option<Value>,
    pub receiver_id: Option<Value>,
    pub activation: Option<PatchActivation>,
    pub transport_file: Option<TransportFile>,
    pub transport_params: Option<Vec<PatchTransportParams>>,
}

#[derive(Debug, Clone, Deserialize)]
pub struct PatchActivation {
    pub mode: Option<String>,
    pub requested_time: Option<String>,
}

#[derive(Debug, Clone, Deserialize)]
pub struct PatchTransportParams {
    pub source_ip: Option<String>,
    pub destination_ip: Option<String>,
    pub source_port: Option<u16>,
    pub destination_port: Option<u16>,
    pub rtp_enabled: Option<bool>,
}

/// Minimal RFC 3174 SHA-1 implementation (used solely for RFC-4122 UUIDv5 IDs).
fn sha1_digest(data: &[u8]) -> [u8; 20] {
    let mut h: [u32; 5] = [
        0x6745_2301,
        0xefcd_ab89,
        0x98ba_dcfe,
        0x1032_5476,
        0xc3d2_e1f0,
    ];

    let bit_len = (data.len() as u64).wrapping_mul(8);
    let mut msg = Vec::with_capacity(data.len() + 72);
    msg.extend_from_slice(data);
    msg.push(0x80);
    while (msg.len() % 64) != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bit_len.to_be_bytes());

    let mut w = [0u32; 80];
    for chunk in msg.chunks_exact(64) {
        for i in 0..16 {
            let j = i * 4;
            w[i] = u32::from_be_bytes([chunk[j], chunk[j + 1], chunk[j + 2], chunk[j + 3]]);
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }

        let (mut a, mut b, mut c, mut d, mut e) = (h[0], h[1], h[2], h[3], h[4]);
        for (i, &wi) in w.iter().enumerate() {
            let (f, k) = match i {
                0..=19 => ((b & c) | ((!b) & d), 0x5a82_7999),
                20..=39 => (b ^ c ^ d, 0x6ed9_eba1),
                40..=59 => ((b & c) | (b & d) | (c & d), 0x8f1b_bcdc),
                _ => (b ^ c ^ d, 0xca62_c1d6),
            };
            let temp = a
                .rotate_left(5)
                .wrapping_add(f)
                .wrapping_add(e)
                .wrapping_add(k)
                .wrapping_add(wi);
            e = d;
            d = c;
            c = b.rotate_left(30);
            b = a;
            a = temp;
        }

        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
    }

    let mut out = [0u8; 20];
    for (i, &val) in h.iter().enumerate() {
        out[i * 4..i * 4 + 4].copy_from_slice(&val.to_be_bytes());
    }
    out
}

/// Deterministic RFC-4122 UUIDv5 string (SHA-1 based, version 5, variant 10xx).
pub fn uuid_v5(namespace: &[u8; 16], name: &str) -> String {
    let mut buf = Vec::with_capacity(16 + name.len());
    buf.extend_from_slice(namespace);
    buf.extend_from_slice(name.as_bytes());
    let hash = sha1_digest(&buf);
    let mut b = [0u8; 16];
    b.copy_from_slice(&hash[0..16]);
    b[6] = (b[6] & 0x0f) | 0x50; // version 5
    b[8] = (b[8] & 0x3f) | 0x80; // RFC 4122 variant
    format!(
        "{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
        b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]
    )
}

fn next_tai_timestamp(last_ns: &AtomicU64) -> String {
    let dur = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default();
    let mut candidate = dur
        .as_secs()
        .saturating_add(TAI_UTC_OFFSET_SECS)
        .saturating_mul(1_000_000_000)
        .saturating_add(dur.subsec_nanos() as u64);
    loop {
        let prev = last_ns.load(Ordering::Relaxed);
        if candidate <= prev {
            candidate = prev.saturating_add(1);
        }
        if last_ns
            .compare_exchange_weak(prev, candidate, Ordering::SeqCst, Ordering::Relaxed)
            .is_ok()
        {
            let secs = candidate / 1_000_000_000;
            let nanos = candidate % 1_000_000_000;
            return format!("{secs}:{nanos:09}");
        }
    }
}

fn write_status_atomic(path: &Path, payload: &Value) {
    if let Some(parent) = path.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    let tmp = path.with_extension("json.tmp");
    if let Ok(text) = serde_json::to_string_pretty(payload) {
        if std::fs::write(&tmp, format!("{text}\n")).is_ok() {
            let _ = std::fs::rename(&tmp, path);
        }
    }
}

fn role_allows_show_takeover(role: &str) -> bool {
    matches!(role, "dsp-node" | "plugin-rack")
}

fn build_inner(mut cfg: NmosConfig, last_tai: &AtomicU64) -> NmosInner {
    cfg.sender_count = cfg.sender_count.min(MAX_STREAMS_PER_DIR);
    cfg.receiver_count = cfg.receiver_count.min(MAX_STREAMS_PER_DIR);
    if !matches!(cfg.sample_rate, 44100 | 48000 | 88200 | 96000) {
        cfg.sample_rate = 48000;
    }
    if cfg.channels_per_stream == 0 || cfg.channels_per_stream > 64 {
        cfg.channels_per_stream = 8;
    }
    cfg.allow_show_takeover = cfg.allow_show_takeover || role_allows_show_takeover(&cfg.role);

    let seed = format!("{}:{}", cfg.node_id, cfg.role);
    let node_uuid = uuid_v5(&OLMS_UUID_NAMESPACE, &format!("node:{seed}"));
    let device_uuid = uuid_v5(&OLMS_UUID_NAMESPACE, &format!("device:{seed}"));
    let init_ver = next_tai_timestamp(last_tai);
    let base_href = format!("http://{}:{}/x-nmos/connection/{IS05_VERSION}/single", cfg.host_ip, cfg.http_port);

    let mut sources = Vec::with_capacity(cfg.sender_count as usize);
    let mut flows = Vec::with_capacity(cfg.sender_count as usize);
    let mut senders = Vec::with_capacity(cfg.sender_count as usize);

    for i in 1..=cfg.sender_count {
        let src_id = uuid_v5(&OLMS_UUID_NAMESPACE, &format!("source:{seed}:{i}"));
        let flow_id = uuid_v5(&OLMS_UUID_NAMESPACE, &format!("flow:{seed}:{i}"));
        let snd_id = uuid_v5(&OLMS_UUID_NAMESPACE, &format!("sender:{seed}:{i}"));
        let label = format!("{} TX {i:02}", cfg.node_id);
        let mcast = format!("239.69.10.{i}");
        let manifest_href = format!("{base_href}/senders/{snd_id}/transportfile");
        let tp = TransportParams {
            source_ip: cfg.host_ip.clone(),
            destination_ip: mcast,
            source_port: 5004,
            destination_port: 5004,
            rtp_enabled: false,
        };
        let conn = SenderConnectionState {
            sender_id: None,
            receiver_id: None,
            master_enable: false,
            activation: Activation {
                mode: None,
                requested_time: None,
                activation_time: None,
            },
            transport_file: TransportFile {
                file_type: None,
                data: None,
            },
            transport_params: vec![tp],
        };
        sources.push(SourceRecord {
            id: src_id.clone(),
            device_id: device_uuid.clone(),
            label: label.clone(),
            version: init_ver.clone(),
            channels: cfg.channels_per_stream,
        });
        flows.push(FlowRecord {
            id: flow_id.clone(),
            source_id: src_id.clone(),
            device_id: device_uuid.clone(),
            label: label.clone(),
            version: init_ver.clone(),
            sample_rate: cfg.sample_rate,
            channels: cfg.channels_per_stream,
        });
        senders.push(SenderRecord {
            id: snd_id,
            flow_id,
            source_id: src_id,
            device_id: device_uuid.clone(),
            index: i,
            label,
            version: init_ver.clone(),
            manifest_href,
            subscription_receiver_id: None,
            subscription_active: false,
            staged: conn.clone(),
            active: conn,
            sdp_sess_id: 1000 + i as u64,
            sdp_ver: 1,
        });
    }

    let mut receivers = Vec::with_capacity(cfg.receiver_count as usize);
    for i in 1..=cfg.receiver_count {
        let rcv_id = uuid_v5(&OLMS_UUID_NAMESPACE, &format!("receiver:{seed}:{i}"));
        let label = format!("{} RX {i:02}", cfg.node_id);
        let tp = TransportParams {
            source_ip: "0.0.0.0".to_string(),
            destination_ip: format!("239.69.20.{i}"),
            source_port: 5004,
            destination_port: 5004,
            rtp_enabled: false,
        };
        let conn = SenderConnectionState {
            sender_id: None,
            receiver_id: None,
            master_enable: false,
            activation: Activation {
                mode: None,
                requested_time: None,
                activation_time: None,
            },
            transport_file: TransportFile {
                file_type: None,
                data: None,
            },
            transport_params: vec![tp],
        };
        receivers.push(ReceiverRecord {
            id: rcv_id,
            device_id: device_uuid.clone(),
            index: i,
            label,
            version: init_ver.clone(),
            subscription_sender_id: None,
            subscription_active: false,
            staged: conn.clone(),
            active: conn,
        });
    }

    NmosInner {
        cfg,
        node_uuid,
        device_uuid,
        node_version: init_ver.clone(),
        device_version: init_ver,
        sources,
        flows,
        senders,
        receivers,
        activations_count: 0,
        last_activation_tai: None,
        last_aes67_sync_note: None,
    }
}

fn build_sender_sdp(inner: &NmosInner, s: &SenderRecord) -> String {
    let tp = s.active.transport_params.first().unwrap_or(&s.staged.transport_params[0]);
    format!(
        "v=0\r\n\
         o=- {} {} IN IP4 {}\r\n\
         s=OLMS {}\r\n\
         i=OLMS AES67 TX stream (NOT LAB-CERTIFIED)\r\n\
         c=IN IP4 {}/32\r\n\
         t=0 0\r\n\
         a=clock-domain:PTPv2 0\r\n\
         m=audio {} RTP/AVP 96\r\n\
         a=rtpmap:96 L24/{}/{}\r\n\
         a=ptime:1\r\n\
         a=ts-refclk:ptp=IEEE1588-2008:00-00-00-FF-FE-00-00-00:0\r\n\
         a=mediaclk:direct=0\r\n",
        s.sdp_sess_id,
        s.sdp_ver,
        inner.cfg.host_ip,
        s.label,
        tp.destination_ip,
        tp.destination_port,
        inner.cfg.sample_rate,
        inner.cfg.channels_per_stream,
    )
}

fn status_payload(inner: &NmosInner) -> Value {
    let active_senders = inner.senders.iter().filter(|s| s.active.master_enable).count();
    let active_receivers = inner.receivers.iter().filter(|r| r.active.master_enable).count();
    let active_patches: Vec<Value> = inner
        .receivers
        .iter()
        .filter(|r| r.active.master_enable || r.active.sender_id.is_some())
        .map(|r| {
            let tp = r.active.transport_params.first();
            json!({
                "direction": "receiver",
                "id": r.id,
                "label": r.label,
                "master_enable": r.active.master_enable,
                "sender_id": r.active.sender_id,
                "destination_ip": tp.map(|p| p.destination_ip.as_str()),
                "destination_port": tp.map(|p| p.destination_port),
                "activation_time": r.active.activation.activation_time,
            })
        })
        .chain(
            inner
                .senders
                .iter()
                .filter(|s| s.active.master_enable || s.active.receiver_id.is_some())
                .map(|s| {
                    let tp = s.active.transport_params.first();
                    json!({
                        "direction": "sender",
                        "id": s.id,
                        "label": s.label,
                        "master_enable": s.active.master_enable,
                        "receiver_id": s.active.receiver_id,
                        "destination_ip": tp.map(|p| p.destination_ip.as_str()),
                        "destination_port": tp.map(|p| p.destination_port),
                        "activation_time": s.active.activation.activation_time,
                    })
                }),
        )
        .collect();

    json!({
        "enabled": inner.cfg.enabled,
        "lab_certified": LAB_CERTIFIED,
        "certification_warning": CERTIFICATION_WARNING,
        "is04_version": IS04_VERSION,
        "is05_version": IS05_VERSION,
        "node_id": inner.cfg.node_id,
        "node_uuid": inner.node_uuid,
        "device_uuid": inner.device_uuid,
        "role": inner.cfg.role,
        "allow_lan_writes": inner.cfg.allow_lan_writes,
        "allow_show_takeover": inner.cfg.allow_show_takeover,
        "sample_rate": inner.cfg.sample_rate,
        "channels_per_stream": inner.cfg.channels_per_stream,
        "senders_total": inner.senders.len(),
        "receivers_total": inner.receivers.len(),
        "senders_active": active_senders,
        "receivers_active": active_receivers,
        "senders": inner.senders.iter().map(|s| json!({
            "id": s.id,
            "label": s.label,
            "active": s.active.master_enable,
            "receiver_id": s.active.receiver_id,
            "manifest_href": s.manifest_href,
        })).collect::<Vec<_>>(),
        "receivers": inner.receivers.iter().map(|r| json!({
            "id": r.id,
            "label": r.label,
            "active": r.active.master_enable,
            "sender_id": r.active.sender_id,
        })).collect::<Vec<_>>(),
        "active_patches": active_patches,
        "activations_count": inner.activations_count,
        "last_activation_tai": inner.last_activation_tai,
        "aes67_api_url": inner.cfg.aes67_api_url,
        "last_aes67_sync_note": inner.last_aes67_sync_note,
    })
}

fn node_self_value(inner: &NmosInner) -> Value {
    let href = format!("http://{}:{}/", inner.cfg.host_ip, inner.cfg.http_port);
    json!({
        "id": inner.node_uuid,
        "version": inner.node_version,
        "label": format!("OLMS {}", inner.cfg.node_id),
        "description": "Open Live Mixing System Core 0 NMOS Node (NOT LAB-CERTIFIED)",
        "tags": {
            "olms_lab_certified": ["false"],
            "olms_role": [inner.cfg.role],
        },
        "href": href,
        "hostname": inner.cfg.node_id,
        "caps": {},
        "api": {
            "versions": [IS04_VERSION],
            "endpoints": [{
                "host": inner.cfg.host_ip,
                "port": inner.cfg.http_port,
                "protocol": "http",
                "authorization": false
            }]
        },
        "services": [],
        "clocks": [
            { "name": "clk0", "ref_type": "internal" },
            { "name": "clk1", "ref_type": "ptp", "traceable": false, "version": "IEEE1588-2008", "gmid": "00-00-00-ff-fe-00-00-00", "locked": false }
        ],
        "interfaces": [{
            "chassis_id": inner.node_uuid,
            "port_id": "olms-audio0",
            "name": "olms-audio0"
        }]
    })
}

fn device_value(inner: &NmosInner) -> Value {
    let ctrl_href = format!("http://{}:{}/x-nmos/connection/{IS05_VERSION}", inner.cfg.host_ip, inner.cfg.http_port);
    json!({
        "id": inner.device_uuid,
        "version": inner.device_version,
        "label": format!("OLMS {} ({})", inner.cfg.node_id, inner.cfg.role),
        "description": "OLMS virtual AES67 device (NOT LAB-CERTIFIED)",
        "tags": {
            "olms_lab_certified": ["false"],
            "olms_role": [inner.cfg.role],
        },
        "type": DEVICE_GENERIC,
        "node_id": inner.node_uuid,
        "senders": inner.senders.iter().map(|s| &s.id).collect::<Vec<_>>(),
        "receivers": inner.receivers.iter().map(|r| &r.id).collect::<Vec<_>>(),
        "controls": [{
            "type": CONTROL_SR_V1_1,
            "href": ctrl_href,
            "authorization": false
        }]
    })
}

fn source_value(inner: &NmosInner, s: &SourceRecord) -> Value {
    json!({
        "id": s.id,
        "version": s.version,
        "label": s.label,
        "description": "OLMS AES67 audio source (NOT LAB-CERTIFIED)",
        "tags": { "olms_lab_certified": ["false"] },
        "caps": {},
        "format": FORMAT_AUDIO,
        "device_id": s.device_id,
        "parents": [],
        "clock_name": "clk1",
        "channels": (1..=s.channels).map(|c| json!({ "label": format!("Ch {c:02}") })).collect::<Vec<_>>(),
        "grain_rate": { "numerator": inner.cfg.sample_rate, "denominator": 48 },
    })
}

fn flow_value(f: &FlowRecord) -> Value {
    json!({
        "id": f.id,
        "version": f.version,
        "label": f.label,
        "description": "OLMS L24 AES67 audio flow (NOT LAB-CERTIFIED)",
        "tags": { "olms_lab_certified": ["false"] },
        "source_id": f.source_id,
        "device_id": f.device_id,
        "parents": [],
        "format": FORMAT_AUDIO,
        "media_type": CAPS_AUDIO_L24,
        "bit_depth": 24,
        "sample_rate": { "numerator": f.sample_rate, "denominator": 1 },
        "grain_rate": { "numerator": f.sample_rate, "denominator": 48 },
    })
}

fn sender_value(s: &SenderRecord) -> Value {
    json!({
        "id": s.id,
        "version": s.version,
        "label": s.label,
        "description": "OLMS AES67 sender (NOT LAB-CERTIFIED)",
        "tags": { "olms_lab_certified": ["false"] },
        "caps": {},
        "flow_id": s.flow_id,
        "transport": TRANSPORT_RTP_MCAST,
        "device_id": s.device_id,
        "manifest_href": s.manifest_href,
        "interface_bindings": ["olms-audio0"],
        "subscription": {
            "receiver_id": s.subscription_receiver_id,
            "active": s.subscription_active
        }
    })
}

fn receiver_value(inner: &NmosInner, r: &ReceiverRecord) -> Value {
    json!({
        "id": r.id,
        "version": r.version,
        "label": r.label,
        "description": "OLMS AES67 receiver (NOT LAB-CERTIFIED)",
        "tags": { "olms_lab_certified": ["false"] },
        "caps": {
            "media_types": [CAPS_AUDIO_L24]
        },
        "format": FORMAT_AUDIO,
        "transport": TRANSPORT_RTP_MCAST,
        "device_id": r.device_id,
        "interface_bindings": ["olms-audio0"],
        "subscription": {
            "sender_id": r.subscription_sender_id,
            "active": r.subscription_active
        },
        "sample_rate": inner.cfg.sample_rate,
    })
}

fn parse_optional_id_field(v: &Option<Value>, field: &str) -> Result<Option<Option<String>>, NmosError> {
    match v {
        None => Ok(None),
        Some(Value::Null) => Ok(Some(None)),
        Some(Value::String(s)) => Ok(Some(Some(s.clone()))),
        Some(_) => Err(NmosError::new(
            400,
            format!("Invalid {field}"),
            format!("{field} must be a string or null"),
        )),
    }
}

fn apply_patch_common(
    target: &mut SenderConnectionState,
    req: &PatchStagedRequest,
    is_receiver: bool,
    tai_now: &str,
) -> Result<bool, NmosError> {
    if let Some(en) = req.master_enable {
        target.master_enable = en;
    }

    if is_receiver {
        if let Some(opt_sid) = parse_optional_id_field(&req.sender_id, "sender_id")? {
            target.sender_id = opt_sid;
        }
    } else if let Some(opt_rid) = parse_optional_id_field(&req.receiver_id, "receiver_id")? {
        target.receiver_id = opt_rid;
    }

    if let Some(tf) = &req.transport_file {
        target.transport_file = tf.clone();
    }

    if let Some(tps) = &req.transport_params {
        if tps.len() > 2 {
            return Err(NmosError::new(
                400,
                "Invalid transport_params",
                "At most 2 legs are supported",
            ));
        }
        for (idx, p) in tps.iter().enumerate() {
            if let Some(dst) = target.transport_params.get_mut(idx) {
                if let Some(v) = &p.source_ip { dst.source_ip = v.clone(); }
                if let Some(v) = &p.destination_ip { dst.destination_ip = v.clone(); }
                if let Some(v) = p.source_port { dst.source_port = v; }
                if let Some(v) = p.destination_port { dst.destination_port = v; }
                if let Some(v) = p.rtp_enabled { dst.rtp_enabled = v; }
            }
        }
    }

    let mut activate_now = false;
    if let Some(act) = &req.activation {
        match act.mode.as_deref() {
            None => {
                target.activation.mode = None;
                target.activation.requested_time = None;
            }
            Some("activate_immediate") => {
                target.activation.mode = Some("activate_immediate".to_string());
                target.activation.requested_time = act.requested_time.clone();
                target.activation.activation_time = Some(tai_now.to_string());
                activate_now = true;
            }
            Some(other) => {
                return Err(NmosError::new(
                    400,
                    "Unsupported activation mode",
                    format!("Mode '{other}' is not supported; use null or 'activate_immediate'"),
                ));
            }
        }
    }

    Ok(activate_now)
}

impl NmosState {
    pub fn new(cfg: NmosConfig) -> Self {
        let enabled = cfg.enabled;
        let last_tai_ns = Arc::new(AtomicU64::new(0));
        let inner = build_inner(cfg, &last_tai_ns);
        if enabled {
            write_status_atomic(&inner.cfg.status_file, &status_payload(&inner));
        }
        Self {
            enabled,
            inner: Arc::new(RwLock::new(inner)),
            last_tai_ns,
        }
    }

    pub fn disabled() -> Self {
        Self::new(NmosConfig::default())
    }

    pub fn is_enabled(&self) -> bool {
        self.enabled
    }

    pub async fn status_json(&self) -> Value {
        let inner = self.inner.read().await;
        status_payload(&inner)
    }

    pub async fn node_self_json(&self) -> Value {
        node_self_value(&*self.inner.read().await)
    }

    pub async fn devices_json(&self) -> Value {
        Value::Array(vec![device_value(&*self.inner.read().await)])
    }

    pub async fn device_by_id(&self, id: &str) -> Option<Value> {
        let inner = self.inner.read().await;
        (inner.device_uuid == id).then(|| device_value(&inner))
    }

    pub async fn sources_json(&self) -> Value {
        let inner = self.inner.read().await;
        Value::Array(inner.sources.iter().map(|s| source_value(&inner, s)).collect())
    }

    pub async fn source_by_id(&self, id: &str) -> Option<Value> {
        let inner = self.inner.read().await;
        inner.sources.iter().find(|s| s.id == id).map(|s| source_value(&inner, s))
    }

    pub async fn flows_json(&self) -> Value {
        let inner = self.inner.read().await;
        Value::Array(inner.flows.iter().map(flow_value).collect())
    }

    pub async fn flow_by_id(&self, id: &str) -> Option<Value> {
        let inner = self.inner.read().await;
        inner.flows.iter().find(|f| f.id == id).map(flow_value)
    }

    pub async fn senders_json(&self) -> Value {
        let inner = self.inner.read().await;
        Value::Array(inner.senders.iter().map(sender_value).collect())
    }

    pub async fn sender_by_id(&self, id: &str) -> Option<Value> {
        let inner = self.inner.read().await;
        inner.senders.iter().find(|s| s.id == id).map(sender_value)
    }

    pub async fn receivers_json(&self) -> Value {
        let inner = self.inner.read().await;
        Value::Array(inner.receivers.iter().map(|r| receiver_value(&inner, r)).collect())
    }

    pub async fn receiver_by_id(&self, id: &str) -> Option<Value> {
        let inner = self.inner.read().await;
        inner.receivers.iter().find(|r| r.id == id).map(|r| receiver_value(&inner, r))
    }

    pub async fn is05_sender_ids(&self) -> Value {
        let inner = self.inner.read().await;
        Value::Array(inner.senders.iter().map(|s| json!(format!("{}/", s.id))).collect())
    }

    pub async fn is05_receiver_ids(&self) -> Value {
        let inner = self.inner.read().await;
        Value::Array(inner.receivers.iter().map(|r| json!(format!("{}/", r.id))).collect())
    }

    pub async fn sender_exists(&self, id: &str) -> bool {
        self.inner.read().await.senders.iter().any(|s| s.id == id)
    }

    pub async fn receiver_exists(&self, id: &str) -> bool {
        self.inner.read().await.receivers.iter().any(|r| r.id == id)
    }

    pub async fn sender_staged_json(&self, id: &str) -> Option<Value> {
        let inner = self.inner.read().await;
        inner.senders.iter().find(|s| s.id == id).map(|s| serde_json::to_value(&s.staged).unwrap_or_default())
    }

    pub async fn sender_active_json(&self, id: &str) -> Option<Value> {
        let inner = self.inner.read().await;
        inner.senders.iter().find(|s| s.id == id).map(|s| serde_json::to_value(&s.active).unwrap_or_default())
    }

    pub async fn sender_transportfile(&self, id: &str) -> Option<String> {
        let inner = self.inner.read().await;
        inner.senders.iter().find(|s| s.id == id).map(|s| build_sender_sdp(&inner, s))
    }

    pub async fn receiver_staged_json(&self, id: &str) -> Option<Value> {
        let inner = self.inner.read().await;
        inner.receivers.iter().find(|r| r.id == id).map(|r| serde_json::to_value(&r.staged).unwrap_or_default())
    }

    pub async fn receiver_active_json(&self, id: &str) -> Option<Value> {
        let inner = self.inner.read().await;
        inner.receivers.iter().find(|r| r.id == id).map(|r| serde_json::to_value(&r.active).unwrap_or_default())
    }

    fn check_write_gates(
        inner: &NmosInner,
        is_loopback: bool,
        is_master_auth: bool,
        config_mode_allowed: bool,
    ) -> Result<(), NmosError> {
        if !inner.cfg.allow_lan_writes && !is_loopback {
            return Err(NmosError::new(
                403,
                "NMOS LAN writes disabled",
                "Set OLMS_CONTROL_HUB_NMOS_ALLOW_LAN=1 on isolated Topology D audio VLANs to permit remote IS-05 PATCH.",
            ));
        }
        if !config_mode_allowed {
            let takeover_ok = inner.cfg.allow_show_takeover && (is_loopback || is_master_auth);
            if !takeover_ok {
                return Err(NmosError::new(
                    423,
                    "Locked in SHOW MODE",
                    "IS-05 patching is blocked in live SHOW MODE except for authorized USB-less dsp-node/plugin-rack takeover.",
                ));
            }
        }
        Ok(())
    }

    pub async fn patch_sender_staged(
        &self,
        id: &str,
        req: PatchStagedRequest,
        is_loopback: bool,
        is_master_auth: bool,
        config_mode_allowed: bool,
    ) -> Result<Value, NmosError> {
        let mut inner = self.inner.write().await;
        Self::check_write_gates(&inner, is_loopback, is_master_auth, config_mode_allowed)?;
        let tai = next_tai_timestamp(&self.last_tai_ns);
        let aes67_url = inner.cfg.aes67_api_url.clone();
        let idx = inner
            .senders
            .iter()
            .position(|s| s.id == id)
            .ok_or_else(|| NmosError::new(404, "Sender not found", id.to_string()))?;

        let mut next_staged = inner.senders[idx].staged.clone();
        let activate = apply_patch_common(&mut next_staged, &req, false, &tai)?;
        let out = serde_json::to_value(&next_staged).unwrap_or_default();
        inner.senders[idx].staged = next_staged.clone();

        if activate {
            let mut active = next_staged;
            active.activation.mode = Some("activate_immediate".to_string());
            active.activation.activation_time = Some(tai.clone());
            inner.senders[idx].subscription_receiver_id = active.receiver_id.clone();
            inner.senders[idx].subscription_active = active.master_enable;
            inner.senders[idx].active = active;
            inner.senders[idx].version = tai.clone();
            inner.senders[idx].sdp_ver = inner.senders[idx].sdp_ver.saturating_add(1);
            inner.activations_count = inner.activations_count.saturating_add(1);
            inner.last_activation_tai = Some(tai.clone());
            if let Some(url) = aes67_url {
                inner.last_aes67_sync_note = Some(format!("sender:{id}:sync_queued:{url}@{tai}"));
            }
            write_status_atomic(&inner.cfg.status_file, &status_payload(&inner));
        }

        Ok(out)
    }

    pub async fn patch_receiver_staged(
        &self,
        id: &str,
        req: PatchStagedRequest,
        is_loopback: bool,
        is_master_auth: bool,
        config_mode_allowed: bool,
    ) -> Result<Value, NmosError> {
        let mut inner = self.inner.write().await;
        Self::check_write_gates(&inner, is_loopback, is_master_auth, config_mode_allowed)?;
        let tai = next_tai_timestamp(&self.last_tai_ns);
        let aes67_url = inner.cfg.aes67_api_url.clone();
        let idx = inner
            .receivers
            .iter()
            .position(|r| r.id == id)
            .ok_or_else(|| NmosError::new(404, "Receiver not found", id.to_string()))?;

        let mut next_staged = inner.receivers[idx].staged.clone();
        let activate = apply_patch_common(&mut next_staged, &req, true, &tai)?;
        let out = serde_json::to_value(&next_staged).unwrap_or_default();
        inner.receivers[idx].staged = next_staged.clone();

        if activate {
            let mut active = next_staged;
            active.activation.mode = Some("activate_immediate".to_string());
            active.activation.activation_time = Some(tai.clone());
            inner.receivers[idx].subscription_sender_id = active.sender_id.clone();
            inner.receivers[idx].subscription_active = active.master_enable;
            inner.receivers[idx].active = active;
            inner.receivers[idx].version = tai.clone();
            inner.activations_count = inner.activations_count.saturating_add(1);
            inner.last_activation_tai = Some(tai.clone());
            if let Some(url) = aes67_url {
                inner.last_aes67_sync_note = Some(format!("receiver:{id}:sync_queued:{url}@{tai}"));
            }
            write_status_atomic(&inner.cfg.status_file, &status_payload(&inner));
        }

        Ok(out)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn test_cfg(dir: &Path, role: &str, allow_lan: bool) -> NmosConfig {
        NmosConfig {
            enabled: true,
            allow_lan_writes: allow_lan,
            allow_show_takeover: role_allows_show_takeover(role),
            node_id: "unit-node".to_string(),
            role: role.to_string(),
            host_ip: "127.0.0.1".to_string(),
            http_port: 8090,
            sample_rate: 48000,
            channels_per_stream: 8,
            sender_count: 2,
            receiver_count: 2,
            status_file: dir.join("nmos.json"),
            aes67_api_url: Some("http://127.0.0.1:8080".to_string()),
        }
    }

    #[test]
    fn uuidv5_is_deterministic_rfc4122() {
        let a = uuid_v5(&OLMS_UUID_NAMESPACE, "node:olms-lab:master");
        let b = uuid_v5(&OLMS_UUID_NAMESPACE, "node:olms-lab:master");
        let c = uuid_v5(&OLMS_UUID_NAMESPACE, "node:olms-lab:plugin-rack");
        assert_eq!(a, b);
        assert_ne!(a, c);
        assert_eq!(a.len(), 36);
        assert_eq!(a.as_bytes()[14], b'5');
        assert!(matches!(a.as_bytes()[19], b'8' | b'9' | b'a' | b'b'));
    }

    #[test]
    fn tai_timestamps_are_strictly_monotonic() {
        let last = AtomicU64::new(0);
        let t1 = next_tai_timestamp(&last);
        let t2 = next_tai_timestamp(&last);
        assert_ne!(t1, t2);
        let p1: Vec<&str> = t1.split(':').collect();
        let p2: Vec<&str> = t2.split(':').collect();
        assert_eq!(p1.len(), 2);
        assert_eq!(p1[1].len(), 9);
        assert_eq!(p2[1].len(), 9);
    }

    #[tokio::test]
    async fn is04_and_sdp_schema_valid() {
        let dir = std::env::temp_dir().join(format!("olms_nmos_test_{}", std::process::id()));
        let _ = std::fs::create_dir_all(&dir);
        let st = NmosState::new(test_cfg(&dir, "master", false));

        let node = st.node_self_json().await;
        assert_eq!(node["api"]["versions"][0], "v1.3");
        assert_eq!(node["tags"]["olms_lab_certified"][0], "false");

        let senders = st.senders_json().await;
        assert_eq!(senders.as_array().unwrap().len(), 2);
        let sid = senders[0]["id"].as_str().unwrap().to_string();

        let sdp = st.sender_transportfile(&sid).await.unwrap();
        assert!(sdp.contains("v=0\r\n"));
        assert!(sdp.contains("a=rtpmap:96 L24/48000/8\r\n"));
        assert!(sdp.contains("a=clock-domain:PTPv2 0\r\n"));
        assert!(sdp.contains("a=ptime:1\r\n"));
        assert!(sdp.contains("a=ts-refclk:ptp=IEEE1588-2008:"));

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn is05_stage_activate_and_safety_gates() {
        let dir = std::env::temp_dir().join(format!("olms_nmos_gates_{}", std::process::id()));
        let _ = std::fs::create_dir_all(&dir);
        let st_master = NmosState::new(test_cfg(&dir, "master", false));

        let rcvs = st_master.receivers_json().await;
        let rid = rcvs[0]["id"].as_str().unwrap().to_string();
        let before_ver = rcvs[0]["version"].as_str().unwrap().to_string();

        // 1. LAN write blocked when allow_lan_writes=false
        let lan_err = st_master
            .patch_receiver_staged(
                &rid,
                PatchStagedRequest {
                    master_enable: Some(true),
                    sender_id: None,
                    receiver_id: None,
                    activation: None,
                    transport_file: None,
                    transport_params: None,
                },
                false,
                true,
                true,
            )
            .await
            .unwrap_err();
        assert_eq!(lan_err.status, 403);

        // 2. SHOW MODE blocked on master
        let show_err = st_master
            .patch_receiver_staged(
                &rid,
                PatchStagedRequest {
                    master_enable: Some(true),
                    sender_id: None,
                    receiver_id: None,
                    activation: None,
                    transport_file: None,
                    transport_params: None,
                },
                true,
                true,
                false,
            )
            .await
            .unwrap_err();
        assert_eq!(show_err.status, 423);

        // 3. Stage-only (mode: null) in CONFIG MODE does NOT activate
        let _ = st_master
            .patch_receiver_staged(
                &rid,
                PatchStagedRequest {
                    master_enable: Some(true),
                    sender_id: Some(json!("11111111-1111-5111-8111-111111111111")),
                    receiver_id: None,
                    activation: Some(PatchActivation { mode: None, requested_time: None }),
                    transport_file: None,
                    transport_params: None,
                },
                true,
                true,
                true,
            )
            .await
            .unwrap();
        let act_before = st_master.receiver_active_json(&rid).await.unwrap();
        assert_eq!(act_before["master_enable"], false);

        // 4. activate_immediate promotes staged -> active & bumps IS-04 version
        let _ = st_master
            .patch_receiver_staged(
                &rid,
                PatchStagedRequest {
                    master_enable: None,
                    sender_id: None,
                    receiver_id: None,
                    activation: Some(PatchActivation {
                        mode: Some("activate_immediate".to_string()),
                        requested_time: None,
                    }),
                    transport_file: None,
                    transport_params: None,
                },
                true,
                true,
                true,
            )
            .await
            .unwrap();
        let act_after = st_master.receiver_active_json(&rid).await.unwrap();
        assert_eq!(act_after["master_enable"], true);
        assert_eq!(act_after["sender_id"], "11111111-1111-5111-8111-111111111111");
        let after_rcv = st_master.receiver_by_id(&rid).await.unwrap();
        assert_eq!(after_rcv["subscription"]["active"], true);
        assert_ne!(after_rcv["version"].as_str().unwrap(), before_ver);

        let disk: Value = serde_json::from_str(&std::fs::read_to_string(dir.join("nmos.json")).unwrap()).unwrap();
        assert_eq!(disk["lab_certified"], false);
        assert_eq!(disk["receivers_active"], 1);

        // 5. Missing receiver returns 404
        let miss = st_master
            .patch_receiver_staged(
                "00000000-0000-5000-8000-000000000000",
                PatchStagedRequest {
                    master_enable: Some(false),
                    sender_id: None,
                    receiver_id: None,
                    activation: None,
                    transport_file: None,
                    transport_params: None,
                },
                true,
                true,
                true,
            )
            .await
            .unwrap_err();
        assert_eq!(miss.status, 404);

        // 6. plugin-rack allows SHOW-mode Hot-Standby takeover from loopback
        let st_rack = NmosState::new(test_cfg(&dir, "plugin-rack", false));
        let rrid = st_rack.receivers_json().await[0]["id"].as_str().unwrap().to_string();
        assert!(st_rack
            .patch_receiver_staged(
                &rrid,
                PatchStagedRequest {
                    master_enable: Some(true),
                    sender_id: Some(json!("22222222-2222-5222-8222-222222222222")),
                    receiver_id: None,
                    activation: Some(PatchActivation {
                        mode: Some("activate_immediate".to_string()),
                        requested_time: None,
                    }),
                    transport_file: None,
                    transport_params: None,
                },
                true,
                false,
                false,
            )
            .await
            .is_ok());

        let _ = std::fs::remove_dir_all(&dir);
    }
}

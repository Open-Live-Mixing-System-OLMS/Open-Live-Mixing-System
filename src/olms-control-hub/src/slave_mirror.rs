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

//! Automatic Master -> Slave stagebox DSP parameter mirroring (`jack-routing.md` §4, `ADR-014`).
//!
//! Mirrors the authoritative monitor-side strip onto local-audio `slave-stagebox` nodes
//! using the existing `NodesRegistry` (`nodes.json`) + `rosc` UDP proxy transport (zero new crates):
//!   - Unified mode (`SingleEngineer`, `mon_split == false`): mirrors `Channel` DSP.
//!   - Split / `DualEngineer` mode: ignores FOH edits, mirrors `MonChannel` DSP.
//!   - Slave always applies mirrored parameters onto its own local `ch[slave_ch - 1]` `< 5 ms` IEM strip.
//!   - Offline/disconnected Slaves are skipped silently (Slave retains last synced DSP with 0 tone jump),
//!     and automatically resynced on transition back to online.

use std::collections::HashSet;
use std::net::SocketAddr;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::Duration;

use rosc::{encoder, OscMessage, OscPacket, OscType};
use serde_json::{json, Value};
use tokio::net::UdpSocket;
use tokio::sync::Mutex;

use crate::ipc_client::{ChannelDspShadow, ConsoleSnapshot, EngineIpcClient};
use crate::nodes::NodesRegistry;
use crate::protocol::{param_domain, param_field, param_strip, param_sub, ParamDomain, ParamField};

#[derive(Clone)]
pub struct SlaveMirror {
    sock: Arc<Option<UdpSocket>>,
    packets_sent: Arc<AtomicU64>,
    resyncs: Arc<AtomicU64>,
    offline_skips: Arc<AtomicU64>,
    seen_online: Arc<Mutex<HashSet<String>>>,
}

impl SlaveMirror {
    pub async fn bind_default() -> Self {
        let sock = UdpSocket::bind("0.0.0.0:0").await.ok();
        Self {
            sock: Arc::new(sock),
            packets_sent: Arc::new(AtomicU64::new(0)),
            resyncs: Arc::new(AtomicU64::new(0)),
            offline_skips: Arc::new(AtomicU64::new(0)),
            seen_online: Arc::new(Mutex::new(HashSet::new())),
        }
    }

    pub fn stats_json(&self) -> Value {
        json!({
            "packets_sent": self.packets_sent.load(Ordering::Relaxed),
            "resyncs": self.resyncs.load(Ordering::Relaxed),
            "offline_skips": self.offline_skips.load(Ordering::Relaxed),
        })
    }

    async fn send_osc(&self, dst: SocketAddr, addr: &str, args: Vec<OscType>) -> bool {
        let Some(ref sock) = *self.sock else {
            return false;
        };
        let Ok(encoded) = encoder::encode(&OscPacket::Message(OscMessage {
            addr: addr.to_string(),
            args,
        })) else {
            return false;
        };
        match sock.send_to(&encoded, dst).await {
            Ok(_) => {
                self.packets_sent.fetch_add(1, Ordering::Relaxed);
                true
            }
            Err(_) => {
                self.offline_skips.fetch_add(1, Ordering::Relaxed);
                false
            }
        }
    }

    fn build_single_field_osc(
        dsp: &ChannelDspShadow,
        slave_ch: u8,
        sub: u8,
        field: ParamField,
    ) -> Option<(&'static str, Vec<OscType>)> {
        let ch = OscType::Int(slave_ch as i32);
        match field {
            ParamField::TrimGain => Some(("/olms/ch/trim", vec![ch, OscType::Float(dsp.trim_gain)])),
            ParamField::Polarity => Some((
                "/olms/ch/polarity",
                vec![ch, OscType::Int(if dsp.polarity { 1 } else { 0 })],
            )),
            ParamField::StripOrder => {
                Some(("/olms/ch/order", vec![ch, OscType::Int(dsp.order as i32)]))
            }
            ParamField::HpfEnabled | ParamField::HpfFreq | ParamField::HpfSlope => Some((
                "/olms/ch/hpf",
                vec![
                    ch,
                    OscType::Int(if dsp.hpf_enabled { 1 } else { 0 }),
                    OscType::Float(dsp.hpf_freq),
                    OscType::Int(dsp.hpf_slope as i32),
                ],
            )),
            ParamField::LpfEnabled | ParamField::LpfFreq | ParamField::LpfSlope => Some((
                "/olms/ch/lpf",
                vec![
                    ch,
                    OscType::Int(if dsp.lpf_enabled { 1 } else { 0 }),
                    OscType::Float(dsp.lpf_freq),
                    OscType::Int(dsp.lpf_slope as i32),
                ],
            )),
            ParamField::GateOpenDb
            | ParamField::GateCloseDb
            | ParamField::GateReductionDb
            | ParamField::GateAttackMs
            | ParamField::GateHoldMs
            | ParamField::GateReleaseMs => Some((
                "/olms/ch/gate",
                vec![
                    ch,
                    OscType::Float(dsp.gate_open_db),
                    OscType::Float(dsp.gate_close_db),
                    OscType::Float(dsp.gate_reduction_db),
                    OscType::Float(dsp.gate_attack_ms),
                    OscType::Float(dsp.gate_hold_ms),
                    OscType::Float(dsp.gate_release_ms),
                ],
            )),
            ParamField::CompThreshDb
            | ParamField::CompKneeDb
            | ParamField::CompRatio
            | ParamField::CompAttackMs
            | ParamField::CompReleaseMs
            | ParamField::CompHoldMs => Some((
                "/olms/ch/comp",
                vec![
                    ch,
                    OscType::Float(dsp.comp_thresh_db),
                    OscType::Float(dsp.comp_knee_db),
                    OscType::Float(dsp.comp_ratio),
                    OscType::Float(dsp.comp_attack_ms),
                    OscType::Float(dsp.comp_release_ms),
                    OscType::Float(dsp.comp_hold_ms),
                ],
            )),
            ParamField::EqBandEnabled
            | ParamField::EqBandType
            | ParamField::EqBandFreq
            | ParamField::EqBandGainDb
            | ParamField::EqBandQ => {
                if sub >= 8 {
                    return None;
                }
                let e = &dsp.eq[sub as usize];
                Some((
                    "/olms/ch/eq",
                    vec![
                        ch,
                        OscType::Int(sub as i32),
                        OscType::Int(if e.enabled { 1 } else { 0 }),
                        OscType::Int(e.mode as i32),
                        OscType::Float(e.freq),
                        OscType::Float(e.gain_db),
                        OscType::Float(e.q),
                    ],
                ))
            }
            _ => None,
        }
    }

    pub async fn send_full_strip(&self, dst: SocketAddr, slave_ch: u8, dsp: &ChannelDspShadow) {
        let ch = OscType::Int(slave_ch as i32);
        let _ = self
            .send_osc(dst, "/olms/ch/trim", vec![ch.clone(), OscType::Float(dsp.trim_gain)])
            .await;
        let _ = self
            .send_osc(
                dst,
                "/olms/ch/polarity",
                vec![ch.clone(), OscType::Int(if dsp.polarity { 1 } else { 0 })],
            )
            .await;
        let _ = self
            .send_osc(
                dst,
                "/olms/ch/order",
                vec![ch.clone(), OscType::Int(dsp.order as i32)],
            )
            .await;
        let _ = self
            .send_osc(
                dst,
                "/olms/ch/hpf",
                vec![
                    ch.clone(),
                    OscType::Int(if dsp.hpf_enabled { 1 } else { 0 }),
                    OscType::Float(dsp.hpf_freq),
                    OscType::Int(dsp.hpf_slope as i32),
                ],
            )
            .await;
        let _ = self
            .send_osc(
                dst,
                "/olms/ch/lpf",
                vec![
                    ch.clone(),
                    OscType::Int(if dsp.lpf_enabled { 1 } else { 0 }),
                    OscType::Float(dsp.lpf_freq),
                    OscType::Int(dsp.lpf_slope as i32),
                ],
            )
            .await;
        let _ = self
            .send_osc(
                dst,
                "/olms/ch/gate",
                vec![
                    ch.clone(),
                    OscType::Float(dsp.gate_open_db),
                    OscType::Float(dsp.gate_close_db),
                    OscType::Float(dsp.gate_reduction_db),
                    OscType::Float(dsp.gate_attack_ms),
                    OscType::Float(dsp.gate_hold_ms),
                    OscType::Float(dsp.gate_release_ms),
                ],
            )
            .await;
        let _ = self
            .send_osc(
                dst,
                "/olms/ch/comp",
                vec![
                    ch.clone(),
                    OscType::Float(dsp.comp_thresh_db),
                    OscType::Float(dsp.comp_knee_db),
                    OscType::Float(dsp.comp_ratio),
                    OscType::Float(dsp.comp_attack_ms),
                    OscType::Float(dsp.comp_release_ms),
                    OscType::Float(dsp.comp_hold_ms),
                ],
            )
            .await;
        for (band, e) in dsp.eq.iter().enumerate() {
            let _ = self
                .send_osc(
                    dst,
                    "/olms/ch/eq",
                    vec![
                        ch.clone(),
                        OscType::Int(band as i32),
                        OscType::Int(if e.enabled { 1 } else { 0 }),
                        OscType::Int(e.mode as i32),
                        OscType::Float(e.freq),
                        OscType::Float(e.gain_db),
                        OscType::Float(e.q),
                    ],
                )
                .await;
        }
    }

    pub async fn resync_channel(
        &self,
        snap: &ConsoleSnapshot,
        nodes: &NodesRegistry,
        ch_zero_based: usize,
    ) {
        if ch_zero_based >= 48 {
            return;
        }
        let Some((target, slave_ch)) =
            nodes.find_stagebox_channel_owner((ch_zero_based + 1) as u8)
        else {
            self.offline_skips.fetch_add(1, Ordering::Relaxed);
            return;
        };
        let dsp = snap.authoritative_slave_dsp(ch_zero_based);
        let dst = SocketAddr::new(target.ip, target.osc_port);
        self.send_full_strip(dst, slave_ch, dsp).await;
        self.resyncs.fetch_add(1, Ordering::Relaxed);
    }

    pub async fn resync_all_online_stageboxes(
        &self,
        snap: &ConsoleSnapshot,
        nodes: &NodesRegistry,
    ) {
        let stageboxes = nodes.online_stageboxes();
        for (target, local_channels) in stageboxes {
            let dst = SocketAddr::new(target.ip, target.osc_port);
            for (pos, &master_ch) in local_channels.iter().enumerate() {
                if master_ch == 0 || master_ch > 48 {
                    continue;
                }
                let dsp = snap.authoritative_slave_dsp((master_ch - 1) as usize);
                self.send_full_strip(dst, (pos + 1) as u8, dsp).await;
                self.resyncs.fetch_add(1, Ordering::Relaxed);
            }
        }
    }

    pub async fn mirror_param_change(
        &self,
        snap: &ConsoleSnapshot,
        nodes: &NodesRegistry,
        param_id: u32,
    ) {
        let (Some(dom), Some(field)) = (param_domain(param_id), param_field(param_id)) else {
            return;
        };
        if dom == ParamDomain::Console && field == ParamField::ConsoleMode {
            self.resync_all_online_stageboxes(snap, nodes).await;
            return;
        }
        if !matches!(dom, ParamDomain::Channel | ParamDomain::MonChannel) {
            return;
        }
        let ch = param_strip(param_id) as usize;
        if ch >= 48 {
            return;
        }
        if field == ParamField::MonSplit {
            self.resync_channel(snap, nodes, ch).await;
            return;
        }

        let use_mon = snap.is_dual_engineer() || snap.is_ch_mon_split(ch);
        if dom == ParamDomain::Channel && use_mon {
            return;
        }
        if dom == ParamDomain::MonChannel && !use_mon {
            return;
        }

        let Some((target, slave_ch)) = nodes.find_stagebox_channel_owner((ch + 1) as u8) else {
            return;
        };
        let dsp = if use_mon {
            &snap.mon_dsp[ch]
        } else {
            &snap.foh_dsp[ch]
        };
        if let Some((addr, args)) =
            Self::build_single_field_osc(dsp, slave_ch, param_sub(param_id), field)
        {
            let dst = SocketAddr::new(target.ip, target.osc_port);
            let _ = self.send_osc(dst, addr, args).await;
        }
    }

    /// Background 1 Hz watcher: auto-resyncs any `slave-stagebox` that transitions offline -> online.
    pub async fn check_reconnects(&self, ipc: &EngineIpcClient, nodes: &NodesRegistry) {
        let current: Vec<_> = nodes.online_stageboxes();
        let current_ids: HashSet<String> =
            current.iter().map(|(t, _)| t.node_id.clone()).collect();
        let newly_online: Vec<_> = {
            let mut seen = self.seen_online.lock().await;
            let added: Vec<_> = current
                .into_iter()
                .filter(|(t, _)| !seen.contains(&t.node_id))
                .collect();
            *seen = current_ids;
            added
        };
        if newly_online.is_empty() {
            return;
        }
        let snap = ipc.snapshot.read().await.clone();
        for (target, local_channels) in newly_online {
            let dst = SocketAddr::new(target.ip, target.osc_port);
            for (pos, &master_ch) in local_channels.iter().enumerate() {
                if master_ch == 0 || master_ch > 48 {
                    continue;
                }
                let dsp = snap.authoritative_slave_dsp((master_ch - 1) as usize);
                self.send_full_strip(dst, (pos + 1) as u8, dsp).await;
                self.resyncs.fetch_add(1, Ordering::Relaxed);
            }
        }
    }
}

pub async fn run_reconnect_watcher(
    mirror: SlaveMirror,
    ipc: EngineIpcClient,
    nodes: NodesRegistry,
) {
    let mut tick = tokio::time::interval(Duration::from_secs(1));
    loop {
        tick.tick().await;
        mirror.check_reconnects(&ipc, &nodes).await;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::protocol::{make_param_id, SCENE_FLAG_CH_MON_SPLIT};
    use rosc::decoder;

    async fn recv_one(sock: &UdpSocket) -> OscMessage {
        let mut buf = [0u8; 512];
        let (n, _) = tokio::time::timeout(Duration::from_millis(300), sock.recv_from(&mut buf))
            .await
            .expect("expected mirrored OSC packet")
            .unwrap();
        let (_, pkt) = decoder::decode_udp(&buf[..n]).unwrap();
        match pkt {
            OscPacket::Message(m) => m,
            _ => panic!("expected OscMessage"),
        }
    }

    #[tokio::test]
    async fn mirrors_unified_foh_then_mon_branch_and_resyncs_on_reconnect() {
        let slave_rx = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let slave_port = slave_rx.local_addr().unwrap().port();
        let mirror = SlaveMirror::bind_default().await;

        let nodes_online = NodesRegistry::from_json_str(&format!(
            r#"{{
                "self_node_id": "master-01",
                "nodes": [{{
                    "node_id": "stage-1",
                    "role": "slave-stagebox",
                    "ip": "127.0.0.1",
                    "osc_port": {slave_port},
                    "local_channels": [3, 4],
                    "state": "online"
                }}]
            }}"#
        ))
        .unwrap();

        let mut snap = ConsoleSnapshot::default();
        snap.foh_dsp[2].trim_gain = 1.75;
        snap.mon_dsp[2].trim_gain = 0.65;

        let trim_ch3 = make_param_id(ParamDomain::Channel, 2, 0, ParamField::TrimGain);
        mirror.mirror_param_change(&snap, &nodes_online, trim_ch3).await;
        let msg = recv_one(&slave_rx).await;
        assert_eq!(msg.addr, "/olms/ch/trim");
        assert_eq!(msg.args, vec![OscType::Int(1), OscType::Float(1.75)]);

        snap.channels[2].flags |= SCENE_FLAG_CH_MON_SPLIT;
        mirror.mirror_param_change(&snap, &nodes_online, trim_ch3).await;
        let mut buf = [0u8; 256];
        assert!(
            tokio::time::timeout(Duration::from_millis(80), slave_rx.recv_from(&mut buf))
                .await
                .is_err(),
            "FOH edit must NOT overwrite Slave IEM when Split is active"
        );
        let mon_trim_ch3 = make_param_id(ParamDomain::MonChannel, 2, 0, ParamField::TrimGain);
        mirror.mirror_param_change(&snap, &nodes_online, mon_trim_ch3).await;
        let msg2 = recv_one(&slave_rx).await;
        assert_eq!(msg2.addr, "/olms/ch/trim");
        assert_eq!(msg2.args, vec![OscType::Int(1), OscType::Float(0.65)]);

        let nodes_offline = NodesRegistry::from_json_str(&format!(
            r#"{{
                "self_node_id": "master-01",
                "nodes": [{{
                    "node_id": "stage-1",
                    "role": "slave-stagebox",
                    "ip": "127.0.0.1",
                    "osc_port": {slave_port},
                    "local_channels": [3, 4],
                    "state": "offline"
                }}]
            }}"#
        ))
        .unwrap();
        let ipc = EngineIpcClient::new("/tmp/olms_no_sock_mirror_test.sock");
        *ipc.snapshot.write().await = snap.clone();
        mirror.check_reconnects(&ipc, &nodes_offline).await;
        assert!(
            tokio::time::timeout(Duration::from_millis(80), slave_rx.recv_from(&mut buf))
                .await
                .is_err()
        );
        mirror.check_reconnects(&ipc, &nodes_online).await;
        let first = recv_one(&slave_rx).await;
        assert_eq!(first.addr, "/olms/ch/trim");
        assert_eq!(first.args, vec![OscType::Int(1), OscType::Float(0.65)]);
        assert!(mirror.resyncs.load(Ordering::Relaxed) >= 2);
    }
}
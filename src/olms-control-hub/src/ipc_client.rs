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

//! Resilient async `AF_UNIX` client for `/run/olms/control.sock` with shadow state hydration.

use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::sync::Arc;
use std::time::Duration;

use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::UnixStream;
use tokio::sync::{Mutex, RwLock};
use tokio::time::timeout;

use crate::protocol::{
    as_bytes, read_struct, BusStateItem, ChannelStateItem, CommitScenePayload, CtrlHeader,
    CtrlOpcode, EngineMode, GetSceneChunkReplyHeader, GetSceneChunkReq, GlobalSceneState,
    CloneFohToMonPayload, MonChannelStateItem, ReplyErrPayload, SceneChunkKind, SetModePayload,
    SetParamPayload, StateSummaryPayload, CTRL_MAGIC, CTRL_MAX_PAYLOAD, CTRL_VERSION,
    MAX_BATCH_PARAMS, NUM_AUX, NUM_CHANNELS, SCENE_FLAG_CH_MON_SPLIT, SCENE_FLAG_CH_POLARITY, TOTAL_BUSES,
    TOTAL_CH_AUX_SENDS,
};
use crate::scenes::SceneDocument;

const RPC_TIMEOUT: Duration = Duration::from_secs(2);

#[derive(Debug, Clone, Copy)]
pub struct EqBandShadow {
    pub mode: u8,
    pub enabled: bool,
    pub freq: f32,
    pub gain_db: f32,
    pub q: f32,
}

#[derive(Debug, Clone)]
pub struct ChannelDspShadow {
    pub trim_gain: f32,
    pub polarity: bool,
    pub order: u8,
    pub hpf_enabled: bool,
    pub hpf_freq: f32,
    pub hpf_slope: u8,
    pub lpf_enabled: bool,
    pub lpf_freq: f32,
    pub lpf_slope: u8,
    pub gate_open_db: f32,
    pub gate_close_db: f32,
    pub gate_reduction_db: f32,
    pub gate_attack_ms: f32,
    pub gate_hold_ms: f32,
    pub gate_release_ms: f32,
    pub comp_thresh_db: f32,
    pub comp_knee_db: f32,
    pub comp_ratio: f32,
    pub comp_attack_ms: f32,
    pub comp_release_ms: f32,
    pub comp_hold_ms: f32,
    pub eq: [EqBandShadow; 8],
}

impl Default for ChannelDspShadow {
    fn default() -> Self {
        Self {
            trim_gain: 1.0,
            polarity: false,
            order: 0,
            hpf_enabled: true,
            hpf_freq: 80.0,
            hpf_slope: 2,
            lpf_enabled: false,
            lpf_freq: 18000.0,
            lpf_slope: 1,
            gate_open_db: -42.0,
            gate_close_db: -48.0,
            gate_reduction_db: -24.0,
            gate_attack_ms: 1.5,
            gate_hold_ms: 25.0,
            gate_release_ms: 120.0,
            comp_thresh_db: -18.0,
            comp_knee_db: 6.0,
            comp_ratio: 3.0,
            comp_attack_ms: 5.0,
            comp_release_ms: 80.0,
            comp_hold_ms: 0.0,
            eq: [
                EqBandShadow { mode: 3, enabled: true, freq: 90.0, gain_db: 0.0, q: 0.707 },
                EqBandShadow { mode: 5, enabled: true, freq: 180.0, gain_db: 0.5, q: 1.0 },
                EqBandShadow { mode: 5, enabled: true, freq: 280.0, gain_db: -1.5, q: 1.2 },
                EqBandShadow { mode: 5, enabled: true, freq: 800.0, gain_db: 0.0, q: 1.0 },
                EqBandShadow { mode: 5, enabled: true, freq: 2500.0, gain_db: 1.2, q: 1.1 },
                EqBandShadow { mode: 5, enabled: true, freq: 5000.0, gain_db: 0.8, q: 1.0 },
                EqBandShadow { mode: 4, enabled: true, freq: 10000.0, gain_db: 1.0, q: 0.707 },
                EqBandShadow { mode: 5, enabled: true, freq: 14000.0, gain_db: 0.0, q: 1.0 },
            ],
        }
    }
}

impl ChannelDspShadow {
    pub fn apply_field(&mut self, field: crate::protocol::ParamField, sub: usize, value: f32) {
        use crate::protocol::ParamField;
        match field {
            ParamField::TrimGain => self.trim_gain = value.clamp(0.0, 10.0),
            ParamField::Polarity => self.polarity = value >= 0.5,
            ParamField::StripOrder => self.order = (value as i32).clamp(0, 5) as u8,
            ParamField::HpfEnabled => self.hpf_enabled = value >= 0.5,
            ParamField::HpfFreq => self.hpf_freq = value.clamp(20.0, 2000.0),
            ParamField::HpfSlope => self.hpf_slope = if value >= 1.5 { 2 } else { 1 },
            ParamField::LpfEnabled => self.lpf_enabled = value >= 0.5,
            ParamField::LpfFreq => self.lpf_freq = value.clamp(1000.0, 22000.0),
            ParamField::LpfSlope => self.lpf_slope = if value >= 1.5 { 2 } else { 1 },
            ParamField::GateOpenDb => self.gate_open_db = value.clamp(-90.0, 0.0),
            ParamField::GateCloseDb => self.gate_close_db = value.clamp(-96.0, 0.0),
            ParamField::GateReductionDb => self.gate_reduction_db = value.clamp(-90.0, 0.0),
            ParamField::GateAttackMs => self.gate_attack_ms = value.clamp(0.05, 200.0),
            ParamField::GateHoldMs => self.gate_hold_ms = value.clamp(0.0, 2000.0),
            ParamField::GateReleaseMs => self.gate_release_ms = value.clamp(1.0, 5000.0),
            ParamField::EqBandEnabled if sub < 8 => self.eq[sub].enabled = value >= 0.5,
            ParamField::EqBandType if sub < 8 => self.eq[sub].mode = (value as i32).clamp(0, 7) as u8,
            ParamField::EqBandFreq if sub < 8 => self.eq[sub].freq = value.clamp(20.0, 22000.0),
            ParamField::EqBandGainDb if sub < 8 => self.eq[sub].gain_db = value.clamp(-24.0, 24.0),
            ParamField::EqBandQ if sub < 8 => self.eq[sub].q = value.clamp(0.1, 20.0),
            ParamField::CompThreshDb => self.comp_thresh_db = value.clamp(-60.0, 0.0),
            ParamField::CompKneeDb => self.comp_knee_db = value.clamp(0.0, 24.0),
            ParamField::CompRatio => self.comp_ratio = value.clamp(1.0, 20.0),
            ParamField::CompAttackMs => self.comp_attack_ms = value.clamp(0.05, 200.0),
            ParamField::CompReleaseMs => self.comp_release_ms = value.clamp(1.0, 5000.0),
            ParamField::CompHoldMs => self.comp_hold_ms = value.clamp(0.0, 2000.0),
            _ => {}
        }
    }
}

#[derive(Debug, Clone)]
pub struct ConsoleSnapshot {
    pub summary: StateSummaryPayload,
    pub channels: Vec<ChannelStateItem>,
    pub mon_channels: Vec<MonChannelStateItem>,
    pub foh_dsp: Vec<ChannelDspShadow>,
    pub mon_dsp: Vec<ChannelDspShadow>,
    pub buses: Vec<BusStateItem>,
    pub ch_aux_sends: Vec<f32>,
    pub global: GlobalSceneState,
    pub aux_mon_mask: u16,
}

impl Default for ConsoleSnapshot {
    fn default() -> Self {
        Self {
            summary: StateSummaryPayload {
                active_tier_ch: 48,
                master_fader_gain: 1.0,
                ..StateSummaryPayload::default()
            },
            channels: vec![ChannelStateItem::default(); NUM_CHANNELS],
            mon_channels: vec![MonChannelStateItem::default(); NUM_CHANNELS],
            foh_dsp: vec![ChannelDspShadow::default(); NUM_CHANNELS],
            mon_dsp: vec![ChannelDspShadow::default(); NUM_CHANNELS],
            buses: vec![BusStateItem::default(); TOTAL_BUSES],
            ch_aux_sends: vec![0.0; TOTAL_CH_AUX_SENDS],
            global: GlobalSceneState::default(),
            aux_mon_mask: 0xFFFF,
        }
    }
}

impl ConsoleSnapshot {
    pub fn to_scene_doc(&self, id: String, name: String) -> SceneDocument {
        SceneDocument::from_engine_snapshot(
            id,
            name,
            self.summary.active_tier_ch,
            &self.channels,
            &self.buses,
            &self.ch_aux_sends,
            &self.global,
        )
    }

    pub fn mode(&self) -> EngineMode {
        EngineMode::from_u32(self.summary.engine_mode)
    }

    pub fn is_dual_engineer(&self) -> bool {
        self.global.console_mode != 0
    }

    pub fn is_ch_mon_split(&self, ch_zero_based: usize) -> bool {
        self.channels
            .get(ch_zero_based)
            .map(|c| (c.flags & SCENE_FLAG_CH_MON_SPLIT) != 0)
            .unwrap_or(false)
    }

    pub fn authoritative_slave_dsp(&self, ch_zero_based: usize) -> &ChannelDspShadow {
        if self.is_dual_engineer() || self.is_ch_mon_split(ch_zero_based) {
            &self.mon_dsp[ch_zero_based]
        } else {
            &self.foh_dsp[ch_zero_based]
        }
    }
}

#[derive(Debug)]
pub enum IpcError {
    Disconnected,
    Protocol(String),
    EngineErr(u32),
}

impl std::fmt::Display for IpcError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Disconnected => write!(f, "engine control socket disconnected"),
            Self::Protocol(s) => write!(f, "protocol error: {s}"),
            Self::EngineErr(code) => write!(f, "engine error code {code}"),
        }
    }
}

#[derive(Clone)]
pub struct EngineIpcClient {
    sock_path: PathBuf,
    stream: Arc<Mutex<Option<UnixStream>>>,
    seq: Arc<AtomicU32>,
    connected: Arc<AtomicBool>,
    pub snapshot: Arc<RwLock<ConsoleSnapshot>>,
}

impl EngineIpcClient {
    pub fn new(sock_path: impl Into<PathBuf>) -> Self {
        Self {
            sock_path: sock_path.into(),
            stream: Arc::new(Mutex::new(None)),
            seq: Arc::new(AtomicU32::new(1)),
            connected: Arc::new(AtomicBool::new(false)),
            snapshot: Arc::new(RwLock::new(ConsoleSnapshot::default())),
        }
    }

    pub fn is_connected(&self) -> bool {
        self.connected.load(Ordering::Acquire)
    }

    pub async fn connect_and_hydrate(&self) -> Result<ConsoleSnapshot, IpcError> {
        let mut st = timeout(RPC_TIMEOUT, UnixStream::connect(&self.sock_path))
            .await
            .map_err(|_| IpcError::Disconnected)?
            .map_err(|_| IpcError::Disconnected)?;

        // Handshake
        let _ = self.rpc_on_stream(&mut st, CtrlOpcode::Hello, &[]).await?;
        let sum_bytes = self
            .rpc_on_stream(&mut st, CtrlOpcode::GetStateSummary, &[])
            .await?;
        let summary: StateSummaryPayload = read_struct(&sum_bytes)
            .ok_or_else(|| IpcError::Protocol("short StateSummaryPayload".to_string()))?;

        // Hydrate full console shadow snapshot in paginated chunks <= 2048 B.
        let ch_req = GetSceneChunkReq {
            kind: SceneChunkKind::Channels as u32,
            start_idx: 0,
            count: NUM_CHANNELS as u32,
        };
        let ch_bytes = self
            .rpc_on_stream(&mut st, CtrlOpcode::GetSceneChunk, as_bytes(&ch_req))
            .await?;
        let channels = decode_chunk_items::<ChannelStateItem>(&ch_bytes)?;

        let bus_req = GetSceneChunkReq {
            kind: SceneChunkKind::Buses as u32,
            start_idx: 0,
            count: TOTAL_BUSES as u32,
        };
        let bus_bytes = self
            .rpc_on_stream(&mut st, CtrlOpcode::GetSceneChunk, as_bytes(&bus_req))
            .await?;
        let buses = decode_chunk_items::<BusStateItem>(&bus_bytes)?;

        let gl_req = GetSceneChunkReq {
            kind: SceneChunkKind::Global as u32,
            start_idx: 0,
            count: 1,
        };
        let gl_bytes = self
            .rpc_on_stream(&mut st, CtrlOpcode::GetSceneChunk, as_bytes(&gl_req))
            .await?;
        let globals = decode_chunk_items::<GlobalSceneState>(&gl_bytes)?;
        let global = globals.into_iter().next().unwrap_or_default();

        let mut ch_aux_sends = Vec::with_capacity(TOTAL_CH_AUX_SENDS);
        let mut start = 0u32;
        while (start as usize) < TOTAL_CH_AUX_SENDS {
            let sreq = GetSceneChunkReq {
                kind: SceneChunkKind::ChAuxSends as u32,
                start_idx: start,
                count: 384,
            };
            let sbytes = self
                .rpc_on_stream(&mut st, CtrlOpcode::GetSceneChunk, as_bytes(&sreq))
                .await?;
            let hdr: GetSceneChunkReplyHeader = read_struct(&sbytes)
                .ok_or_else(|| IpcError::Protocol("short GetSceneChunkReplyHeader".to_string()))?;
            let items = decode_chunk_items::<f32>(&sbytes)?;
            let got = items.len() as u32;
            ch_aux_sends.extend(items);
            if got == 0 || start + got >= hdr.total {
                break;
            }
            start += got;
        }
        ch_aux_sends.resize(TOTAL_CH_AUX_SENDS, 0.0);

        let dd_req = GetSceneChunkReq {
            kind: SceneChunkKind::DualDeskAux as u32,
            start_idx: 0,
            count: 1,
        };
        let aux_mon_mask = match self
            .rpc_on_stream(&mut st, CtrlOpcode::GetSceneChunk, as_bytes(&dd_req))
            .await
        {
            Ok(bytes) => decode_chunk_items::<crate::protocol::DualDeskAuxState>(&bytes)
                .ok()
                .and_then(|v| v.into_iter().next())
                .map(|d| d.aux_mon_mask)
                .unwrap_or(0xFFFF),
            Err(_) => 0xFFFF,
        };

        let mc_req = GetSceneChunkReq {
            kind: SceneChunkKind::MonChannels as u32,
            start_idx: 0,
            count: NUM_CHANNELS as u32,
        };
        let mon_channels = match self
            .rpc_on_stream(&mut st, CtrlOpcode::GetSceneChunk, as_bytes(&mc_req))
            .await
        {
            Ok(bytes) => decode_chunk_items::<MonChannelStateItem>(&bytes)
                .unwrap_or_else(|_| vec![MonChannelStateItem::default(); NUM_CHANNELS]),
            Err(_) => vec![MonChannelStateItem::default(); NUM_CHANNELS],
        };
        let mut foh_dsp = vec![ChannelDspShadow::default(); NUM_CHANNELS];
        let mut mon_dsp = vec![ChannelDspShadow::default(); NUM_CHANNELS];
        for (i, c) in channels.iter().enumerate().take(NUM_CHANNELS) {
            foh_dsp[i].trim_gain = c.trim_gain;
            foh_dsp[i].polarity = (c.flags & SCENE_FLAG_CH_POLARITY) != 0;
            foh_dsp[i].order = c.order;
        }
        for (i, mc) in mon_channels.iter().enumerate().take(NUM_CHANNELS) {
            mon_dsp[i].trim_gain = mc.trim_gain;
            mon_dsp[i].polarity = (mc.flags & (1u8 << 1)) != 0;
            mon_dsp[i].order = mc.order;
        }

        let snap = ConsoleSnapshot {
            summary,
            channels,
            mon_channels,
            foh_dsp,
            mon_dsp,
            buses,
            ch_aux_sends,
            global,
            aux_mon_mask,
        };
        {
            let mut guard = self.stream.lock().await;
            *guard = Some(st);
        }
        {
            let mut sguard = self.snapshot.write().await;
            *sguard = snap.clone();
        }
        self.connected.store(true, Ordering::Release);
        Ok(snap)
    }

    #[allow(dead_code)]
    pub async fn ping(&self) -> Result<(), IpcError> {
        let _ = self.rpc(CtrlOpcode::Ping, &[]).await?;
        Ok(())
    }

    pub async fn set_param(&self, param_id: u32, value: f32) -> Result<(), IpcError> {
        let p = SetParamPayload { param_id, value };
        let _ = self.rpc(CtrlOpcode::SetParam, as_bytes(&p)).await?;
        Ok(())
    }

    pub async fn batch_params(&self, params: &[SetParamPayload]) -> Result<(), IpcError> {
        let chunk_sz = MAX_BATCH_PARAMS.min(250);
        for chunk in params.chunks(chunk_sz) {
            let mut buf = Vec::with_capacity(chunk.len() * std::mem::size_of::<SetParamPayload>());
            for item in chunk {
                buf.extend_from_slice(as_bytes(item));
            }
            let _ = self.rpc(CtrlOpcode::BatchParams, &buf).await?;
        }
        Ok(())
    }

    pub async fn rec_start(&self, path: &str) -> Result<(), IpcError> {
        let pp = crate::protocol::PathPayload::new(path, 0);
        let _ = self.rpc(CtrlOpcode::RecStart, as_bytes(&pp)).await?;
        Ok(())
    }

    pub async fn rec_stop(&self) -> Result<(), IpcError> {
        let _ = self.rpc(CtrlOpcode::RecStop, &[]).await?;
        Ok(())
    }

    pub async fn vsc_open(&self, path: &str, auto_heal: bool) -> Result<(), IpcError> {
        let pp = crate::protocol::PathPayload::new(path, if auto_heal { 1 } else { 0 });
        let _ = self.rpc(CtrlOpcode::VscOpen, as_bytes(&pp)).await?;
        Ok(())
    }

    pub async fn vsc_play(&self) -> Result<(), IpcError> {
        let _ = self.rpc(CtrlOpcode::VscPlay, &[]).await?;
        Ok(())
    }

    pub async fn vsc_pause(&self) -> Result<(), IpcError> {
        let _ = self.rpc(CtrlOpcode::VscPause, &[]).await?;
        Ok(())
    }

    pub async fn vsc_close(&self) -> Result<(), IpcError> {
        let _ = self.rpc(CtrlOpcode::VscClose, &[]).await?;
        Ok(())
    }

    pub async fn vsc_seek(&self, frame: u64) -> Result<(), IpcError> {
        let sp = crate::protocol::SeekPayload { frame };
        let _ = self.rpc(CtrlOpcode::VscSeek, as_bytes(&sp)).await?;
        Ok(())
    }

    pub async fn get_multitrack_status(
        &self,
    ) -> Result<crate::protocol::MultitrackStatusPayload, IpcError> {
        let body = self.rpc(CtrlOpcode::GetMultitrackStatus, &[]).await?;
        read_struct::<crate::protocol::MultitrackStatusPayload>(&body)
            .ok_or_else(|| IpcError::Protocol("short MultitrackStatusPayload".to_string()))
    }

    pub async fn clone_foh_to_mon(&self, channel: u32, clone_all: bool) -> Result<u64, IpcError> {
        let p = CloneFohToMonPayload {
            channel,
            clone_all: if clone_all { 1 } else { 0 },
        };
        let reply = self.rpc(CtrlOpcode::CloneFohToMon, as_bytes(&p)).await?;
        let gen: u64 = read_struct(&reply)
            .ok_or_else(|| IpcError::Protocol("short CloneFohToMon reply".to_string()))?;
        let mut sc = self.snapshot.write().await;
        sc.summary.scene_generation = gen;
        if clone_all {
            for i in 0..NUM_CHANNELS {
                sc.mon_dsp[i] = sc.foh_dsp[i].clone();
            }
        } else if (channel as usize) < NUM_CHANNELS {
            let idx = channel as usize;
            sc.mon_dsp[idx] = sc.foh_dsp[idx].clone();
        }
        Ok(gen)
    }

    pub async fn commit_scene(&self, apply_matrix_gains: bool) -> Result<u64, IpcError> {
        let cp = CommitScenePayload {
            apply_matrix_gains: if apply_matrix_gains { 1 } else { 0 },
        };
        let reply = self.rpc(CtrlOpcode::CommitScene, as_bytes(&cp)).await?;
        let gen = read_struct::<u64>(&reply).unwrap_or(0);
        let mut sguard = self.snapshot.write().await;
        sguard.summary.scene_generation = gen;
        Ok(gen)
    }

    pub async fn set_mode(&self, mode: EngineMode) -> Result<(), IpcError> {
        let mp = SetModePayload { mode: mode as u32 };
        let _ = self.rpc(CtrlOpcode::SetMode, as_bytes(&mp)).await?;
        let mut sguard = self.snapshot.write().await;
        sguard.summary.engine_mode = mode as u32;
        Ok(())
    }

    pub async fn refresh_summary(&self) -> Result<StateSummaryPayload, IpcError> {
        let prev_gen = self.snapshot.read().await.summary.scene_generation;
        let reply = self.rpc(CtrlOpcode::GetStateSummary, &[]).await?;
        let summary: StateSummaryPayload = read_struct(&reply)
            .ok_or_else(|| IpcError::Protocol("short StateSummaryPayload".to_string()))?;

        // Sync out-of-band engine updates (e.g., direct UDP OSC on :3819) whenever
        // scene_generation advances, keeping all RPC awaits outside write locks.
        let (new_global, new_aux_mask, new_channels) = if summary.scene_generation != prev_gen {
            let gl_req = GetSceneChunkReq {
                kind: SceneChunkKind::Global as u32,
                start_idx: 0,
                count: 1,
            };
            let global = match self.rpc(CtrlOpcode::GetSceneChunk, as_bytes(&gl_req)).await {
                Ok(bytes) => decode_chunk_items::<GlobalSceneState>(&bytes)
                    .ok()
                    .and_then(|v| v.into_iter().next()),
                Err(_) => None,
            };

            let dd_req = GetSceneChunkReq {
                kind: SceneChunkKind::DualDeskAux as u32,
                start_idx: 0,
                count: 1,
            };
            let aux_mask = match self.rpc(CtrlOpcode::GetSceneChunk, as_bytes(&dd_req)).await {
                Ok(bytes) => decode_chunk_items::<crate::protocol::DualDeskAuxState>(&bytes)
                    .ok()
                    .and_then(|v| v.into_iter().next())
                    .map(|d| d.aux_mon_mask),
                Err(_) => None,
            };

            let ch_req = GetSceneChunkReq {
                kind: SceneChunkKind::Channels as u32,
                start_idx: 0,
                count: NUM_CHANNELS as u32,
            };
            let channels = match self.rpc(CtrlOpcode::GetSceneChunk, as_bytes(&ch_req)).await {
                Ok(bytes) => decode_chunk_items::<ChannelStateItem>(&bytes).ok(),
                Err(_) => None,
            };
            (global, aux_mask, channels)
        } else {
            (None, None, None)
        };

        let mut sguard = self.snapshot.write().await;
        sguard.summary = summary;
        if let Some(gl) = new_global {
            sguard.global = gl;
        }
        if let Some(mask) = new_aux_mask {
            sguard.aux_mon_mask = mask;
        }
        if let Some(chs) = new_channels {
            if chs.len() == NUM_CHANNELS {
                for (i, c) in chs.iter().enumerate() {
                    if let Some(dsp) = sguard.foh_dsp.get_mut(i) {
                        dsp.trim_gain = c.trim_gain;
                        dsp.polarity = (c.flags & SCENE_FLAG_CH_POLARITY) != 0;
                        dsp.order = c.order;
                    }
                }
                sguard.channels = chs;
            }
        }
        Ok(summary)
    }

    pub async fn apply_param_and_update_shadow(&self, param_id: u32, value: f32) -> Result<(), IpcError> {
        self.set_param(param_id, value).await?;
        self.update_shadow_param(param_id, value).await;
        Ok(())
    }

    pub async fn update_shadow_param(&self, param_id: u32, value: f32) {
        use crate::protocol::{
            param_domain, param_field, param_strip, param_sub, ParamDomain, ParamField,
            SCENE_FLAG_BUS_ACTIVE, SCENE_FLAG_BUS_MUTE, SCENE_FLAG_BUS_SOLO_AFL,
            SCENE_FLAG_BUS_SOLO_PFL, SCENE_FLAG_CH_MUTE, SCENE_FLAG_CH_POLARITY,
            SCENE_FLAG_CH_SOLO_AFL, SCENE_FLAG_CH_SOLO_PFL, SCENE_FLAG_CH_VSC,
        };
        let (Some(dom), Some(field)) = (param_domain(param_id), param_field(param_id)) else {
            return;
        };
        let idx = param_strip(param_id) as usize;
        let sub = param_sub(param_id) as usize;
        let mut sc = self.snapshot.write().await;
        let set_bit = |flags: &mut u8, mask: u8, on: bool| {
            if on {
                *flags |= mask;
            } else {
                *flags &= !mask;
            }
        };
        let apply_bus = |b: &mut BusStateItem| match field {
            ParamField::FaderGain => b.fader_gain = value,
            ParamField::TrimGain => b.trim_gain = value,
            ParamField::Pan => b.pan = value.clamp(-1.0, 1.0),
            ParamField::Active => set_bit(&mut b.flags, SCENE_FLAG_BUS_ACTIVE, value >= 0.5),
            ParamField::Mute => set_bit(&mut b.flags, SCENE_FLAG_BUS_MUTE, value >= 0.5),
            ParamField::SoloPfl => set_bit(&mut b.flags, SCENE_FLAG_BUS_SOLO_PFL, value >= 0.5),
            ParamField::SoloAfl => set_bit(&mut b.flags, SCENE_FLAG_BUS_SOLO_AFL, value >= 0.5),
            _ => {}
        };
        match dom {
            ParamDomain::Channel => {
                if let Some(ch) = sc.channels.get_mut(idx) {
                    match field {
                        ParamField::FaderGain => ch.fader_gain = value,
                        ParamField::TrimGain => ch.trim_gain = value,
                        ParamField::Pan => ch.pan = value.clamp(-1.0, 1.0),
                        ParamField::Mute => set_bit(&mut ch.flags, SCENE_FLAG_CH_MUTE, value >= 0.5),
                        ParamField::SoloPfl => set_bit(&mut ch.flags, SCENE_FLAG_CH_SOLO_PFL, value >= 0.5),
                        ParamField::SoloAfl => set_bit(&mut ch.flags, SCENE_FLAG_CH_SOLO_AFL, value >= 0.5),
                        ParamField::Polarity => set_bit(&mut ch.flags, SCENE_FLAG_CH_POLARITY, value >= 0.5),
                        ParamField::VscPlayback => set_bit(&mut ch.flags, SCENE_FLAG_CH_VSC, value >= 0.5),
                        ParamField::StripOrder => ch.order = (value as i32).clamp(0, 5) as u8,
                        ParamField::MonSplit => set_bit(&mut ch.flags, crate::protocol::SCENE_FLAG_CH_MON_SPLIT, value >= 0.5),
                        ParamField::MonMuteLinked => set_bit(&mut ch.flags, crate::protocol::SCENE_FLAG_CH_MON_MUTE_LINKED, value >= 0.5),
                        _ => {}
                    }
                }
                if let Some(dsp) = sc.foh_dsp.get_mut(idx) {
                    dsp.apply_field(field, sub, value);
                }
                if field == ParamField::MonSplit && value >= 0.5 {
                    if let (Some(f), Some(m)) = (sc.foh_dsp.get(idx).cloned(), sc.mon_dsp.get_mut(idx)) {
                        *m = f;
                    }
                }
            }
            ParamDomain::Aux => {
                if let Some(b) = sc.buses.get_mut(idx) {
                    apply_bus(b);
                }
            }
            ParamDomain::Group => {
                if let Some(b) = sc.buses.get_mut(16 + idx) {
                    apply_bus(b);
                }
            }
            ParamDomain::Matrix => {
                if let Some(b) = sc.buses.get_mut(32 + idx) {
                    apply_bus(b);
                }
            }
            ParamDomain::MainMix => {
                if field == ParamField::PanLaw {
                    sc.global.global_pan_law = (value as i32).clamp(0, 2) as u8;
                } else if let Some(b) = sc.buses.get_mut(40) {
                    apply_bus(b);
                }
            }
            ParamDomain::Master => {
                if field == ParamField::PanLaw {
                    sc.global.global_pan_law = (value as i32).clamp(0, 2) as u8;
                } else if let Some(b) = sc.buses.get_mut(41) {
                    apply_bus(b);
                    if field == ParamField::FaderGain {
                        sc.summary.master_fader_gain = value;
                    }
                }
            }
            ParamDomain::MediaA => {
                if let Some(b) = sc.buses.get_mut(42) {
                    apply_bus(b);
                }
            }
            ParamDomain::MediaB => {
                if let Some(b) = sc.buses.get_mut(43) {
                    apply_bus(b);
                }
            }
            ParamDomain::Talkback => {
                if let Some(b) = sc.buses.get_mut(44) {
                    apply_bus(b);
                }
            }
            ParamDomain::Monitor => match field {
                ParamField::FaderGain => sc.global.monitor_level_gain = value,
                ParamField::Dim => sc.global.monitor_dim = if value >= 0.5 { 1 } else { 0 },
                ParamField::Mute => sc.global.monitor_mute = if value >= 0.5 { 1 } else { 0 },
                _ => {}
            },
            ParamDomain::Vca => {
                if idx < 12 {
                    match field {
                        ParamField::FaderGain => sc.global.vca_gain[idx] = value,
                        ParamField::Mute => sc.global.vca_mute[idx] = if value >= 0.5 { 1 } else { 0 },
                        _ => {}
                    }
                }
            }
            ParamDomain::Fx => {},
            ParamDomain::MuteGrp => {
                if idx < 12 {
                    if value >= 0.5 {
                        sc.global.active_mute_groups |= 1u16 << idx;
                    } else {
                        sc.global.active_mute_groups &= !(1u16 << idx);
                    }
                }
            }
            ParamDomain::Send => {
                if field == ParamField::SendGain && idx < NUM_CHANNELS && sub < NUM_AUX {
                    sc.ch_aux_sends[idx * NUM_AUX + sub] = value.max(0.0);
                }
            }
            ParamDomain::Console => {
                if field == ParamField::ConsoleMode {
                    let dual = value >= 0.5;
                    sc.global.console_mode = if dual { 1 } else { 0 };
                    let mask = crate::protocol::DUAL_FLAG_MONITOR_B_ACTIVE
                        | crate::protocol::DUAL_FLAG_TALKBACK_B_ACTIVE;
                    if dual {
                        sc.global.dual_desk_flags |= mask;
                    } else {
                        sc.global.dual_desk_flags &= !mask;
                    }
                } else if field == ParamField::FxAssignMon && idx < 8 {
                    if value >= 0.5 {
                        sc.global.fx_mon_mask |= 1u16 << idx;
                    } else {
                        sc.global.fx_mon_mask &= !(1u16 << idx);
                    }
                } else if field == ParamField::AuxAssignMon && idx < 16 {
                    if value >= 0.5 {
                        sc.aux_mon_mask |= 1u16 << idx;
                    } else {
                        sc.aux_mon_mask &= !(1u16 << idx);
                    }
                } else if field == ParamField::IntercomFohToMon {
                    let b = crate::protocol::DUAL_FLAG_INTERCOM_FOH_TO_MON;
                    if value >= 0.5 { sc.global.dual_desk_flags |= b; } else { sc.global.dual_desk_flags &= !b; }
                } else if field == ParamField::IntercomMonToFoh {
                    let b = crate::protocol::DUAL_FLAG_INTERCOM_MON_TO_FOH;
                    if value >= 0.5 { sc.global.dual_desk_flags |= b; } else { sc.global.dual_desk_flags &= !b; }
                }
            }
            ParamDomain::MonChannel => {
                if let Some(mc) = sc.mon_channels.get_mut(idx) {
                    match field {
                        ParamField::FaderGain => mc.fader_gain = value,
                        ParamField::TrimGain => mc.trim_gain = value,
                        ParamField::Mute => set_bit(&mut mc.flags, 1u8 << 0, value >= 0.5),
                        ParamField::Polarity => set_bit(&mut mc.flags, 1u8 << 1, value >= 0.5),
                        ParamField::SoloPfl => set_bit(&mut mc.flags, 1u8 << 2, value >= 0.5),
                        ParamField::StripOrder => mc.order = (value as i32).clamp(0, 5) as u8,
                        ParamField::MonSplit => {
                            if let Some(ch) = sc.channels.get_mut(idx) {
                                set_bit(&mut ch.flags, crate::protocol::SCENE_FLAG_CH_MON_SPLIT, value >= 0.5);
                            }
                            if value >= 0.5 {
                                if let (Some(f), Some(m)) = (sc.foh_dsp.get(idx).cloned(), sc.mon_dsp.get_mut(idx)) {
                                    *m = f;
                                }
                            }
                        }
                        _ => {}
                    }
                }
                if let Some(dsp) = sc.mon_dsp.get_mut(idx) {
                    dsp.apply_field(field, sub, value);
                }
            }
            ParamDomain::MonitorB | ParamDomain::TalkbackB => {}
        }
    }

    async fn rpc(&self, opcode: CtrlOpcode, payload: &[u8]) -> Result<Vec<u8>, IpcError> {
        let mut guard = self.stream.lock().await;
        let Some(ref mut st) = *guard else {
            self.connected.store(false, Ordering::Release);
            return Err(IpcError::Disconnected);
        };
        let res = self.rpc_on_stream(st, opcode, payload).await;
        if matches!(res, Err(IpcError::Disconnected)) {
            *guard = None;
            self.connected.store(false, Ordering::Release);
        }
        res
    }

    async fn rpc_on_stream(
        &self,
        st: &mut UnixStream,
        opcode: CtrlOpcode,
        payload: &[u8],
    ) -> Result<Vec<u8>, IpcError> {
        if payload.len() > CTRL_MAX_PAYLOAD {
            return Err(IpcError::Protocol("payload exceeds CTRL_MAX_PAYLOAD".to_string()));
        }
        let seq = self.seq.fetch_add(1, Ordering::Relaxed);
        let hdr = CtrlHeader {
            magic: CTRL_MAGIC,
            version: CTRL_VERSION,
            opcode: opcode as u16,
            seq,
            payload_len: payload.len() as u32,
        };
        let io_fut = async {
            st.write_all(as_bytes(&hdr))
                .await
                .map_err(|_| IpcError::Disconnected)?;
            if !payload.is_empty() {
                st.write_all(payload)
                    .await
                    .map_err(|_| IpcError::Disconnected)?;
            }
            st.flush().await.map_err(|_| IpcError::Disconnected)?;

            let mut rh_buf = [0u8; std::mem::size_of::<CtrlHeader>()];
            st.read_exact(&mut rh_buf)
                .await
                .map_err(|_| IpcError::Disconnected)?;
            let rh: CtrlHeader = read_struct(&rh_buf)
                .ok_or_else(|| IpcError::Protocol("bad reply header".to_string()))?;
            if rh.magic != CTRL_MAGIC || rh.version != CTRL_VERSION {
                return Err(IpcError::Protocol("magic/version mismatch".to_string()));
            }
            if rh.payload_len as usize > CTRL_MAX_PAYLOAD {
                return Err(IpcError::Protocol("oversized reply payload".to_string()));
            }
            let mut body = vec![0u8; rh.payload_len as usize];
            if !body.is_empty() {
                st.read_exact(&mut body)
                    .await
                    .map_err(|_| IpcError::Disconnected)?;
            }
            if rh.opcode == CtrlOpcode::ReplyErr as u16 {
                let code = read_struct::<ReplyErrPayload>(&body)
                    .map(|e| e.error_code)
                    .unwrap_or(2);
                return Err(IpcError::EngineErr(code));
            }
            if rh.opcode != CtrlOpcode::ReplyOk as u16 {
                return Err(IpcError::Protocol(format!("unexpected opcode {}", rh.opcode)));
            }
            Ok(body)
        };

        timeout(RPC_TIMEOUT, io_fut)
            .await
            .map_err(|_| IpcError::Disconnected)?
    }
}

fn decode_chunk_items<T: Copy>(bytes: &[u8]) -> Result<Vec<T>, IpcError> {
    let hdr_sz = std::mem::size_of::<GetSceneChunkReplyHeader>();
    let hdr: GetSceneChunkReplyHeader = read_struct(bytes)
        .ok_or_else(|| IpcError::Protocol("short chunk header".to_string()))?;
    let item_sz = std::mem::size_of::<T>();
    let need = hdr_sz + (hdr.count as usize) * item_sz;
    if bytes.len() < need {
        return Err(IpcError::Protocol("truncated chunk body".to_string()));
    }
    let mut out = Vec::with_capacity(hdr.count as usize);
    for i in 0..(hdr.count as usize) {
        let off = hdr_sz + i * item_sz;
        if let Some(it) = read_struct::<T>(&bytes[off..off + item_sz]) {
            out.push(it);
        }
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::AtomicU64;
    use tokio::net::UnixListener;

    fn pack_chunk<T: Copy>(kind: u32, start_idx: u32, total: u32, gen: u64, items: &[T]) -> Vec<u8> {
        let hdr = GetSceneChunkReplyHeader {
            kind,
            start_idx,
            count: items.len() as u32,
            total,
            scene_generation: gen,
        };
        let mut out = Vec::with_capacity(
            std::mem::size_of::<GetSceneChunkReplyHeader>() + items.len() * std::mem::size_of::<T>(),
        );
        out.extend_from_slice(as_bytes(&hdr));
        for it in items {
            out.extend_from_slice(as_bytes(it));
        }
        out
    }

    #[tokio::test]
    async fn refresh_summary_resyncs_console_mode_on_scene_gen_change() {
        let sock_path = std::env::temp_dir().join(format!(
            "olms_ipc_sync_test_{}.sock",
            std::process::id()
        ));
        let _ = std::fs::remove_file(&sock_path);
        let listener = UnixListener::bind(&sock_path).unwrap();

        let gen = Arc::new(AtomicU64::new(1));
        let console_mode = Arc::new(AtomicU32::new(0));
        let gen_srv = gen.clone();
        let mode_srv = console_mode.clone();

        let srv = tokio::spawn(async move {
            let (mut stream, _) = listener.accept().await.unwrap();
            loop {
                let mut hbuf = [0u8; std::mem::size_of::<CtrlHeader>()];
                if stream.read_exact(&mut hbuf).await.is_err() {
                    break;
                }
                let h: CtrlHeader = read_struct(&hbuf).unwrap();
                let mut req_body = vec![0u8; h.payload_len as usize];
                if !req_body.is_empty() && stream.read_exact(&mut req_body).await.is_err() {
                    break;
                }
                let g = gen_srv.load(Ordering::Acquire);
                let cm = mode_srv.load(Ordering::Acquire) as u8;
                let reply_body = if h.opcode == CtrlOpcode::Hello as u16 {
                    Vec::new()
                } else if h.opcode == CtrlOpcode::GetStateSummary as u16 {
                    let mut sum = StateSummaryPayload::default();
                    sum.scene_generation = g;
                    as_bytes(&sum).to_vec()
                } else if h.opcode == CtrlOpcode::GetSceneChunk as u16 {
                    let req: GetSceneChunkReq = read_struct(&req_body).unwrap();
                    if req.kind == SceneChunkKind::Channels as u32 {
                        let items = vec![ChannelStateItem::default(); NUM_CHANNELS];
                        pack_chunk(req.kind, 0, NUM_CHANNELS as u32, g, &items)
                    } else if req.kind == SceneChunkKind::Buses as u32 {
                        let items = vec![BusStateItem::default(); TOTAL_BUSES];
                        pack_chunk(req.kind, 0, TOTAL_BUSES as u32, g, &items)
                    } else if req.kind == SceneChunkKind::Global as u32 {
                        let mut gs = GlobalSceneState::default();
                        gs.console_mode = cm;
                        pack_chunk(req.kind, 0, 1, g, &[gs])
                    } else if req.kind == SceneChunkKind::ChAuxSends as u32 {
                        let count = req.count.min((TOTAL_CH_AUX_SENDS as u32).saturating_sub(req.start_idx));
                        let items = vec![0.0f32; count as usize];
                        pack_chunk(req.kind, req.start_idx, TOTAL_CH_AUX_SENDS as u32, g, &items)
                    } else if req.kind == SceneChunkKind::DualDeskAux as u32 {
                        let mut dd = crate::protocol::DualDeskAuxState::default();
                        dd.console_mode = cm;
                        dd.aux_mon_mask = 0x00FF;
                        pack_chunk(req.kind, 0, 1, g, &[dd])
                    } else if req.kind == SceneChunkKind::MonChannels as u32 {
                        let items = vec![MonChannelStateItem::default(); NUM_CHANNELS];
                        pack_chunk(req.kind, 0, NUM_CHANNELS as u32, g, &items)
                    } else {
                        Vec::new()
                    }
                } else {
                    Vec::new()
                };
                let rh = CtrlHeader {
                    magic: CTRL_MAGIC,
                    version: CTRL_VERSION,
                    opcode: CtrlOpcode::ReplyOk as u16,
                    seq: h.seq,
                    payload_len: reply_body.len() as u32,
                };
                if stream.write_all(as_bytes(&rh)).await.is_err() {
                    break;
                }
                if !reply_body.is_empty() && stream.write_all(&reply_body).await.is_err() {
                    break;
                }
            }
        });

        let ipc = EngineIpcClient::new(sock_path.clone());
        ipc.connect_and_hydrate().await.unwrap();
        assert!(!ipc.snapshot.read().await.is_dual_engineer());

        // Simulate out-of-band engine update (e.g., raw UDP OSC /olms/console/mode 1)
        console_mode.store(1, Ordering::Release);
        gen.store(2, Ordering::Release);
        ipc.refresh_summary().await.unwrap();
        assert!(ipc.snapshot.read().await.is_dual_engineer());
        assert_eq!(ipc.snapshot.read().await.aux_mon_mask, 0x00FF);

        // Simulate reverting back to Single Engineer
        console_mode.store(0, Ordering::Release);
        gen.store(3, Ordering::Release);
        ipc.refresh_summary().await.unwrap();
        assert!(!ipc.snapshot.read().await.is_dual_engineer());

        srv.abort();
        let _ = std::fs::remove_file(&sock_path);
    }
}

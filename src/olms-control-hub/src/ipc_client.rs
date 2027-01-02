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
    ReplyErrPayload, SceneChunkKind, SetModePayload, SetParamPayload, StateSummaryPayload,
    CTRL_MAGIC, CTRL_MAX_PAYLOAD, CTRL_VERSION, MAX_BATCH_PARAMS, NUM_AUX, NUM_CHANNELS,
    TOTAL_BUSES, TOTAL_CH_AUX_SENDS,
};
use crate::scenes::SceneDocument;

const RPC_TIMEOUT: Duration = Duration::from_secs(2);

#[derive(Debug, Clone)]
pub struct ConsoleSnapshot {
    pub summary: StateSummaryPayload,
    pub channels: Vec<ChannelStateItem>,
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

        let snap = ConsoleSnapshot {
            summary,
            channels,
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
        let reply = self.rpc(CtrlOpcode::GetStateSummary, &[]).await?;
        let summary: StateSummaryPayload = read_struct(&reply)
            .ok_or_else(|| IpcError::Protocol("short StateSummaryPayload".to_string()))?;
        let mut sguard = self.snapshot.write().await;
        sguard.summary = summary;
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
                        _ => {}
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
            ParamDomain::MonChannel | ParamDomain::MonitorB | ParamDomain::TalkbackB => {}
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

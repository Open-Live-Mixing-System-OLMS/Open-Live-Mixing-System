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

//! Exact ABI mirror of `src/olms-engine/src/control/control_protocol.hpp`.

use std::mem::{offset_of, size_of};
use std::sync::atomic::AtomicU64;

use serde::{Deserialize, Serialize};

pub const CTRL_MAGIC: u32 = 0x534D_4C4F; // "OLMS"
pub const CTRL_VERSION: u16 = 1;
pub const CTRL_MAX_PAYLOAD: usize = 2048;
pub const MAX_BATCH_PARAMS: usize = CTRL_MAX_PAYLOAD / size_of::<SetParamPayload>();

pub const METER_SHM_MAGIC: u32 = 0x4D54_524F; // "ORTM"
pub const METER_SHM_VERSION: u32 = 2;

pub const NUM_CHANNELS: usize = 48;
pub const NUM_AUX: usize = 16;
pub const NUM_GROUPS: usize = 16;
pub const NUM_MATRIX: usize = 8;
pub const TOTAL_BUSES: usize = NUM_AUX + NUM_GROUPS + NUM_MATRIX + 5; // + main, master, media_a, media_b, tb
pub const NUM_VCA: usize = 12;
pub const NUM_MUTE_GROUPS: usize = 12;
pub const TOTAL_CH_AUX_SENDS: usize = NUM_CHANNELS * NUM_AUX;

pub const SCENE_FLAG_CH_MUTE: u8 = 1 << 0;
pub const SCENE_FLAG_CH_SOLO_PFL: u8 = 1 << 1;
pub const SCENE_FLAG_CH_SOLO_AFL: u8 = 1 << 2;
pub const SCENE_FLAG_CH_POLARITY: u8 = 1 << 3;
pub const SCENE_FLAG_CH_VSC: u8 = 1 << 4;
#[allow(dead_code)]
pub const SCENE_FLAG_CH_MON_SPLIT: u8 = 1 << 5;
#[allow(dead_code)]
pub const SCENE_FLAG_CH_MON_MUTE_LINKED: u8 = 1 << 6;
#[allow(dead_code)]
pub const SCENE_FLAG_CH_MON_MUTE: u8 = 1 << 7;

#[allow(dead_code)]
pub const DUAL_FLAG_MONITOR_B_ACTIVE: u32 = 1 << 0;
#[allow(dead_code)]
pub const DUAL_FLAG_TALKBACK_B_ACTIVE: u32 = 1 << 1;
#[allow(dead_code)]
pub const DUAL_FLAG_INTERCOM_FOH_TO_MON: u32 = 1 << 2;
#[allow(dead_code)]
pub const DUAL_FLAG_INTERCOM_MON_TO_FOH: u32 = 1 << 3;

pub const SCENE_FLAG_BUS_ACTIVE: u8 = 1 << 0;
pub const SCENE_FLAG_BUS_MUTE: u8 = 1 << 1;
pub const SCENE_FLAG_BUS_SOLO_PFL: u8 = 1 << 2;
pub const SCENE_FLAG_BUS_SOLO_AFL: u8 = 1 << 3;
#[allow(dead_code)]
pub const SCENE_FLAG_BUS_LIMITER: u8 = 1 << 4;

#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum ParamDomain {
    Channel = 1,
    Aux = 2,
    Group = 3,
    Matrix = 4,
    MainMix = 5,
    Master = 6,
    MediaA = 7,
    MediaB = 8,
    Talkback = 9,
    Monitor = 10,
    Vca = 11,
    MuteGrp = 12,
    Send = 13,
    MonChannel = 14,
    MonitorB = 15,
    TalkbackB = 16,
    Console = 17,
    Fx = 18,
}

impl ParamDomain {
    pub fn from_u8(v: u8) -> Option<Self> {
        match v {
            1 => Some(Self::Channel),
            2 => Some(Self::Aux),
            3 => Some(Self::Group),
            4 => Some(Self::Matrix),
            5 => Some(Self::MainMix),
            6 => Some(Self::Master),
            7 => Some(Self::MediaA),
            8 => Some(Self::MediaB),
            9 => Some(Self::Talkback),
            10 => Some(Self::Monitor),
            11 => Some(Self::Vca),
            12 => Some(Self::MuteGrp),
            13 => Some(Self::Send),
            14 => Some(Self::MonChannel),
            15 => Some(Self::MonitorB),
            16 => Some(Self::TalkbackB),
            17 => Some(Self::Console),
            18 => Some(Self::Fx),
            _ => None,
        }
    }
}

#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum ParamField {
    FaderGain = 1,
    TrimGain = 2,
    Pan = 3,
    Mute = 4,
    SoloPfl = 5,
    SoloAfl = 6,
    Polarity = 7,
    VscPlayback = 8,
    StripOrder = 9,
    Dim = 10,
    Active = 11,
    SendGain = 12,
    PanLaw = 13,
    EqBypass = 14,
    MonSplit = 15,
    MonMuteLinked = 16,
    AuxTapPoint = 17,
    ConsoleMode = 18,
    FxAssignMon = 19,
    IntercomFohToMon = 20,
    IntercomMonToFoh = 21,
    FxAuxSend = 22,
    AuxAssignMon = 23,
    SlaveTapPoint = 24,
    HpfEnabled = 25,
    HpfFreq = 26,
    HpfSlope = 27,
    LpfEnabled = 28,
    LpfFreq = 29,
    LpfSlope = 30,
    GateOpenDb = 31,
    GateCloseDb = 32,
    GateReductionDb = 33,
    GateAttackMs = 34,
    GateHoldMs = 35,
    GateReleaseMs = 36,
    EqBandEnabled = 37,
    EqBandType = 38,
    EqBandFreq = 39,
    EqBandGainDb = 40,
    EqBandQ = 41,
    CompThreshDb = 42,
    CompKneeDb = 43,
    CompRatio = 44,
    CompAttackMs = 45,
    CompReleaseMs = 46,
    CompHoldMs = 47,
    GateScFilterMode = 48,
    GateScFilterFreq = 49,
    GateScFilterQ = 50,
    GateScListen = 51,
    GateScDuck = 52,
    GateScSource = 53,
    GateScTap = 54,
    CompScFilterMode = 55,
    CompScFilterFreq = 56,
    CompScFilterQ = 57,
    CompScListen = 58,
    CompScRangeDb = 59,
    CompScSource = 60,
    CompScTap = 61,
    GlobalBpm = 62,
    FxTempoSync = 63,
    FxSubdivision = 64,
    FxDelayTimeMs = 65,
    FxDelayFeedback = 66,
}

impl ParamField {
    pub fn from_u8(v: u8) -> Option<Self> {
        match v {
            1 => Some(Self::FaderGain),
            2 => Some(Self::TrimGain),
            3 => Some(Self::Pan),
            4 => Some(Self::Mute),
            5 => Some(Self::SoloPfl),
            6 => Some(Self::SoloAfl),
            7 => Some(Self::Polarity),
            8 => Some(Self::VscPlayback),
            9 => Some(Self::StripOrder),
            10 => Some(Self::Dim),
            11 => Some(Self::Active),
            12 => Some(Self::SendGain),
            13 => Some(Self::PanLaw),
            14 => Some(Self::EqBypass),
            15 => Some(Self::MonSplit),
            16 => Some(Self::MonMuteLinked),
            17 => Some(Self::AuxTapPoint),
            18 => Some(Self::ConsoleMode),
            19 => Some(Self::FxAssignMon),
            20 => Some(Self::IntercomFohToMon),
            21 => Some(Self::IntercomMonToFoh),
            22 => Some(Self::FxAuxSend),
            23 => Some(Self::AuxAssignMon),
            24 => Some(Self::SlaveTapPoint),
            25 => Some(Self::HpfEnabled),
            26 => Some(Self::HpfFreq),
            27 => Some(Self::HpfSlope),
            28 => Some(Self::LpfEnabled),
            29 => Some(Self::LpfFreq),
            30 => Some(Self::LpfSlope),
            31 => Some(Self::GateOpenDb),
            32 => Some(Self::GateCloseDb),
            33 => Some(Self::GateReductionDb),
            34 => Some(Self::GateAttackMs),
            35 => Some(Self::GateHoldMs),
            36 => Some(Self::GateReleaseMs),
            37 => Some(Self::EqBandEnabled),
            38 => Some(Self::EqBandType),
            39 => Some(Self::EqBandFreq),
            40 => Some(Self::EqBandGainDb),
            41 => Some(Self::EqBandQ),
            42 => Some(Self::CompThreshDb),
            43 => Some(Self::CompKneeDb),
            44 => Some(Self::CompRatio),
            45 => Some(Self::CompAttackMs),
            46 => Some(Self::CompReleaseMs),
            47 => Some(Self::CompHoldMs),
            48 => Some(Self::GateScFilterMode),
            49 => Some(Self::GateScFilterFreq),
            50 => Some(Self::GateScFilterQ),
            51 => Some(Self::GateScListen),
            52 => Some(Self::GateScDuck),
            53 => Some(Self::GateScSource),
            54 => Some(Self::GateScTap),
            55 => Some(Self::CompScFilterMode),
            56 => Some(Self::CompScFilterFreq),
            57 => Some(Self::CompScFilterQ),
            58 => Some(Self::CompScListen),
            59 => Some(Self::CompScRangeDb),
            60 => Some(Self::CompScSource),
            61 => Some(Self::CompScTap),
            62 => Some(Self::GlobalBpm),
            63 => Some(Self::FxTempoSync),
            64 => Some(Self::FxSubdivision),
            65 => Some(Self::FxDelayTimeMs),
            66 => Some(Self::FxDelayFeedback),
            _ => None,
        }
    }
}

#[inline]
pub const fn make_param_id(dom: ParamDomain, strip_idx: u8, sub_idx: u8, field: ParamField) -> u32 {
    ((dom as u32) << 24) | ((strip_idx as u32) << 16) | ((sub_idx as u32) << 8) | (field as u32)
}

#[inline]
pub fn param_domain(id: u32) -> Option<ParamDomain> {
    ParamDomain::from_u8(((id >> 24) & 0xFF) as u8)
}

#[inline]
pub const fn param_strip(id: u32) -> u8 {
    ((id >> 16) & 0xFF) as u8
}

#[inline]
pub const fn param_sub(id: u32) -> u8 {
    ((id >> 8) & 0xFF) as u8
}

#[inline]
pub fn param_field(id: u32) -> Option<ParamField> {
    ParamField::from_u8((id & 0xFF) as u8)
}

#[repr(u16)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[allow(dead_code)]
pub enum CtrlOpcode {
    Hello = 1,
    SetParam = 2,
    BatchParams = 3,
    CommitScene = 4,
    SetMode = 5,
    AttachInsert = 6,
    DetachInsert = 7,
    GetStateSummary = 8,
    Ping = 9,
    GetSceneChunk = 10,
    RecStart = 11,
    RecStop = 12,
    VscOpen = 13,
    VscPlay = 14,
    VscPause = 15,
    VscClose = 16,
    VscSeek = 17,
    GetMultitrackStatus = 18,
    CloneFohToMon = 19,
    GetInsertLatency = 20,
    ReplyOk = 100,
    ReplyErr = 101,
}

#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[allow(dead_code)]
pub enum SceneChunkKind {
    Channels = 1,
    Buses = 2,
    Global = 3,
    MatrixGains = 4,
    ChAuxSends = 5,
    MonChannels = 6,
    DualDeskAux = 7,
}

#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum EngineMode {
    Show = 0,
    Config = 1,
}

impl EngineMode {
    pub fn from_u32(v: u32) -> Self {
        if v == 1 { Self::Config } else { Self::Show }
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct CtrlHeader {
    pub magic: u32,
    pub version: u16,
    pub opcode: u16,
    pub seq: u32,
    pub payload_len: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct SetParamPayload {
    pub param_id: u32,
    pub value: f32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct CommitScenePayload {
    pub apply_matrix_gains: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct SetModePayload {
    pub mode: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AttachInsertPayload {
    pub insert_id: u16,
    pub index: u16,
    pub format: u8,
    pub sandboxed: u8,
    pub sandbox_mode: u8,
    pub reserved: u8,
    pub plugin_index: u32,
    pub path_or_uri: [u8; 512],
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct DetachInsertPayload {
    pub insert_id: u16,
    pub index: u16,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default, Serialize)]
pub struct StateSummaryPayload {
    pub scene_generation: u64,
    pub xrun_count: u64,
    pub engine_mode: u32,
    pub active_tier_ch: u32,
    pub attached_inserts: u32,
    pub sandbox_fault_mask: u32,
    pub osc_msgs_handled: u32,
    pub ctrl_msgs_handled: u32,
    pub cpu_load_pct: f32,
    pub master_fader_gain: f32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct ReplyErrPayload {
    pub error_code: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct GetSceneChunkReq {
    pub kind: u32,
    pub start_idx: u32,
    pub count: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct GetSceneChunkReplyHeader {
    pub kind: u32,
    pub start_idx: u32,
    pub count: u32,
    pub total: u32,
    pub scene_generation: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct ChannelStateItem {
    pub fader_gain: f32,
    pub trim_gain: f32,
    pub pan: f32,
    pub vca_mask: u16,
    pub mg_mask: u16,
    pub order: u8,
    pub flags: u8,
    pub aux_tap: u8,
    pub mon_flags: u8,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct BusStateItem {
    pub fader_gain: f32,
    pub trim_gain: f32,
    pub pan: f32,
    pub vca_mask: u16,
    pub mg_mask: u16,
    pub flags: u8,
    pub reserved: [u8; 3],
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct GlobalSceneState {
    pub monitor_level_gain: f32,
    pub monitor_dim: u8,
    pub monitor_mute: u8,
    pub global_pan_law: u8,
    pub console_mode: u8,
    pub active_mute_groups: u16,
    pub fx_mon_mask: u16,
    pub ch_stereo_link: u32,
    pub aux_stereo_link: u32,
    pub ramp_samples: u32,
    pub matrix_send_count: u32,
    pub vca_gain: [f32; 12],
    pub vca_mute: [u8; 12],
    pub dual_desk_flags: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
#[allow(dead_code)]
pub struct CloneFohToMonPayload {
    pub channel: u32,
    pub clone_all: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
#[allow(dead_code)]
pub struct InsertLatencyReq {
    pub insert_id: u16,
    pub index: u16,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
#[allow(dead_code)]
pub struct InsertLatencyReply {
    pub latency_samples: u32,
    pub latency_ms: f32,
    pub aux_unprotected: u8,
    pub allows_nonzero: u8,
    pub reserved: u16,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
#[allow(dead_code)]
pub struct MonChannelStateItem {
    pub fader_gain: f32,
    pub trim_gain: f32,
    pub order: u8,
    pub flags: u8,
    pub aux_tap: u8,
    pub reserved0: u8,
    pub reserved1: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
#[allow(dead_code)]
pub struct DualDeskAuxState {
    pub talkback_b_fader_gain: f32,
    pub talkback_b_trim_gain: f32,
    pub monitor_b_level_gain: f32,
    pub console_mode: u8,
    pub fx_mon_mask: u8,
    pub monitor_b_dim: u8,
    pub monitor_b_mute: u8,
    pub talkback_b_mute: u8,
    pub dual_desk_flags: u8,
    pub aux_mon_mask: u16,
    pub reserved1: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct ShmMeterPayload {
    pub block_counter: u64,
    pub scene_generation: u64,
    pub xrun_count: u64,
    pub sample_rate: u32,
    pub active_tier_ch: u32,
    pub engine_mode: u32,
    pub sandbox_fault_mask: u32,
    pub cpu_load_pct: f32,
    pub ch_peak: [f32; 48],
    pub ch_gate_gr: [f32; 48],
    pub ch_comp_gr: [f32; 48],
    pub aux_peak: [f32; 16],
    pub grp_peak: [f32; 16],
    pub mtx_peak: [f32; 8],
    pub media_a_peak: [f32; 2],
    pub media_b_peak: [f32; 2],
    pub talkback_peak: f32,
    pub main_l_peak: f32,
    pub main_r_peak: f32,
    pub master_l_peak: f32,
    pub master_r_peak: f32,
    pub master_lim_gr: f32,
    pub monitor_l_peak: f32,
    pub monitor_r_peak: f32,
    // Additive v2 RT telemetry for Core 0 Flight Recorder.
    pub cb_max_us_window: f32,
    pub cb_spike_count: u64,
    pub sandbox_fault_count: u64,
    pub sandbox_restart_count: u64,
}

impl Default for ShmMeterPayload {
    fn default() -> Self {
        Self {
            block_counter: 0,
            scene_generation: 0,
            xrun_count: 0,
            sample_rate: 48000,
            active_tier_ch: 48,
            engine_mode: 0,
            sandbox_fault_mask: 0,
            cpu_load_pct: 0.0,
            ch_peak: [0.0; 48],
            ch_gate_gr: [0.0; 48],
            ch_comp_gr: [0.0; 48],
            aux_peak: [0.0; 16],
            grp_peak: [0.0; 16],
            mtx_peak: [0.0; 8],
            media_a_peak: [0.0; 2],
            media_b_peak: [0.0; 2],
            talkback_peak: 0.0,
            main_l_peak: 0.0,
            main_r_peak: 0.0,
            master_l_peak: 0.0,
            master_r_peak: 0.0,
            master_lim_gr: 0.0,
            monitor_l_peak: 0.0,
            monitor_r_peak: 0.0,
            cb_max_us_window: 0.0,
            cb_spike_count: 0,
            sandbox_fault_count: 0,
            sandbox_restart_count: 0,
        }
    }
}

#[repr(C, align(64))]
pub struct ShmMeterBlock {
    pub magic: u32,
    pub version: u32,
    pub _pad0: [u8; 56],
    pub seq: AtomicU64,
    pub _pad1: [u8; 56],
    pub payload: ShmMeterPayload,
}

// Compile-time ABI assertions locked to C++ static_asserts.
const _: () = assert!(size_of::<CtrlHeader>() == 16);
const _: () = assert!(size_of::<SetParamPayload>() == 8);
const _: () = assert!(size_of::<CommitScenePayload>() == 4);
const _: () = assert!(size_of::<SetModePayload>() == 4);
const _: () = assert!(size_of::<AttachInsertPayload>() == 524);
const _: () = assert!(size_of::<DetachInsertPayload>() == 4);
const _: () = assert!(size_of::<StateSummaryPayload>() == 48);
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct PathPayload {
    pub flags: u32,
    pub path: [u8; 512],
}

impl PathPayload {
    pub fn new(path: &str, flags: u32) -> Self {
        let mut buf = [0u8; 512];
        let bytes = path.as_bytes();
        let n = bytes.len().min(511);
        buf[..n].copy_from_slice(&bytes[..n]);
        Self { flags, path: buf }
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct SeekPayload {
    pub frame: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default, Serialize)]
pub struct MultitrackStatusPayload {
    pub rec_frames: u64,
    pub rec_dropped: u64,
    pub vsc_pos_frame: u64,
    pub vsc_total_frames: u64,
    pub vsc_underruns: u64,
    pub vsc_ch_mask: u64,
    pub sample_rate: u32,
    pub recording: u8,
    pub vsc_open: u8,
    pub vsc_playing: u8,
    pub vsc_eof: u8,
}

const _: () = assert!(size_of::<ReplyErrPayload>() == 4);
const _: () = assert!(size_of::<PathPayload>() == 516);
const _: () = assert!(size_of::<SeekPayload>() == 8);
const _: () = assert!(size_of::<MultitrackStatusPayload>() == 56);
const _: () = assert!(size_of::<GetSceneChunkReq>() == 12);
const _: () = assert!(size_of::<GetSceneChunkReplyHeader>() == 24);
const _: () = assert!(size_of::<ChannelStateItem>() == 20);
const _: () = assert!(size_of::<BusStateItem>() == 20);
const _: () = assert!(size_of::<GlobalSceneState>() == 92);
const _: () = assert!(size_of::<CloneFohToMonPayload>() == 8);
const _: () = assert!(size_of::<InsertLatencyReq>() == 4);
const _: () = assert!(size_of::<InsertLatencyReply>() == 12);
const _: () = assert!(size_of::<MonChannelStateItem>() == 16);
const _: () = assert!(size_of::<DualDeskAuxState>() == 24);
const _: () = assert!(size_of::<ShmMeterPayload>() == 856);
const _: () = assert!(size_of::<ShmMeterBlock>() == 1024);
const _: () = assert!(offset_of!(ShmMeterBlock, seq) == 64);
const _: () = assert!(offset_of!(ShmMeterBlock, payload) == 128);

/// Serializes a `Copy` `#[repr(C)]` struct into little-endian raw bytes.
pub fn as_bytes<T: Copy>(val: &T) -> &[u8] {
    let ptr = (val as *const T) as *const u8;
    unsafe { std::slice::from_raw_parts(ptr, size_of::<T>()) }
}

/// Decodes a `Copy` `#[repr(C)]` struct safely via `read_unaligned`.
pub fn read_struct<T: Copy>(bytes: &[u8]) -> Option<T> {
    if bytes.len() < size_of::<T>() {
        return None;
    }
    let val = unsafe { std::ptr::read_unaligned(bytes.as_ptr() as *const T) };
    Some(val)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn param_id_roundtrip() {
        let id = make_param_id(ParamDomain::Send, 12, 7, ParamField::SendGain);
        assert_eq!(param_domain(id), Some(ParamDomain::Send));
        assert_eq!(param_strip(id), 12);
        assert_eq!(param_sub(id), 7);
        assert_eq!(param_field(id), Some(ParamField::SendGain));
    }

    #[test]
    fn header_and_shm_abi_sizes() {
        assert_eq!(size_of::<CtrlHeader>(), 16);
        assert_eq!(size_of::<ShmMeterBlock>(), 1024);
        assert_eq!(offset_of!(ShmMeterBlock, seq), 64);
        assert_eq!(offset_of!(ShmMeterBlock, payload), 128);
        assert!(MAX_BATCH_PARAMS <= 256);
    }

    #[test]
    fn struct_wire_roundtrip() {
        let h = CtrlHeader {
            magic: CTRL_MAGIC,
            version: CTRL_VERSION,
            opcode: CtrlOpcode::SetParam as u16,
            seq: 42,
            payload_len: 8,
        };
        let b = as_bytes(&h).to_vec();
        let h2: CtrlHeader = read_struct(&b).unwrap();
        assert_eq!(h2.magic, CTRL_MAGIC);
        assert_eq!(h2.seq, 42);
        assert_eq!(h2.opcode, CtrlOpcode::SetParam as u16);
    }
}

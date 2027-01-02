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

#ifndef OLMS_ENGINE_CONTROL_PROTOCOL_HPP
#define OLMS_ENGINE_CONTROL_PROTOCOL_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace olms::control {

static constexpr uint32_t kCtrlMagic = 0x534D4C4Fu; // "OLMS"
static constexpr uint16_t kCtrlVersion = 1;
static constexpr uint32_t kCtrlMaxPayload = 2048;

static constexpr uint32_t kMeterShmMagic = 0x4D54524Fu; // "ORTM"
static constexpr uint32_t kMeterShmVersion = 2;

// Bit-packed uint32_t ParamId:
//   [31..24] ParamDomain
//   [23..16] strip_idx (0..47)
//   [15..8]  sub_idx   (send/insert/plugin param)
//   [7..0]   ParamField
enum class ParamDomain : uint8_t {
    Channel  = 1,
    Aux      = 2,
    Group    = 3,
    Matrix   = 4,
    MainMix  = 5,
    Master   = 6,
    MediaA   = 7,
    MediaB   = 8,
    Talkback = 9,
    Monitor  = 10,
    Vca      = 11,
    MuteGrp    = 12,
    Send       = 13,
    // Additive ADR-014 FOH/MON Split & Dual-Desk domains
    MonChannel = 14,
    MonitorB   = 15,
    TalkbackB  = 16,
    Console    = 17,
    // Additive Block 3 FX Tempo Sync domain
    Fx         = 18,
};

enum class ParamField : uint8_t {
    FaderGain        = 1,
    TrimGain         = 2,
    Pan              = 3,
    Mute             = 4,
    SoloPfl          = 5,
    SoloAfl          = 6,
    Polarity         = 7,
    VscPlayback      = 8,
    StripOrder       = 9,
    Dim              = 10,
    Active           = 11,
    SendGain         = 12,
    PanLaw           = 13,
    EqBypass         = 14,
    // Additive ADR-014 fields
    MonSplit         = 15,
    MonMuteLinked    = 16,
    AuxTapPoint      = 17,
    ConsoleMode      = 18,
    FxAssignMon      = 19,
    IntercomFohToMon = 20,
    IntercomMonToFoh = 21,
    FxAuxSend        = 22,
    AuxAssignMon     = 23,
    // Additive Slave Pre-DSP tap & mirrorable strip DSP fields
    SlaveTapPoint    = 24,
    HpfEnabled       = 25,
    HpfFreq          = 26,
    HpfSlope         = 27,
    LpfEnabled       = 28,
    LpfFreq          = 29,
    LpfSlope         = 30,
    GateOpenDb       = 31,
    GateCloseDb      = 32,
    GateReductionDb  = 33,
    GateAttackMs     = 34,
    GateHoldMs       = 35,
    GateReleaseMs    = 36,
    EqBandEnabled    = 37,
    EqBandType       = 38,
    EqBandFreq       = 39,
    EqBandGainDb     = 40,
    EqBandQ          = 41,
    CompThreshDb     = 42,
    CompKneeDb       = 43,
    CompRatio        = 44,
    CompAttackMs     = 45,
    CompReleaseMs    = 46,
    CompHoldMs       = 47,
    // Additive Block 3 Dynamics Sidechain & External Tempo Sync fields
    GateScFilterMode = 48,
    GateScFilterFreq = 49,
    GateScFilterQ    = 50,
    GateScListen     = 51,
    GateScDuck       = 52,
    GateScSource     = 53,
    GateScTap        = 54,
    CompScFilterMode = 55,
    CompScFilterFreq = 56,
    CompScFilterQ    = 57,
    CompScListen     = 58,
    CompScRangeDb    = 59,
    CompScSource     = 60,
    CompScTap        = 61,
    GlobalBpm        = 62,
    FxTempoSync      = 63,
    FxSubdivision    = 64,
    FxDelayTimeMs    = 65,
    FxDelayFeedback  = 66,
};

inline constexpr uint32_t make_param_id(ParamDomain dom,
                                        uint8_t strip_idx,
                                        uint8_t sub_idx,
                                        ParamField field) noexcept {
    return (static_cast<uint32_t>(dom) << 24) |
           (static_cast<uint32_t>(strip_idx) << 16) |
           (static_cast<uint32_t>(sub_idx) << 8) |
           static_cast<uint32_t>(field);
}

inline constexpr ParamDomain param_domain(uint32_t id) noexcept {
    return static_cast<ParamDomain>((id >> 24) & 0xFFu);
}
inline constexpr uint8_t param_strip(uint32_t id) noexcept {
    return static_cast<uint8_t>((id >> 16) & 0xFFu);
}
inline constexpr uint8_t param_sub(uint32_t id) noexcept {
    return static_cast<uint8_t>((id >> 8) & 0xFFu);
}
inline constexpr ParamField param_field(uint32_t id) noexcept {
    return static_cast<ParamField>(id & 0xFFu);
}

enum class CtrlOpcode : uint16_t {
    Hello           = 1,
    SetParam        = 2,
    BatchParams     = 3,
    CommitScene     = 4,
    SetMode         = 5,
    AttachInsert    = 6,
    DetachInsert    = 7,
    GetStateSummary = 8,
    Ping            = 9,
    GetSceneChunk       = 10,
    RecStart            = 11,
    RecStop             = 12,
    VscOpen             = 13,
    VscPlay             = 14,
    VscPause            = 15,
    VscClose            = 16,
    VscSeek             = 17,
    GetMultitrackStatus = 18,
    // Additive ADR-014 opcodes
    CloneFohToMon       = 19,
    GetInsertLatency    = 20,
    ReplyOk             = 100,
    ReplyErr        = 101,
};

struct CtrlHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t opcode;
    uint32_t seq;
    uint32_t payload_len;
};

struct SetParamPayload {
    uint32_t param_id;
    float value;
};

struct CommitScenePayload {
    uint32_t apply_matrix_gains;
};

struct SetModePayload {
    uint32_t mode; // 0=SHOW, 1=CONFIG
};

struct AttachInsertPayload {
    uint16_t insert_id;    // InsertPointId wire ID (0x0101..0x0B02)
    uint16_t index;        // channel/bus index
    uint8_t format;        // 1=CLAP, 2=LV2
    uint8_t sandboxed;     // 0=in-process, 1=sandbox
    uint8_t sandbox_mode;  // 0=ZeroBlockSync, 1=OneBlockDoubleBuf
    uint8_t reserved;
    uint32_t plugin_index; // CLAP factory index
    char path_or_uri[512];
};

struct DetachInsertPayload {
    uint16_t insert_id;
    uint16_t index;
};

struct StateSummaryPayload {
    uint64_t scene_generation;
    uint64_t xrun_count;
    uint32_t engine_mode;
    uint32_t active_tier_ch;
    uint32_t attached_inserts;
    uint32_t sandbox_fault_mask;
    uint32_t osc_msgs_handled;
    uint32_t ctrl_msgs_handled;
    float cpu_load_pct;
    float master_fader_gain;
};

struct ReplyErrPayload {
    uint32_t error_code; // olms::control::ErrorCode
};

struct PathPayload {
    uint32_t flags; // bit0: auto_heal (VscOpen)
    char path[512];
};

struct SeekPayload {
    uint64_t frame;
};

struct MultitrackStatusPayload {
    uint64_t rec_frames;
    uint64_t rec_dropped;
    uint64_t vsc_pos_frame;
    uint64_t vsc_total_frames;
    uint64_t vsc_underruns;
    uint64_t vsc_ch_mask; // bit c = Ch c+1 in PLAYBACK mode
    uint32_t sample_rate;
    uint8_t recording;
    uint8_t vsc_open;
    uint8_t vsc_playing;
    uint8_t vsc_eof;
};

// Paginated read-only scene snapshot (Phase B hydration, fits inside kCtrlMaxPayload=2048).
enum class SceneChunkKind : uint32_t {
    Channels    = 1, // 48 ChannelStateItem (20 B each)
    Buses       = 2, // 45 BusStateItem: 16 aux, 16 grp, 8 mtx, main, master, media_a, media_b, tb
    Global      = 3, // 1 GlobalSceneState (92 B)
    MatrixGains = 4, // float matrix_gains[0..matrix_send_count] (raw CSR table)
    ChAuxSends  = 5, // float ch_aux[ch * 16 + aux] (768 canonical ch->aux sends)
    MonChannels = 6, // 48 MonChannelStateItem (16 B each)
    DualDeskAux = 7, // 1 DualDeskAuxState (24 B)
};

static constexpr uint32_t kSceneFlagChMute          = 1u << 0;
static constexpr uint32_t kSceneFlagChSoloPfl       = 1u << 1;
static constexpr uint32_t kSceneFlagChSoloAfl       = 1u << 2;
static constexpr uint32_t kSceneFlagChPolarity      = 1u << 3;
static constexpr uint32_t kSceneFlagChVsc           = 1u << 4;
static constexpr uint32_t kSceneFlagChMonSplit      = 1u << 5;
static constexpr uint32_t kSceneFlagChMonMuteLinked = 1u << 6;
static constexpr uint32_t kSceneFlagChMonMute       = 1u << 7;

static constexpr uint32_t kDualFlagMonitorBActive   = 1u << 0;
static constexpr uint32_t kDualFlagTalkbackBActive  = 1u << 1;
static constexpr uint32_t kDualFlagIntercomFohToMon = 1u << 2;
static constexpr uint32_t kDualFlagIntercomMonToFoh = 1u << 3;

static constexpr uint32_t kSceneFlagBusActive  = 1u << 0;
static constexpr uint32_t kSceneFlagBusMute    = 1u << 1;
static constexpr uint32_t kSceneFlagBusSoloPfl = 1u << 2;
static constexpr uint32_t kSceneFlagBusSoloAfl = 1u << 3;
static constexpr uint32_t kSceneFlagBusLimiter = 1u << 4;

struct GetSceneChunkReq {
    uint32_t kind;
    uint32_t start_idx;
    uint32_t count;
};

struct GetSceneChunkReplyHeader {
    uint32_t kind;
    uint32_t start_idx;
    uint32_t count;
    uint32_t total;
    uint64_t scene_generation;
};

struct ChannelStateItem {
    float fader_gain;
    float trim_gain;
    float pan;
    uint16_t vca_mask;
    uint16_t mg_mask;
    uint8_t order;
    uint8_t flags;
    uint8_t aux_tap;
    uint8_t mon_flags;
};

struct BusStateItem {
    float fader_gain;
    float trim_gain;
    float pan;
    uint16_t vca_mask;
    uint16_t mg_mask;
    uint8_t flags;
    uint8_t reserved[3];
};

struct GlobalSceneState {
    float monitor_level_gain;
    uint8_t monitor_dim;
    uint8_t monitor_mute;
    uint8_t global_pan_law;
    uint8_t console_mode; // ADR-014: 0=SingleEngineer, 1=DualEngineer
    uint16_t active_mute_groups;
    uint16_t fx_mon_mask; // ADR-014: bit f = FX slot f assigned to MON
    uint32_t ch_stereo_link;
    uint32_t aux_stereo_link;
    uint32_t ramp_samples;
    uint32_t matrix_send_count;
    float vca_gain[12];
    uint8_t vca_mute[12];
    uint32_t dual_desk_flags; // kDualFlag*
};

// Additive ADR-014 payloads & snapshot structs
struct CloneFohToMonPayload {
    uint32_t channel; // 0..47 when clone_all == 0
    uint32_t clone_all;
};

struct InsertLatencyReq {
    uint16_t insert_id;
    uint16_t index;
};

struct InsertLatencyReply {
    uint32_t latency_samples;
    float latency_ms;
    uint8_t aux_unprotected;
    uint8_t allows_nonzero;
    uint16_t reserved;
};

struct MonChannelStateItem {
    float fader_gain;
    float trim_gain;
    uint8_t order;
    uint8_t flags; // bit0=polarity, bit1=mute, bit2=solo_pfl, bit3=split_enabled, bit4=mute_linked
    uint8_t aux_tap;
    uint8_t reserved0;
    uint32_t reserved1;
};

struct DualDeskAuxState {
    float talkback_b_fader_gain;
    float talkback_b_trim_gain;
    float monitor_b_level_gain;
    uint8_t console_mode;
    uint8_t fx_mon_mask;
    uint8_t monitor_b_dim;
    uint8_t monitor_b_mute;
    uint8_t talkback_b_mute;
    uint8_t dual_desk_flags;
    uint16_t aux_mon_mask; // bit a = Aux a assigned to MON (0=FOH)
    uint32_t reserved1;
};

// Fixed-size POD mirror of MeterSnapshot for POSIX SHM SeqLock readers (Phase B).
struct ShmMeterPayload {
    uint64_t block_counter;
    uint64_t scene_generation;
    uint64_t xrun_count;
    uint32_t sample_rate;
    uint32_t active_tier_ch;
    uint32_t engine_mode;
    uint32_t sandbox_fault_mask;
    float cpu_load_pct;
    float ch_peak[48];
    float ch_gate_gr[48];
    float ch_comp_gr[48];
    float aux_peak[16];
    float grp_peak[16];
    float mtx_peak[8];
    float media_a_peak[2];
    float media_b_peak[2];
    float talkback_peak;
    float main_l_peak;
    float main_r_peak;
    float master_l_peak;
    float master_r_peak;
    float master_lim_gr;
    float monitor_l_peak;
    float monitor_r_peak;
    // Additive v2 RT telemetry for Core 0 Flight Recorder (zero-padding 8B aligned).
    float cb_max_us_window;
    uint64_t cb_spike_count;
    uint64_t sandbox_fault_count;
    uint64_t sandbox_restart_count;
};

struct ShmMeterBlock {
    uint32_t magic;
    uint32_t version;
    alignas(64) std::atomic<uint64_t> seq; // even=stable, odd=writer active
    alignas(64) ShmMeterPayload payload;
};

// Compile-time ABI locks shared with Phase B Rust olms-control-hub.
static_assert(sizeof(CtrlHeader) == 16, "CtrlHeader ABI mismatch");
static_assert(sizeof(SetParamPayload) == 8, "SetParamPayload ABI mismatch");
static_assert(sizeof(CommitScenePayload) == 4, "CommitScenePayload ABI mismatch");
static_assert(sizeof(SetModePayload) == 4, "SetModePayload ABI mismatch");
static_assert(sizeof(AttachInsertPayload) == 524, "AttachInsertPayload ABI mismatch");
static_assert(sizeof(DetachInsertPayload) == 4, "DetachInsertPayload ABI mismatch");
static_assert(sizeof(StateSummaryPayload) == 48, "StateSummaryPayload ABI mismatch");
static_assert(sizeof(ReplyErrPayload) == 4, "ReplyErrPayload ABI mismatch");
static_assert(sizeof(PathPayload) == 516, "PathPayload ABI mismatch");
static_assert(sizeof(SeekPayload) == 8, "SeekPayload ABI mismatch");
static_assert(sizeof(MultitrackStatusPayload) == 56, "MultitrackStatusPayload ABI mismatch");
static_assert(sizeof(GetSceneChunkReq) == 12, "GetSceneChunkReq ABI mismatch");
static_assert(sizeof(GetSceneChunkReplyHeader) == 24, "GetSceneChunkReplyHeader ABI mismatch");
static_assert(sizeof(ChannelStateItem) == 20, "ChannelStateItem ABI mismatch");
static_assert(sizeof(BusStateItem) == 20, "BusStateItem ABI mismatch");
static_assert(sizeof(GlobalSceneState) == 92, "GlobalSceneState ABI mismatch");
static_assert(sizeof(CloneFohToMonPayload) == 8, "CloneFohToMonPayload ABI mismatch");
static_assert(sizeof(InsertLatencyReq) == 4, "InsertLatencyReq ABI mismatch");
static_assert(sizeof(InsertLatencyReply) == 12, "InsertLatencyReply ABI mismatch");
static_assert(sizeof(MonChannelStateItem) == 16, "MonChannelStateItem ABI mismatch");
static_assert(sizeof(DualDeskAuxState) == 24, "DualDeskAuxState ABI mismatch");
static_assert(sizeof(ShmMeterPayload) == 856, "ShmMeterPayload ABI mismatch");

static_assert(sizeof(ShmMeterBlock) == 1024, "ShmMeterBlock ABI mismatch");
static_assert(offsetof(ShmMeterBlock, seq) == 64, "ShmMeterBlock::seq offset mismatch");
static_assert(offsetof(ShmMeterBlock, payload) == 128, "ShmMeterBlock::payload offset mismatch");

} // namespace olms::control

#endif // OLMS_ENGINE_CONTROL_PROTOCOL_HPP

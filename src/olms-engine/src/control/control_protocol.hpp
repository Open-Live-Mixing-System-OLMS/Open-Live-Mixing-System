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
#include <cstdint>

namespace olms::control {

static constexpr uint32_t kCtrlMagic = 0x534D4C4Fu; // "OLMS"
static constexpr uint16_t kCtrlVersion = 1;
static constexpr uint32_t kCtrlMaxPayload = 2048;

static constexpr uint32_t kMeterShmMagic = 0x4D54524Fu; // "ORTM"
static constexpr uint32_t kMeterShmVersion = 1;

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
    MuteGrp  = 12,
    Send     = 13,
};

enum class ParamField : uint8_t {
    FaderGain    = 1,
    TrimGain     = 2,
    Pan          = 3,
    Mute         = 4,
    SoloPfl      = 5,
    SoloAfl      = 6,
    Polarity     = 7,
    VscPlayback  = 8,
    StripOrder   = 9,
    Dim          = 10,
    Active       = 11,
    SendGain     = 12,
    PanLaw       = 13,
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
    ReplyOk         = 100,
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
};

struct ShmMeterBlock {
    uint32_t magic;
    uint32_t version;
    alignas(64) std::atomic<uint64_t> seq; // even=stable, odd=writer active
    alignas(64) ShmMeterPayload payload;
};

} // namespace olms::control

#endif // OLMS_ENGINE_CONTROL_PROTOCOL_HPP

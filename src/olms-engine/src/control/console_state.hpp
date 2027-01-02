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

#ifndef OLMS_ENGINE_CONSOLE_STATE_HPP
#define OLMS_ENGINE_CONSOLE_STATE_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace olms::control {

static constexpr uint32_t kNumChannels = 48;
static constexpr uint32_t kNumAux = 16;
static constexpr uint32_t kNumGroups = 16;
static constexpr uint32_t kNumFx = 8;
static constexpr uint32_t kNumMatrix = 8;
static constexpr uint32_t kNumVca = 12;
static constexpr uint32_t kNumMuteGroups = 12;
static constexpr uint32_t kMaxMatrixSends = 2800;
static constexpr uint32_t kMinSceneRampSamples = 240; // 5 ms @ 48 kHz
static constexpr uint32_t kMaxSceneRampSamples = 480; // 10 ms @ 48 kHz
static constexpr uint32_t kDefaultSceneRampSamples = 320; // ~6.67 ms @ 48 kHz

enum class EngineMode : uint8_t {
    SHOW = 0,
    CONFIG = 1,
};

enum class ErrorCode : uint8_t {
    Ok = 0,
    LockedInShowMode = 1,
    InvalidArgument = 2,
    NotInitialized = 3,
    IoError = 4,
    LatencyNotAllowed = 5,
};

enum class StripOrder : uint8_t {
    GEC = 0,
    GCE = 1,
    EGC = 2,
    ECG = 3,
    CGE = 4,
    CEG = 5,
};

enum class PanLaw : uint8_t {
    Neg3_0dB = 0,
    Neg4_5dB = 1, // default analog-style compromise
    Neg6_0dB = 2,
};

// ADR-014 strictly two console operational modes (no redundant 3rd mode).
enum class ConsoleMode : uint8_t {
    SingleEngineer = 0,
    DualEngineer   = 1,
};

// Per-channel Aux send tap point (ADR-014 latency guardrail).
enum class AuxTapPoint : uint8_t {
    PostInsert = 0,
    PreInsert  = 1,
    MonBranch  = 2,
};

// Block 3 Dynamics Sidechain & External Tempo Sync POD definitions.
enum class ScFilterMode : uint8_t {
    Off = 0,
    Hpf = 1,
    Lpf = 2,
    Bpf = 3,
};

enum class ScTapMode : uint8_t {
    PreDsp  = 0,
    PostDsp = 1,
};

enum class FxSubdivision : uint8_t {
    Quarter        = 0, // 1/4
    DottedEighth   = 1, // 1/8d
    Eighth         = 2, // 1/8
    Sixteenth      = 3, // 1/16
    QuarterTriplet = 4, // 1/4t
};

static constexpr uint8_t kScSrcInternal = 0;
static constexpr uint8_t kScSrcChBase   = 1;   // 1..48
static constexpr uint8_t kScSrcGrpBase  = 64;  // 64..79
static constexpr uint8_t kScSrcAuxBase  = 80;  // 80..95
static constexpr uint8_t kScSrcFxBase   = 96;  // 96..103
static constexpr uint8_t kScSrcMediaA   = 112;
static constexpr uint8_t kScSrcMediaB   = 113;

inline constexpr bool is_valid_sc_source(uint8_t src) noexcept {
    return src == kScSrcInternal ||
           (src >= kScSrcChBase && src < kScSrcChBase + kNumChannels) ||
           (src >= kScSrcGrpBase && src < kScSrcGrpBase + kNumGroups) ||
           (src >= kScSrcAuxBase && src < kScSrcAuxBase + kNumAux) ||
           (src >= kScSrcFxBase && src < kScSrcFxBase + kNumFx) ||
           src == kScSrcMediaA ||
           src == kScSrcMediaB;
}

inline constexpr float fx_subdiv_multiplier(FxSubdivision subdiv) noexcept {
    switch (subdiv) {
        case FxSubdivision::Quarter:        return 1.0f;
        case FxSubdivision::DottedEighth:   return 0.75f;
        case FxSubdivision::Eighth:         return 0.5f;
        case FxSubdivision::Sixteenth:      return 0.25f;
        case FxSubdivision::QuarterTriplet: return 2.0f / 3.0f;
    }
    return 1.0f;
}

struct GateSidechainConfig {
    ScFilterMode filter_mode{ScFilterMode::Off};
    float freq_hz{1000.0f};
    float q{0.707f};
    bool listen{false};
    bool duck{false};
    uint8_t source{kScSrcInternal};
    ScTapMode tap{ScTapMode::PreDsp};

    bool operator==(const GateSidechainConfig& o) const noexcept = default;
};

struct CompSidechainConfig {
    ScFilterMode filter_mode{ScFilterMode::Off};
    float freq_hz{1000.0f};
    float q{0.707f};
    bool listen{false};
    float range_db{-60.0f}; // <= -59.5 means unlimited
    uint8_t source{kScSrcInternal};
    ScTapMode tap{ScTapMode::PreDsp};

    bool operator==(const CompSidechainConfig& o) const noexcept = default;
};

struct FxTempoConfig {
    bool tempo_sync{false};
    FxSubdivision subdiv{FxSubdivision::Quarter};
    float delay_ms{250.0f};
    float feedback{0.35f};

    bool operator==(const FxTempoConfig& o) const noexcept = default;
};

// Slave stagebox upstream tap selection (jack-routing.md §4, ADR-015).
// Both points remain strictly upstream of Trim / HPF / LPF / Gate / EQ / Comp.
enum class SlaveTapPoint : uint8_t {
    PreDsp           = 0, // raw post-ADC before INS-CH-01
    PostInstrumentFx = 1, // post INS-CH-01 (e.g. local amp-sim defining source tone)
};

struct EqBandConfig {
    uint8_t mode{5};      // SvfMode::Bell (0=Bypass..7=Allpass)
    uint8_t slope{1};
    bool enabled{true};
    float freq{1000.0f};
    float gain_db{0.0f};
    float q{1.0f};

    bool operator==(const EqBandConfig& o) const noexcept = default;
};

struct GateConfig {
    float open_db{-42.0f};
    float close_db{-48.0f};
    float reduction_db{-24.0f};
    float attack_ms{1.5f};
    float hold_ms{25.0f};
    float release_ms{120.0f};

    bool operator==(const GateConfig& o) const noexcept = default;
};

struct CompConfig {
    float thresh_db{-18.0f};
    float knee_db{6.0f};
    float ratio{3.0f};
    float attack_ms{5.0f};
    float release_ms{80.0f};
    float hold_ms{0.0f};

    bool operator==(const CompConfig& o) const noexcept = default;
};

struct StripDspConfig {
    GateConfig gate{};
    CompConfig comp{};
    EqBandConfig eq[8]{};

    bool operator==(const StripDspConfig& o) const noexcept = default;
};

struct HpfLpfConfig {
    float hpf_freq{80.0f};
    uint8_t hpf_slope{2}; // 1=12 dB/oct, 2=24 dB/oct
    bool hpf_enabled{true};
    float lpf_freq{18000.0f};
    uint8_t lpf_slope{1}; // 1=12 dB/oct, 2=24 dB/oct
    bool lpf_enabled{false};

    bool operator==(const HpfLpfConfig& o) const noexcept = default;
};

// Dormant MON shadow strip configuration (feeds Aux 1..16 only, never Main/Master).
struct MonChannelConfig {
    float trim_gain{1.0f};
    float fader_gain{1.0f}; // Used in DualEngineer mode only (pre-Aux trim)
    StripOrder order{StripOrder::GEC};
    HpfLpfConfig hpf_lpf{};
    StripDspConfig dsp{};
    GateSidechainConfig gate_sc{};
    CompSidechainConfig comp_sc{};
    bool polarity_invert{false};
    bool mute{false};
    bool solo_pfl{false};
};

struct ChannelConfig {
    float trim_gain{1.0f};
    float fader_gain{1.0f};
    float pan{0.0f};             // [-1.0, +1.0]
    uint16_t vca_mask{0};        // 12-bit mask (VCA 0..11)
    uint16_t mg_mask{0};         // 12-bit mask (Mute Group 0..11)
    StripOrder order{StripOrder::GEC};
    HpfLpfConfig hpf_lpf{};
    bool polarity_invert{false};
    bool mute{false};
    bool solo_pfl{false};
    bool solo_afl{false};
    bool vsc_playback{false};    // false=LIVE, true=PLAYBACK (Virtual Soundcheck)

    // Dormant ADR-014 FOH/MON Split fields (0% CPU when mon_split_enabled == false)
    bool mon_split_enabled{false};
    bool mon_mute_linked{true};  // SingleEngineer safety: channel mute mutes FOH+MON
    AuxTapPoint aux_tap{AuxTapPoint::PostInsert};
    SlaveTapPoint slave_tap{SlaveTapPoint::PreDsp};
    StripDspConfig dsp{};
    GateSidechainConfig gate_sc{};
    CompSidechainConfig comp_sc{};
    MonChannelConfig mon{};
};

struct BusConfig {
    float trim_gain{1.0f};
    float fader_gain{1.0f};
    float pan{0.0f};
    uint16_t vca_mask{0};
    uint16_t mg_mask{0};
    bool active{false};
    bool mute{false};
    bool solo_pfl{false};
    bool solo_afl{false};
    bool limiter_enabled{false};
};

struct MonitorConfig {
    float level_gain{1.0f};
    bool dim{false};
    bool mute{false};
};

struct VcaConfig {
    float gain{1.0f};
    bool mute{false};
};

// Fixed-size POD ConsoleScene (zero heap allocations, safe for lock-free triple buffering).
struct ConsoleScene {
    ChannelConfig ch[kNumChannels]{};
    BusConfig aux[kNumAux]{};
    BusConfig grp[kNumGroups]{};
    BusConfig mtx[kNumMatrix]{};
    BusConfig main_mix{};
    BusConfig master{};
    BusConfig media_a{};
    BusConfig media_b{};
    BusConfig talkback{};
    MonitorConfig monitor{};
    VcaConfig vca[kNumVca]{};

    // Dormant ADR-014 Dual-Engineer rails (inactive by default, 0% CPU)
    ConsoleMode console_mode{ConsoleMode::SingleEngineer};
    uint8_t fx_mon_mask{0};        // bit f = FX slot f assigned to MON desk
    uint16_t aux_mon_mask{0xFFFFu}; // bit a = Aux slot a owned by MON (0=FOH, original 01..16 numbering)
    BusConfig talkback_b{};        // MON TalkBack (active=false, mute=true by default)
    MonitorConfig monitor_b{};     // MON Stereo PFL cue bus
    bool monitor_b_active{false};
    bool intercom_foh_to_mon{false};
    bool intercom_mon_to_foh{false};

    uint16_t active_mute_groups{0}; // 12-bit mask
    uint32_t ch_stereo_link{0};     // 24-bit mask: bit p links ch (2p, 2p+1)
    uint8_t aux_stereo_link{0};     // 8-bit mask: bit p links aux (2p, 2p+1)
    PanLaw global_pan_law{PanLaw::Neg4_5dB};
    uint32_t ramp_samples{kDefaultSceneRampSamples};

    // Block 3 Global Tempo & per-FX Delay Sync
    float global_bpm{120.0f};
    FxTempoConfig fx_tempo[kNumFx]{};

    // Pre-resolved effective post-fader gains (computed off-RT during commit)
    float eff_ch_gain[kNumChannels]{};
    float eff_ch_mon_gain[kNumChannels]{};
    float eff_aux_gain[kNumAux]{};
    float eff_grp_gain[kNumGroups]{};
    float eff_mtx_gain[kNumMatrix]{};
    float eff_main_gain{1.0f};
    float eff_master_gain{1.0f};
    float eff_media_a_gain{1.0f};
    float eff_media_b_gain{1.0f};
    float eff_talkback_gain{0.0f};
    float eff_talkback_b_gain{0.0f};
    float eff_monitor_gain{1.0f};
    float eff_monitor_b_gain{0.0f};

    // Full sparse matrix target gain table
    float matrix_gains[kMaxMatrixSends]{};
    uint32_t matrix_send_count{0};
    bool apply_matrix{false};

    uint64_t generation{0};

    void init_defaults() noexcept;
    void resolve_effective_gains() noexcept;
};

// Wait-free, allocation-free, TSan-clean triple-buffer staging for atomic COMMIT_SCENE.
// Off-RT caller owns staging_idx_; RT audio thread owns active_idx_; shared_ swaps atomically.
class SceneStaging {
public:
    SceneStaging() noexcept = default;

    void init(const ConsoleScene& initial) noexcept;

    // Off-RT mutable staging scene (edit freely, then call commit()).
    ConsoleScene& staging() noexcept { return buffers_[writer_idx_]; }
    const ConsoleScene& staging() const noexcept { return buffers_[writer_idx_]; }

    // Resolves VCA, Mute Groups, Stereo Link & publishes staged scene atomically.
    // Returns assigned generation number.
    uint64_t commit(bool apply_matrix_gains = true) noexcept;

    // RT-safe non-blocking consume at block boundary.
    // Returns pointer to newly committed active scene, or nullptr if unchanged.
    const ConsoleScene* try_consume_rt() noexcept;

    // Returns current RT-owned active scene.
    const ConsoleScene& active_rt() const noexcept { return buffers_[reader_idx_]; }

    uint64_t committed_generation() const noexcept {
        return committed_gen_.load(std::memory_order_acquire);
    }

private:
    static constexpr uint32_t kDirtyBit = 0x4u;
    static constexpr uint32_t kIdxMask  = 0x3u;

    ConsoleScene buffers_[3]{};
    uint32_t writer_idx_{0};
    uint32_t reader_idx_{1};
    // Initial shared slot = index 2 (clean)
    alignas(64) std::atomic<uint32_t> shared_slot_{2u};
    alignas(64) std::atomic<uint64_t> committed_gen_{0};
    uint64_t next_gen_{1};
};

} // namespace olms::control

#endif // OLMS_ENGINE_CONSOLE_STATE_HPP

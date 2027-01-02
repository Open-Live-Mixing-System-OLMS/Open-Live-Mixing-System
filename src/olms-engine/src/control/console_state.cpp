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

#include "control/console_state.hpp"

#include <cmath>
#include <cstring>

namespace olms::control {

namespace {

inline float compute_vca_multiplier(uint16_t vca_mask, const VcaConfig vca[kNumVca], bool& vca_muted) noexcept {
    float mult = 1.0f;
    vca_muted = false;
    const uint16_t mask = static_cast<uint16_t>(vca_mask & 0x0FFFu);
    for (uint32_t v = 0; v < kNumVca; ++v) {
        if ((mask & (1u << v)) != 0) {
            if (vca[v].mute) {
                vca_muted = true;
                return 0.0f;
            }
            mult *= vca[v].gain;
        }
    }
    return mult;
}

inline uint32_t clamp_ramp(uint32_t samples) noexcept {
    if (samples < kMinSceneRampSamples) return kMinSceneRampSamples;
    if (samples > kMaxSceneRampSamples) return kMaxSceneRampSamples;
    return samples;
}

} // namespace

void ConsoleScene::init_defaults() noexcept {
    std::memset(this, 0, sizeof(*this));

    global_pan_law = PanLaw::Neg4_5dB;

    for (uint32_t c = 0; c < kNumChannels; ++c) {
        ch[c].trim_gain = 1.0f;
        ch[c].fader_gain = 1.0f;
        ch[c].pan = 0.0f;
        ch[c].order = StripOrder::GEC;
        const StripDspConfig def_dsp{
            GateConfig{},
            CompConfig{},
            {
                {3, 1, true,    90.0f,  0.0f, 0.707f}, // LowShelf
                {5, 1, true,   180.0f,  0.5f, 1.0f},   // Bell
                {5, 1, true,   280.0f, -1.5f, 1.2f},   // Bell
                {5, 1, true,   800.0f,  0.0f, 1.0f},   // Bell
                {5, 1, true,  2500.0f,  1.2f, 1.1f},   // Bell
                {5, 1, true,  5000.0f,  0.8f, 1.0f},   // Bell
                {4, 1, true, 10000.0f,  1.0f, 0.707f}, // HighShelf
                {5, 1, true, 14000.0f,  0.0f, 1.0f},   // Bell
            },
        };
        ch[c].hpf_lpf = HpfLpfConfig{};
        ch[c].slave_tap = SlaveTapPoint::PreDsp;
        ch[c].dsp = def_dsp;
        ch[c].gate_sc = GateSidechainConfig{};
        ch[c].comp_sc = CompSidechainConfig{};
        ch[c].mon_split_enabled = false;
        ch[c].mon_mute_linked = true;
        ch[c].aux_tap = AuxTapPoint::PostInsert;
        ch[c].mon.trim_gain = 1.0f;
        ch[c].mon.fader_gain = 1.0f;
        ch[c].mon.order = StripOrder::GEC;
        ch[c].mon.hpf_lpf = HpfLpfConfig{};
        ch[c].mon.dsp = def_dsp;
        ch[c].mon.gate_sc = GateSidechainConfig{};
        ch[c].mon.comp_sc = CompSidechainConfig{};
        ch[c].mon.polarity_invert = false;
        ch[c].mon.mute = false;
        ch[c].mon.solo_pfl = false;
    }

    // Per jack-routing.md: 48 mix buses pre-allocated, initial state INACTIVE.
    // System buses (Main Mix, Master, TalkBack, Monitor/Solo, Media A/B) are ACTIVE.
    for (uint32_t i = 0; i < kNumAux; ++i) {
        aux[i].trim_gain = 1.0f;
        aux[i].fader_gain = 1.0f;
        aux[i].active = false;
    }
    for (uint32_t i = 0; i < kNumGroups; ++i) {
        grp[i].trim_gain = 1.0f;
        grp[i].fader_gain = 1.0f;
        grp[i].active = false;
    }
    for (uint32_t i = 0; i < kNumMatrix; ++i) {
        mtx[i].trim_gain = 1.0f;
        mtx[i].fader_gain = 1.0f;
        mtx[i].active = false;
    }

    main_mix.trim_gain = 1.0f;
    main_mix.fader_gain = 1.0f;
    main_mix.active = true;

    master.trim_gain = 1.0f;
    master.fader_gain = 1.0f;
    master.active = true;

    // Media A & B: ACTIVE across all tiers, excluded from Stage Mute Groups (mg_mask == 0)
    media_a.trim_gain = 1.0f;
    media_a.fader_gain = 1.0f;
    media_a.mg_mask = 0;
    media_a.active = true;

    media_b.trim_gain = 1.0f;
    media_b.fader_gain = 1.0f;
    media_b.mg_mask = 0;
    media_b.active = true;

    // TalkBack: ACTIVE, muted by default for stage safety
    talkback.trim_gain = 1.0f;
    talkback.fader_gain = 1.0f;
    talkback.active = true;
    talkback.mute = true;

    monitor.level_gain = 1.0f;
    monitor.dim = false;
    monitor.mute = false;

    // Dormant ADR-014 Dual-Engineer buses (inactive by default, 0% CPU)
    console_mode = ConsoleMode::SingleEngineer;
    fx_mon_mask = 0;
    aux_mon_mask = 0xFFFFu;
    talkback_b.trim_gain = 1.0f;
    talkback_b.fader_gain = 1.0f;
    talkback_b.active = false;
    talkback_b.mute = true;
    monitor_b.level_gain = 1.0f;
    monitor_b.dim = false;
    monitor_b.mute = false;
    monitor_b_active = false;
    intercom_foh_to_mon = false;
    intercom_mon_to_foh = false;

    for (uint32_t v = 0; v < kNumVca; ++v) {
        vca[v].gain = 1.0f;
        vca[v].mute = false;
    }

    active_mute_groups = 0;
    ch_stereo_link = 0;
    aux_stereo_link = 0;
    ramp_samples = kDefaultSceneRampSamples;

    global_bpm = 120.0f;
    for (uint32_t f = 0; f < kNumFx; ++f) {
        fx_tempo[f] = FxTempoConfig{};
    }

    resolve_effective_gains();
}

void ConsoleScene::resolve_effective_gains() noexcept {
    // 1. Apply Mono->Stereo link synchronization for adjacent Channel pairs (2p, 2p+1)
    for (uint32_t p = 0; p < kNumChannels / 2; ++p) {
        if ((ch_stereo_link & (1u << p)) != 0) {
            const uint32_t l = p * 2;
            const uint32_t r = l + 1;
            ch[r].trim_gain = ch[l].trim_gain;
            ch[r].fader_gain = ch[l].fader_gain;
            ch[r].mute = ch[l].mute;
            ch[r].solo_pfl = ch[l].solo_pfl;
            ch[r].solo_afl = ch[l].solo_afl;
            ch[r].vca_mask = ch[l].vca_mask;
            ch[r].mg_mask = ch[l].mg_mask;
            ch[r].vsc_playback = ch[l].vsc_playback;
            ch[r].order = ch[l].order;
            ch[r].hpf_lpf = ch[l].hpf_lpf;
            ch[r].slave_tap = ch[l].slave_tap;
            ch[r].dsp = ch[l].dsp;
            ch[r].mon_split_enabled = ch[l].mon_split_enabled;
            ch[r].mon_mute_linked = ch[l].mon_mute_linked;
            ch[r].aux_tap = ch[l].aux_tap;
            ch[r].mon = ch[l].mon;
            ch[r].gate_sc = ch[l].gate_sc;
            ch[r].gate_sc.listen = false;
            ch[r].comp_sc = ch[l].comp_sc;
            ch[r].comp_sc.listen = false;
            // Mirror stereo pan around center
            const float mag = std::fabs(ch[l].pan);
            ch[l].pan = (mag > 0.0f) ? -mag : -1.0f;
            ch[r].pan = (mag > 0.0f) ?  mag :  1.0f;
        }
    }

    // 2. Apply Mono->Stereo link synchronization for adjacent Aux pairs (IEM stereo)
    for (uint32_t p = 0; p < kNumAux / 2; ++p) {
        if ((aux_stereo_link & (1u << p)) != 0) {
            const uint32_t l = p * 2;
            const uint32_t r = l + 1;
            aux[r].active = aux[l].active;
            aux[r].trim_gain = aux[l].trim_gain;
            aux[r].fader_gain = aux[l].fader_gain;
            aux[r].mute = aux[l].mute;
            aux[r].solo_pfl = aux[l].solo_pfl;
            aux[r].solo_afl = aux[l].solo_afl;
            aux[r].vca_mask = aux[l].vca_mask;
            aux[r].mg_mask = aux[l].mg_mask;
            aux[r].limiter_enabled = aux[l].limiter_enabled;
        }
    }

    const uint16_t mgs = static_cast<uint16_t>(active_mute_groups & 0x0FFFu);

    auto resolve_bus = [&](const BusConfig& b) noexcept -> float {
        if (b.mute || ((b.mg_mask & mgs) != 0)) {
            return 0.0f;
        }
        bool vca_muted = false;
        const float vm = compute_vca_multiplier(b.vca_mask, vca, vca_muted);
        if (vca_muted) {
            return 0.0f;
        }
        return b.fader_gain * vm;
    };

    for (uint32_t c = 0; c < kNumChannels; ++c) {
        const bool mg_muted = ((ch[c].mg_mask & mgs) != 0);
        if (ch[c].mute || mg_muted) {
            eff_ch_gain[c] = 0.0f;
        } else {
            bool vca_muted = false;
            const float vm = compute_vca_multiplier(ch[c].vca_mask, vca, vca_muted);
            eff_ch_gain[c] = vca_muted ? 0.0f : (ch[c].fader_gain * vm);
        }

        // ADR-014 MON branch effective gain:
        // Global/emergency Mute Groups always mute both FOH and MON.
        if (mg_muted || ch[c].mon.mute) {
            eff_ch_mon_gain[c] = 0.0f;
        } else if (console_mode == ConsoleMode::DualEngineer) {
            eff_ch_mon_gain[c] = ch[c].mon.fader_gain;
        } else {
            // SingleEngineer: no second PA fader; optional linked FOH safety mute.
            eff_ch_mon_gain[c] = (ch[c].mon_mute_linked && ch[c].mute) ? 0.0f : 1.0f;
        }
    }

    for (uint32_t i = 0; i < kNumAux; ++i) eff_aux_gain[i] = resolve_bus(aux[i]);
    for (uint32_t i = 0; i < kNumGroups; ++i) eff_grp_gain[i] = resolve_bus(grp[i]);
    for (uint32_t i = 0; i < kNumMatrix; ++i) eff_mtx_gain[i] = resolve_bus(mtx[i]);

    eff_main_gain = resolve_bus(main_mix);
    eff_master_gain = resolve_bus(master);
    eff_media_a_gain = resolve_bus(media_a);
    eff_media_b_gain = resolve_bus(media_b);
    eff_talkback_gain = talkback.mute ? 0.0f : talkback.fader_gain;
    eff_talkback_b_gain = (!talkback_b.active || talkback_b.mute) ? 0.0f : talkback_b.fader_gain;
    eff_monitor_gain = monitor.mute ? 0.0f : (monitor.level_gain * (monitor.dim ? 0.1f : 1.0f));
    eff_monitor_b_gain = (!monitor_b_active || monitor_b.mute)
                             ? 0.0f
                             : (monitor_b.level_gain * (monitor_b.dim ? 0.1f : 1.0f));
}

void SceneStaging::init(const ConsoleScene& initial) noexcept {
    buffers_[0] = initial;
    buffers_[1] = initial;
    buffers_[2] = initial;
    writer_idx_ = 0;
    reader_idx_ = 1;
    shared_slot_.store(2u, std::memory_order_relaxed);
    committed_gen_.store(initial.generation, std::memory_order_relaxed);
    next_gen_ = initial.generation + 1;
}

uint64_t SceneStaging::commit(bool apply_matrix_gains) noexcept {
    ConsoleScene& sc = buffers_[writer_idx_];
    sc.ramp_samples = clamp_ramp(sc.ramp_samples);
    sc.resolve_effective_gains();
    sc.apply_matrix = apply_matrix_gains;
    const uint64_t gen = next_gen_++;
    sc.generation = gen;

    // Publish writer_idx_ with dirty bit set; acquire previous shared index.
    const uint32_t prev = shared_slot_.exchange(writer_idx_ | kDirtyBit, std::memory_order_acq_rel);
    const uint32_t next_writer = prev & kIdxMask;
    // Preserve staged parameters by copying latest committed state into next writer buffer.
    buffers_[next_writer] = buffers_[writer_idx_];
    writer_idx_ = next_writer;
    committed_gen_.store(gen, std::memory_order_release);
    return gen;
}

const ConsoleScene* SceneStaging::try_consume_rt() noexcept {
    const uint32_t cur = shared_slot_.load(std::memory_order_acquire);
    if ((cur & kDirtyBit) == 0) {
        return nullptr;
    }
    const uint32_t prev = shared_slot_.exchange(reader_idx_ & kIdxMask, std::memory_order_acq_rel);
    reader_idx_ = prev & kIdxMask;
    return &buffers_[reader_idx_];
}

} // namespace olms::control

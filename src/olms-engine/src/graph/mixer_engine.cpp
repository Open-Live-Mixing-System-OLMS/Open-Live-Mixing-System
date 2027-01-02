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

#include "graph/mixer_engine.hpp"
#include "control/shm_meter_bridge.hpp"
#include "rt/rt_utils.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <lsp-plug.in/dsp/dsp.h>

namespace olms::graph {

MixerEngine::~MixerEngine() {
    close_vsc();
    stop_recording();
    stop_workers();
    if (initialized_) {
        for (auto& s : strips_) s.destroy();
        for (auto& s : mon_strips_) s.destroy();
        for (auto& b : aux_strips_) b.destroy();
        for (auto& b : grp_strips_) b.destroy();
        for (auto& b : mtx_strips_) b.destroy();
        main_strip_.destroy();
        master_strip_.destroy();
        media_a_strip_.destroy();
        media_b_strip_.destroy();
        talkback_strip_.destroy();
        talkback_b_strip_.destroy();
        monitor_strip_.destroy();
        monitor_b_strip_.destroy();
        initialized_ = false;
    }
}

bool MixerEngine::init(const EngineConfig& cfg) noexcept {
    cfg_ = cfg;
    if (cfg_.max_block < 16) cfg_.max_block = 16;
    if (cfg_.max_block > kMaxBlock) cfg_.max_block = kMaxBlock;
    const uint8_t tier = cfg_.initial_tier_channels;
    if (tier == 8 || tier == 16 || tier == 24 || tier == 32 || tier == 40 || tier == 48) {
        active_tier_ch_.store(tier, std::memory_order_release);
    } else {
        active_tier_ch_.store(48, std::memory_order_release);
    }
    rt::enable_ftz_daz();
    lsp::dsp::init();

    // Pre-fault all audio buffers
    std::memset(vsc_buf_, 0, sizeof(vsc_buf_));
    std::memset(ch_mix_in_, 0, sizeof(ch_mix_in_));
    std::memset(ch_pre_, 0, sizeof(ch_pre_));
    std::memset(ch_pre_ins_, 0, sizeof(ch_pre_ins_));
    std::memset(ch_post_, 0, sizeof(ch_post_));
    std::memset(ch_post_pdc_, 0, sizeof(ch_post_pdc_));
    std::memset(ch_mon_pre_, 0, sizeof(ch_mon_pre_));
    std::memset(ch_mon_post_, 0, sizeof(ch_mon_post_));
    std::memset(ch_aux_blend_, 0, sizeof(ch_aux_blend_));
    std::memset(media_a_post_, 0, sizeof(media_a_post_));
    std::memset(media_a_pdc_, 0, sizeof(media_a_pdc_));
    std::memset(media_b_post_, 0, sizeof(media_b_post_));
    std::memset(media_b_pdc_, 0, sizeof(media_b_pdc_));
    std::memset(talkback_post_, 0, sizeof(talkback_post_));
    std::memset(talkback_b_post_, 0, sizeof(talkback_b_post_));
    std::memset(mon_b_in_, 0, sizeof(mon_b_in_));
    std::memset(mon_b_post_, 0, sizeof(mon_b_post_));
    std::memset(split_xfade_cur_, 0, sizeof(split_xfade_cur_));
    std::memset(split_xfade_tgt_, 0, sizeof(split_xfade_tgt_));
    std::memset(split_xfade_step_, 0, sizeof(split_xfade_step_));
    std::memset(split_xfade_rem_, 0, sizeof(split_xfade_rem_));
    for (uint32_t c = 0; c < kNumChannels; ++c) {
        aux_tap_rt_[c] = control::AuxTapPoint::PostInsert;
        prev_mon_cfg_[c] = control::MonChannelConfig{};
    }
    std::memset(aux_in_, 0, sizeof(aux_in_));
    std::memset(aux_post_, 0, sizeof(aux_post_));
    std::memset(grp_in_, 0, sizeof(grp_in_));
    std::memset(grp_post_, 0, sizeof(grp_post_));
    std::memset(grp_post_pdc_, 0, sizeof(grp_post_pdc_));
    std::memset(fx_in_, 0, sizeof(fx_in_));
    std::memset(fx_out_, 0, sizeof(fx_out_));
    std::memset(mtx_in_, 0, sizeof(mtx_in_));
    std::memset(mtx_post_, 0, sizeof(mtx_post_));
    std::memset(main_in_, 0, sizeof(main_in_));
    std::memset(main_post_, 0, sizeof(main_post_));
    std::memset(master_post_, 0, sizeof(master_post_));
    std::memset(mon_in_, 0, sizeof(mon_in_));
    std::memset(mon_post_, 0, sizeof(mon_post_));
    std::memset(silence_buf_, 0, sizeof(silence_buf_));
    std::memset(sc_pre_ch_, 0, sizeof(sc_pre_ch_));
    std::memset(sc_pre_media_, 0, sizeof(sc_pre_media_));
    std::memset(sc_prev_ch_, 0, sizeof(sc_prev_ch_));
    std::memset(sc_prev_aux_, 0, sizeof(sc_prev_aux_));
    std::memset(sc_prev_grp_, 0, sizeof(sc_prev_grp_));
    std::memset(sc_prev_fx_, 0, sizeof(sc_prev_fx_));
    std::memset(sc_prev_media_, 0, sizeof(sc_prev_media_));
    std::memset(ch_sc_listen_, 0, sizeof(ch_sc_listen_));
    std::memset(ch_mon_sc_listen_, 0, sizeof(ch_mon_sc_listen_));
    for (uint32_t c = 0; c < kNumChannels; ++c) {
        prev_foh_gate_sc_[c] = control::GateSidechainConfig{};
        prev_foh_comp_sc_[c] = control::CompSidechainConfig{};
    }
    prev_fx_delay_cfg_ = control::FxTempoConfig{};
    prev_global_bpm_ = 120.0f;
    sc_pre_ch_mask_ = 0;
    sc_pre_media_mask_ = 0;
    sc_post_ch_mask_ = 0;
    sc_post_aux_mask_ = 0;
    sc_post_grp_mask_ = 0;
    sc_post_fx_mask_ = 0;
    sc_post_media_mask_ = 0;
    pre_vsc_mixed_mask_ = 0;
    sc_any_post_active_ = false;
    sc_any_listen_active_ = false;
    sc_any_xfading_ = false;
    std::memset(vsc_cur_, 0, sizeof(vsc_cur_));
    std::memset(vsc_tgt_, 0, sizeof(vsc_tgt_));
    std::memset(vsc_step_, 0, sizeof(vsc_step_));
    std::memset(vsc_rem_, 0, sizeof(vsc_rem_));

    for (auto& s : fx_pre_insert_) s.clear();
    for (auto& s : fx_post_insert_) s.clear();
    for (auto& d : pdc_ch_) d.set_delay(0);
    for (auto& d : pdc_grp_) d.set_delay(0);
    for (auto& d : pdc_media_a_) d.set_delay(0);
    for (auto& d : pdc_media_b_) d.set_delay(0);
    for (auto& d : pdc_mtx_) d.set_delay(0);

    // Wire sparse matrix source pointers
    using namespace matrix::layout;
    for (uint32_t i = 0; i < kNumChannels; ++i) {
        matrix_src_ptrs_[kSrcChPostBase + i] = ch_post_[i];
        matrix_src_ptrs_[kSrcChPreBase + i] = ch_pre_[i];
    }
    matrix_src_ptrs_[kSrcMediaAL] = media_a_post_[0];
    matrix_src_ptrs_[kSrcMediaAR] = media_a_post_[1];
    matrix_src_ptrs_[kSrcMediaBL] = media_b_post_[0];
    matrix_src_ptrs_[kSrcMediaBR] = media_b_post_[1];
    matrix_src_ptrs_[kSrcTalkback] = talkback_post_;
    matrix_src_ptrs_[kSrcTalkbackB] = talkback_b_post_;
    for (uint32_t i = 0; i < kNumGroups * 2; ++i) {
        matrix_src_ptrs_[kSrcGroupBase + i] = grp_post_[i];
    }
    for (uint32_t i = 0; i < kNumFx * 2; ++i) {
        matrix_src_ptrs_[kSrcFxBase + i] = fx_out_[i];
    }
    matrix_src_ptrs_[kSrcMainL] = main_post_[0];
    matrix_src_ptrs_[kSrcMainR] = main_post_[1];

    // Copy to Aux, FX-MON, and Main stage pointer tables.
    // Structural guarantee: ch_mon_* ONLY ever appears in matrix_src_ptrs_aux_ / matrix_src_ptrs_fx_mon_.
    for (uint32_t i = 0; i < kNumSrc; ++i) {
        matrix_src_ptrs_aux_[i] = matrix_src_ptrs_[i];
        matrix_src_ptrs_foh_aux_[i] = matrix_src_ptrs_[i];
        matrix_src_ptrs_fx_mon_[i] = matrix_src_ptrs_[i];
        matrix_src_ptrs_main_[i] = matrix_src_ptrs_[i];
    }
    // FOH-owned Auxes never receive TalkBack B or MON branch splits.
    matrix_src_ptrs_foh_aux_[kSrcTalkbackB] = silence_buf_;

    // Wire sparse matrix destination pointers
    for (uint32_t i = 0; i < kNumAux; ++i) {
        matrix_dst_ptrs_[kDstAuxBase + i] = aux_in_[i];
    }
    for (uint32_t i = 0; i < kNumGroups * 2; ++i) {
        matrix_dst_ptrs_[kDstGroupBase + i] = grp_in_[i];
    }
    for (uint32_t i = 0; i < kNumFx * 2; ++i) {
        matrix_dst_ptrs_[kDstFxBase + i] = fx_in_[i];
    }
    for (uint32_t i = 0; i < kNumMatrix * 2; ++i) {
        matrix_dst_ptrs_[kDstMatrixBase + i] = mtx_in_[i];
    }
    matrix_dst_ptrs_[kDstMainL] = main_in_[0];
    matrix_dst_ptrs_[kDstMainR] = main_in_[1];

    const double sr = static_cast<double>(cfg_.sample_rate);
    for (uint32_t ch = 0; ch < kNumChannels; ++ch) {
        if (!strips_[ch].init(sr)) return false;
        if (!mon_strips_[ch].init(sr)) return false;
    }
    for (uint32_t i = 0; i < kNumAux; ++i) {
        if (!aux_strips_[i].init(sr, false, false, cfg_.buses_active_default)) return false;
    }
    for (uint32_t i = 0; i < kNumGroups; ++i) {
        if (!grp_strips_[i].init(sr, true, false, cfg_.buses_active_default)) return false;
    }
    for (uint32_t i = 0; i < kNumMatrix; ++i) {
        if (!mtx_strips_[i].init(sr, true, false, cfg_.buses_active_default)) return false;
    }
    if (!main_strip_.init(sr, true, false, true)) return false;
    if (!master_strip_.init(sr, true, false, true, /*is_master=*/true)) return false;
    master_strip_.set_limiter(true, 0.9885531f, 60.0f);
    // Media A/B: 8-band Stereo TPT SVF f64 PEQ allocated, bypassed by default, zero Gate/Comp (ADR-012)
    if (!media_a_strip_.init(sr, true, true, true)) return false;
    if (!media_b_strip_.init(sr, true, true, true)) return false;
    if (!talkback_strip_.init(sr, false, false, true)) return false;
    talkback_strip_.set_effective_gain(0.0f, 0); // muted by default for stage safety
    if (!talkback_b_strip_.init(sr, false, false, false)) return false;
    talkback_b_strip_.set_effective_gain(0.0f, 0);
    if (!monitor_strip_.init(sr, true, false, true)) return false;
    if (!monitor_b_strip_.init(sr, true, false, false)) return false;
    monitor_b_strip_.set_effective_gain(0.0f, 0);

    auto routing = matrix::SparseMatrix::build_canonical_48x48_routing(&logical_sends_);
    matrix_.init(matrix::layout::kNumDst, routing, true);

    if (!fx_rack_.init(sr)) return false;
    for (uint32_t f = 0; f < kNumFx; ++f) {
        net_inserts_[f].configure(cfg_.sample_rate, 5, 16);
    }
    if (!recorder_.init(cfg_.sample_rate)) return false;
    if (!vsc_player_.init(cfg_.sample_rate)) return false;

    // Initialize triple-buffered ConsoleScene with exact matrix gains
    control::ConsoleScene initial{};
    initial.init_defaults();
    for (uint32_t i = 0; i < kNumAux; ++i) initial.aux[i].active = cfg_.buses_active_default;
    for (uint32_t i = 0; i < kNumGroups; ++i) initial.grp[i].active = cfg_.buses_active_default;
    for (uint32_t i = 0; i < kNumMatrix; ++i) initial.mtx[i].active = cfg_.buses_active_default;
    initial.master.limiter_enabled = true;
    if (cfg_.start_muted) {
        initial.master.mute = true;
    }
    const size_t n_sends = std::min<size_t>(matrix_.send_count(), control::kMaxMatrixSends);
    initial.matrix_send_count = static_cast<uint32_t>(n_sends);
    matrix_.export_target_gains(initial.matrix_gains, n_sends);
    initial.resolve_effective_gains();
    scene_staging_.init(initial);
    for (uint32_t c = 0; c < kNumChannels; ++c) {
        slave_tap_rt_[c] = initial.ch[c].slave_tap;
        prev_foh_dsp_[c] = initial.ch[c].dsp;
        prev_mon_cfg_[c] = initial.ch[c].mon;
    }

    ch_stereo_link_rt_ = 0;
    aux_stereo_link_rt_ = 0;
    mode_.store(cfg_.initial_mode, std::memory_order_relaxed);
    const bool start_muted = (cfg_.initial_mode == control::EngineMode::CONFIG);
    safety_cur_ = safety_tgt_ = start_muted ? 0.0f : 1.0f;
    safety_step_ = 0.0f;
    safety_rem_ = 0;
    graceful_mute_req_.store(false, std::memory_order_relaxed);
    output_silenced_.store(start_muted, std::memory_order_relaxed);

    mon_split_mask_rt_ = 0;
    mon_active_mask_rt_ = 0;
    pending_mon_clone_mask_.store(0, std::memory_order_relaxed);
    console_mode_rt_ = control::ConsoleMode::SingleEngineer;
    fx_mon_mask_rt_ = 0;
    aux_mon_mask_rt_ = 0xFFFFu;
    monitor_b_active_rt_ = false;
    talkback_b_active_rt_ = false;
    intercom_foh_to_mon_rt_ = false;
    intercom_mon_to_foh_rt_ = false;

    stage_main_pdc_active_ = false;
    stage_mtx_pdc_active_ = false;
    main_stage_max_lat_ = 0;
    mtx_stage_max_lat_ = 0;

    block_counter_ = 0;
    active_scene_gen_ = 0;
    initialized_ = true;
    return true;
}

bool MixerEngine::channel_has_active_aux_send(uint32_t ch) const noexcept {
    if (ch >= kNumChannels) return false;
    const auto& sc = scene_staging_.staging();
    for (uint32_t a = 0; a < kNumAux; ++a) {
        if ((sc.aux_mon_mask & (1u << a)) == 0u) continue;
        const uint32_t m_idx = matrix_.find_send_index(
            matrix::layout::kSrcChPostBase + ch,
            matrix::layout::kDstAuxBase + a);
        if (m_idx != matrix::SparseMatrix::kInvalidIndex &&
            m_idx < control::kMaxMatrixSends &&
            sc.matrix_gains[m_idx] > 0.0f) {
            return true;
        }
    }
    return false;
}

bool MixerEngine::is_channel_aux_unprotected(uint32_t ch) const noexcept {
    if (ch >= kNumChannels) return false;
    const auto& cc = scene_staging_.staging().ch[ch];
    if (cc.mon_split_enabled || cc.aux_tap == control::AuxTapPoint::PreInsert) {
        return false;
    }
    return channel_has_active_aux_send(ch);
}

void MixerEngine::clone_foh_to_mon(uint32_t ch) noexcept {
    if (ch >= kNumChannels) return;
    auto& sc = scene_staging_.staging();
    sc.ch[ch].mon.trim_gain = sc.ch[ch].trim_gain;
    sc.ch[ch].mon.polarity_invert = sc.ch[ch].polarity_invert;
    sc.ch[ch].mon.order = sc.ch[ch].order;
    sc.ch[ch].mon.hpf_lpf = sc.ch[ch].hpf_lpf;
    sc.ch[ch].mon.dsp = sc.ch[ch].dsp;
    pending_mon_clone_mask_.fetch_or(1ULL << ch, std::memory_order_release);
}

void MixerEngine::clone_all_foh_to_mon() noexcept {
    auto& sc = scene_staging_.staging();
    for (uint32_t c = 0; c < kNumChannels; ++c) {
        sc.ch[c].mon.trim_gain = sc.ch[c].trim_gain;
        sc.ch[c].mon.polarity_invert = sc.ch[c].polarity_invert;
        sc.ch[c].mon.order = sc.ch[c].order;
        sc.ch[c].mon.hpf_lpf = sc.ch[c].hpf_lpf;
        sc.ch[c].mon.dsp = sc.ch[c].dsp;
    }
    pending_mon_clone_mask_.fetch_or((1ULL << kNumChannels) - 1ULL, std::memory_order_release);
}

uint32_t MixerEngine::get_insert_latency_samples(dsp::InsertPointId id, uint32_t index) const noexcept {
    if (!initialized_) return 0;
    if (dsp::insert_point_is_foh_channel(id) && index < kNumChannels) {
        const uint32_t s = static_cast<uint16_t>(id) - static_cast<uint16_t>(dsp::InsertPointId::CH_01);
        return strips_[index].insert_slot(s).latency_samples;
    }
    if (dsp::insert_point_is_mon_channel(id) && index < kNumChannels) {
        const uint32_t s = static_cast<uint16_t>(id) - static_cast<uint16_t>(dsp::InsertPointId::MON_CH_01);
        return mon_strips_[index].insert_slot(s).latency_samples;
    }
    switch (id) {
        case dsp::InsertPointId::AUX_01: return (index < kNumAux) ? aux_strips_[index].pre_insert_mono().latency_samples : 0;
        case dsp::InsertPointId::AUX_02: return (index < kNumAux) ? aux_strips_[index].post_insert_mono().latency_samples : 0;
        case dsp::InsertPointId::GRP_01: return (index < kNumGroups) ? grp_strips_[index].pre_insert_stereo().latency_samples : 0;
        case dsp::InsertPointId::GRP_02: return (index < kNumGroups) ? grp_strips_[index].post_insert_stereo().latency_samples : 0;
        case dsp::InsertPointId::FX_01:  return (index < kNumFx) ? fx_pre_insert_[index].latency_samples : 0;
        case dsp::InsertPointId::FX_02:  return (index < kNumFx) ? fx_post_insert_[index].latency_samples : 0;
        case dsp::InsertPointId::MTX_01: return (index < kNumMatrix) ? mtx_strips_[index].pre_insert_stereo().latency_samples : 0;
        case dsp::InsertPointId::MTX_02: return (index < kNumMatrix) ? mtx_strips_[index].post_insert_stereo().latency_samples : 0;
        case dsp::InsertPointId::MAIN_01: return main_strip_.pre_insert_stereo().latency_samples;
        case dsp::InsertPointId::MAIN_02: return main_strip_.post_insert_stereo().latency_samples;
        case dsp::InsertPointId::MST_01:  return master_strip_.pre_insert_stereo().latency_samples;
        case dsp::InsertPointId::MST_02:  return master_strip_.post_insert_stereo().latency_samples;
        case dsp::InsertPointId::MED_01:  return (index == 0) ? media_a_strip_.pre_insert_stereo().latency_samples : (index == 1 ? media_b_strip_.pre_insert_stereo().latency_samples : 0);
        case dsp::InsertPointId::MED_02:  return (index == 0) ? media_a_strip_.post_insert_stereo().latency_samples : (index == 1 ? media_b_strip_.post_insert_stereo().latency_samples : 0);
        case dsp::InsertPointId::TB_01:   return talkback_strip_.pre_insert_mono().latency_samples;
        case dsp::InsertPointId::TB_B_01: return talkback_b_strip_.pre_insert_mono().latency_samples;
        case dsp::InsertPointId::MON_01:  return monitor_strip_.pre_insert_stereo().latency_samples;
        case dsp::InsertPointId::MON_02:  return monitor_strip_.post_insert_stereo().latency_samples;
        case dsp::InsertPointId::MON_B_01: return monitor_b_strip_.pre_insert_stereo().latency_samples;
        case dsp::InsertPointId::MON_B_02: return monitor_b_strip_.post_insert_stereo().latency_samples;
        default: return 0;
    }
}

void MixerEngine::update_fx_mon_main_mask() noexcept {
    using namespace matrix::layout;
    for (uint32_t f = 0; f < kNumFx; ++f) {
        const bool is_mon = (fx_mon_mask_rt_ & (1u << f)) != 0u;
        matrix_src_ptrs_main_[kSrcFxBase + f * 2]     = is_mon ? silence_buf_ : fx_out_[f * 2];
        matrix_src_ptrs_main_[kSrcFxBase + f * 2 + 1] = is_mon ? silence_buf_ : fx_out_[f * 2 + 1];
    }
}

control::ErrorCode MixerEngine::check_latency_policy(dsp::InsertPointId id,
                                                     uint32_t index,
                                                     uint32_t latency_samples) const noexcept {
    if (latency_samples == 0) {
        return control::ErrorCode::Ok;
    }
    // ADR-014 DSP Farm latency guardrail: FOH channel inserts may report non-zero latency
    // ONLY in CONFIG MODE when musician IEMs are protected (Split FOH/MON, Aux PreInsert,
    // or zero active Aux sends). MON branch & TB_B / MON_B remain strictly 0-latency forever.
    if (dsp::insert_point_is_foh_channel(id)) {
        if (index >= kNumChannels) {
            return control::ErrorCode::InvalidArgument;
        }
        if (mode_.load(std::memory_order_acquire) != control::EngineMode::CONFIG) {
            return control::ErrorCode::LockedInShowMode;
        }
        if (latency_samples >= kMaxPdcDelaySamples) {
            return control::ErrorCode::InvalidArgument;
        }
        if (is_channel_aux_unprotected(index)) {
            return control::ErrorCode::LatencyNotAllowed;
        }
        return control::ErrorCode::Ok;
    }
    if (!dsp::insert_point_allows_nonzero_latency(id)) {
        return control::ErrorCode::LatencyNotAllowed;
    }
    if (mode_.load(std::memory_order_acquire) != control::EngineMode::CONFIG) {
        return control::ErrorCode::LockedInShowMode;
    }
    if (latency_samples >= kMaxPdcDelaySamples) {
        return control::ErrorCode::InvalidArgument;
    }
    return control::ErrorCode::Ok;
}

void MixerEngine::recompute_stage_pdc() noexcept {
    using namespace matrix::layout;

    // 1. Main Mix / Parallel Channel / Group / Media stage PDC
    uint32_t max_main = 0;
    uint32_t ch_lat[kNumChannels]{};
    for (uint32_t c = 0; c < kNumChannels; ++c) {
        ch_lat[c] = strips_[c].total_insert_latency();
        if (ch_lat[c] > max_main) max_main = ch_lat[c];
    }
    uint32_t grp_lat[kNumGroups]{};
    for (uint32_t g = 0; g < kNumGroups; ++g) {
        grp_lat[g] = grp_strips_[g].pre_insert_stereo().latency_samples +
                     grp_strips_[g].post_insert_stereo().latency_samples;
        if (grp_lat[g] > max_main) max_main = grp_lat[g];
    }
    const uint32_t ma_lat = media_a_strip_.pre_insert_stereo().latency_samples;
    const uint32_t mb_lat = media_b_strip_.pre_insert_stereo().latency_samples;
    if (ma_lat > max_main) max_main = ma_lat;
    if (mb_lat > max_main) max_main = mb_lat;

    main_stage_max_lat_ = max_main;
    stage_main_pdc_active_ = (max_main > 0);

    if (!stage_main_pdc_active_) {
        for (uint32_t c = 0; c < kNumChannels; ++c) {
            pdc_ch_[c].set_delay(0);
            matrix_src_ptrs_main_[kSrcChPostBase + c] = ch_post_[c];
        }
        for (uint32_t g = 0; g < kNumGroups; ++g) {
            pdc_grp_[g * 2].set_delay(0);
            pdc_grp_[g * 2 + 1].set_delay(0);
            matrix_src_ptrs_main_[kSrcGroupBase + g * 2] = grp_post_[g * 2];
            matrix_src_ptrs_main_[kSrcGroupBase + g * 2 + 1] = grp_post_[g * 2 + 1];
        }
        for (uint32_t ch = 0; ch < 2; ++ch) {
            pdc_media_a_[ch].set_delay(0);
            pdc_media_b_[ch].set_delay(0);
        }
        matrix_src_ptrs_main_[kSrcMediaAL] = media_a_post_[0];
        matrix_src_ptrs_main_[kSrcMediaAR] = media_a_post_[1];
        matrix_src_ptrs_main_[kSrcMediaBL] = media_b_post_[0];
        matrix_src_ptrs_main_[kSrcMediaBR] = media_b_post_[1];
    } else {
        for (uint32_t c = 0; c < kNumChannels; ++c) {
            pdc_ch_[c].set_delay(max_main - ch_lat[c]);
            matrix_src_ptrs_main_[kSrcChPostBase + c] = ch_post_pdc_[c];
        }
        for (uint32_t g = 0; g < kNumGroups; ++g) {
            const uint32_t d = max_main - grp_lat[g];
            pdc_grp_[g * 2].set_delay(d);
            pdc_grp_[g * 2 + 1].set_delay(d);
            matrix_src_ptrs_main_[kSrcGroupBase + g * 2] = grp_post_pdc_[g * 2];
            matrix_src_ptrs_main_[kSrcGroupBase + g * 2 + 1] = grp_post_pdc_[g * 2 + 1];
        }
        const uint32_t da = max_main - ma_lat;
        const uint32_t db = max_main - mb_lat;
        pdc_media_a_[0].set_delay(da);
        pdc_media_a_[1].set_delay(da);
        pdc_media_b_[0].set_delay(db);
        pdc_media_b_[1].set_delay(db);
        matrix_src_ptrs_main_[kSrcMediaAL] = media_a_pdc_[0];
        matrix_src_ptrs_main_[kSrcMediaAR] = media_a_pdc_[1];
        matrix_src_ptrs_main_[kSrcMediaBL] = media_b_pdc_[0];
        matrix_src_ptrs_main_[kSrcMediaBR] = media_b_pdc_[1];
    }

    // 2. Matrix stage PDC
    uint32_t max_mtx = 0;
    uint32_t mtx_lat[kNumMatrix]{};
    for (uint32_t m = 0; m < kNumMatrix; ++m) {
        mtx_lat[m] = mtx_strips_[m].pre_insert_stereo().latency_samples +
                     mtx_strips_[m].post_insert_stereo().latency_samples;
        if (mtx_lat[m] > max_mtx) max_mtx = mtx_lat[m];
    }
    mtx_stage_max_lat_ = max_mtx;
    stage_mtx_pdc_active_ = (max_mtx > 0);
    for (uint32_t m = 0; m < kNumMatrix; ++m) {
        const uint32_t d = stage_mtx_pdc_active_ ? (max_mtx - mtx_lat[m]) : 0;
        pdc_mtx_[m * 2].set_delay(d);
        pdc_mtx_[m * 2 + 1].set_delay(d);
    }
}

control::ErrorCode MixerEngine::attach_mono_insert(dsp::InsertPointId id,
                                                   uint32_t index,
                                                   dsp::MonoInsertFn fn,
                                                   void* ctx,
                                                   uint32_t latency_samples) noexcept {
    if (!initialized_) return control::ErrorCode::NotInitialized;
    const auto pol = check_latency_policy(id, index, latency_samples);
    if (pol != control::ErrorCode::Ok) return pol;

    dsp::MonoInsertSlot* slot = nullptr;
    switch (id) {
        case dsp::InsertPointId::CH_01:
        case dsp::InsertPointId::CH_02:
        case dsp::InsertPointId::CH_03:
        case dsp::InsertPointId::CH_04:
        case dsp::InsertPointId::CH_05:
        case dsp::InsertPointId::CH_06: {
            if (index >= kNumChannels) return control::ErrorCode::InvalidArgument;
            const uint32_t ch_slot = static_cast<uint16_t>(id) - static_cast<uint16_t>(dsp::InsertPointId::CH_01);
            slot = &strips_[index].insert_slot(ch_slot);
            break;
        }
        case dsp::InsertPointId::MON_CH_01:
        case dsp::InsertPointId::MON_CH_02:
        case dsp::InsertPointId::MON_CH_03:
        case dsp::InsertPointId::MON_CH_04:
        case dsp::InsertPointId::MON_CH_05:
        case dsp::InsertPointId::MON_CH_06: {
            if (index >= kNumChannels) return control::ErrorCode::InvalidArgument;
            const uint32_t ch_slot = static_cast<uint16_t>(id) - static_cast<uint16_t>(dsp::InsertPointId::MON_CH_01);
            slot = &mon_strips_[index].insert_slot(ch_slot);
            break;
        }
        case dsp::InsertPointId::AUX_01:
            if (index >= kNumAux) return control::ErrorCode::InvalidArgument;
            slot = &aux_strips_[index].pre_insert_mono();
            break;
        case dsp::InsertPointId::AUX_02:
            if (index >= kNumAux) return control::ErrorCode::InvalidArgument;
            slot = &aux_strips_[index].post_insert_mono();
            break;
        case dsp::InsertPointId::TB_01:
            if (index != 0) return control::ErrorCode::InvalidArgument;
            slot = &talkback_strip_.pre_insert_mono();
            break;
        case dsp::InsertPointId::TB_B_01:
            if (index != 0) return control::ErrorCode::InvalidArgument;
            slot = &talkback_b_strip_.pre_insert_mono();
            break;
        default:
            return control::ErrorCode::InvalidArgument;
    }

    slot->fn = fn;
    slot->ctx = ctx;
    slot->latency_samples = latency_samples;
    slot->enabled = (fn != nullptr);
    recompute_stage_pdc();
    return control::ErrorCode::Ok;
}

control::ErrorCode MixerEngine::attach_stereo_insert(dsp::InsertPointId id,
                                                     uint32_t index,
                                                     dsp::StereoInsertFn fn,
                                                     void* ctx,
                                                     uint32_t latency_samples) noexcept {
    if (!initialized_) return control::ErrorCode::NotInitialized;
    const auto pol = check_latency_policy(id, index, latency_samples);
    if (pol != control::ErrorCode::Ok) return pol;

    dsp::StereoInsertSlot* slot = nullptr;
    switch (id) {
        case dsp::InsertPointId::GRP_01:
            if (index >= kNumGroups) return control::ErrorCode::InvalidArgument;
            slot = &grp_strips_[index].pre_insert_stereo();
            break;
        case dsp::InsertPointId::GRP_02:
            if (index >= kNumGroups) return control::ErrorCode::InvalidArgument;
            slot = &grp_strips_[index].post_insert_stereo();
            break;
        case dsp::InsertPointId::FX_01:
            if (index >= kNumFx) return control::ErrorCode::InvalidArgument;
            slot = &fx_pre_insert_[index];
            break;
        case dsp::InsertPointId::FX_02:
            if (index >= kNumFx) return control::ErrorCode::InvalidArgument;
            slot = &fx_post_insert_[index];
            break;
        case dsp::InsertPointId::MTX_01:
            if (index >= kNumMatrix) return control::ErrorCode::InvalidArgument;
            slot = &mtx_strips_[index].pre_insert_stereo();
            break;
        case dsp::InsertPointId::MTX_02:
            if (index >= kNumMatrix) return control::ErrorCode::InvalidArgument;
            slot = &mtx_strips_[index].post_insert_stereo();
            break;
        case dsp::InsertPointId::MAIN_01:
            if (index != 0) return control::ErrorCode::InvalidArgument;
            slot = &main_strip_.pre_insert_stereo();
            break;
        case dsp::InsertPointId::MAIN_02:
            if (index != 0) return control::ErrorCode::InvalidArgument;
            slot = &main_strip_.post_insert_stereo();
            break;
        case dsp::InsertPointId::MST_01:
            if (index != 0) return control::ErrorCode::InvalidArgument;
            slot = &master_strip_.pre_insert_stereo();
            break;
        case dsp::InsertPointId::MST_02:
            if (index != 0) return control::ErrorCode::InvalidArgument;
            slot = &master_strip_.post_insert_stereo();
            break;
        case dsp::InsertPointId::MED_01:
            if (index == 0) slot = &media_a_strip_.pre_insert_stereo();
            else if (index == 1) slot = &media_b_strip_.pre_insert_stereo();
            else return control::ErrorCode::InvalidArgument;
            break;
        case dsp::InsertPointId::MED_02:
            if (index == 0) slot = &media_a_strip_.post_insert_stereo();
            else if (index == 1) slot = &media_b_strip_.post_insert_stereo();
            else return control::ErrorCode::InvalidArgument;
            break;
        case dsp::InsertPointId::MON_01:
            if (index != 0) return control::ErrorCode::InvalidArgument;
            slot = &monitor_strip_.pre_insert_stereo();
            break;
        case dsp::InsertPointId::MON_02:
            if (index != 0) return control::ErrorCode::InvalidArgument;
            slot = &monitor_strip_.post_insert_stereo();
            break;
        case dsp::InsertPointId::MON_B_01:
            if (index != 0) return control::ErrorCode::InvalidArgument;
            slot = &monitor_b_strip_.pre_insert_stereo();
            break;
        case dsp::InsertPointId::MON_B_02:
            if (index != 0) return control::ErrorCode::InvalidArgument;
            slot = &monitor_b_strip_.post_insert_stereo();
            break;
        default:
            return control::ErrorCode::InvalidArgument;
    }

    slot->fn = fn;
    slot->ctx = ctx;
    slot->latency_samples = latency_samples;
    slot->enabled = (fn != nullptr);
    recompute_stage_pdc();
    return control::ErrorCode::Ok;
}

control::ErrorCode MixerEngine::attach_sum_enc(uint32_t src_idx,
                                               dsp::SumEncFn fn,
                                               void* ctx,
                                               uint32_t latency_samples) noexcept {
    if (!initialized_) return control::ErrorCode::NotInitialized;
    if (latency_samples > 0) return control::ErrorCode::LatencyNotAllowed;
    if (src_idx >= matrix::layout::kNumSrc) return control::ErrorCode::InvalidArgument;
    matrix_.set_sum_enc_slot(src_idx, fn, ctx);
    return control::ErrorCode::Ok;
}

control::ErrorCode MixerEngine::attach_sum_dec(uint32_t dst_idx,
                                               dsp::SumDecFn fn,
                                               void* ctx,
                                               uint32_t latency_samples) noexcept {
    if (!initialized_) return control::ErrorCode::NotInitialized;
    if (latency_samples > 0) return control::ErrorCode::LatencyNotAllowed;
    if (dst_idx >= matrix_.dst_count()) return control::ErrorCode::InvalidArgument;
    matrix_.set_sum_dec_slot(dst_idx, fn, ctx);
    return control::ErrorCode::Ok;
}

control::ErrorCode MixerEngine::detach_insert(dsp::InsertPointId id, uint32_t index) noexcept {
    if (!initialized_) return control::ErrorCode::NotInitialized;
    switch (id) {
        case dsp::InsertPointId::CH_01:
        case dsp::InsertPointId::CH_02:
        case dsp::InsertPointId::CH_03:
        case dsp::InsertPointId::CH_04:
        case dsp::InsertPointId::CH_05:
        case dsp::InsertPointId::CH_06:
        case dsp::InsertPointId::AUX_01:
        case dsp::InsertPointId::AUX_02:
        case dsp::InsertPointId::TB_01:
        case dsp::InsertPointId::MON_CH_01:
        case dsp::InsertPointId::MON_CH_02:
        case dsp::InsertPointId::MON_CH_03:
        case dsp::InsertPointId::MON_CH_04:
        case dsp::InsertPointId::MON_CH_05:
        case dsp::InsertPointId::MON_CH_06:
        case dsp::InsertPointId::TB_B_01:
            return attach_mono_insert(id, index, nullptr, nullptr, 0);
        case dsp::InsertPointId::SUM_01:
            return attach_sum_enc(index, nullptr, nullptr, 0);
        case dsp::InsertPointId::SUM_02:
            return attach_sum_dec(index, nullptr, nullptr, 0);
        default:
            return attach_stereo_insert(id, index, nullptr, nullptr, 0);
    }
}

bool MixerEngine::start_workers() noexcept {
    return cfg_.dual_core ? worker_.start(cfg_.worker_core, cfg_.worker_fifo_prio) : true;
}

void MixerEngine::stop_workers() noexcept {
    worker_.stop();
}

bool MixerEngine::start_recording(const std::string& path) noexcept {
    return recorder_.start(path, cfg_.io_core);
}

void MixerEngine::stop_recording() noexcept {
    recorder_.stop();
}

bool MixerEngine::open_vsc(const std::string& path, bool auto_heal) noexcept {
    return vsc_player_.open(path, cfg_.io_core, auto_heal);
}

void MixerEngine::set_vsc_channel(uint32_t ch, bool playback) noexcept {
    if (ch >= kNumChannels) return;
    auto& sc = scene_staging_.staging();
    sc.ch[ch].vsc_playback = playback;
    sc.ramp_samples = vsc_ramp_samples_.load(std::memory_order_relaxed);
    scene_staging_.commit(false);
}

void MixerEngine::set_vsc_all(bool playback) noexcept {
    auto& sc = scene_staging_.staging();
    for (uint32_t ch = 0; ch < kNumChannels; ++ch) {
        sc.ch[ch].vsc_playback = playback;
    }
    sc.ramp_samples = vsc_ramp_samples_.load(std::memory_order_relaxed);
    scene_staging_.commit(false);
}

void MixerEngine::set_vsc_ramp_samples(uint32_t samples) noexcept {
    if (samples < control::kMinSceneRampSamples) samples = control::kMinSceneRampSamples;
    if (samples > control::kMaxSceneRampSamples) samples = control::kMaxSceneRampSamples;
    vsc_ramp_samples_.store(samples, std::memory_order_relaxed);
}

void MixerEngine::set_mode(control::EngineMode m) noexcept {
    mode_.store(m, std::memory_order_release);
}

control::ErrorCode MixerEngine::set_tier_channels(uint8_t ch_tier) noexcept {
    if (mode_.load(std::memory_order_acquire) != control::EngineMode::CONFIG) {
        return control::ErrorCode::LockedInShowMode;
    }
    if (ch_tier != 8 && ch_tier != 16 && ch_tier != 24 &&
        ch_tier != 32 && ch_tier != 40 && ch_tier != 48) {
        return control::ErrorCode::InvalidArgument;
    }
    active_tier_ch_.store(ch_tier, std::memory_order_release);
    return control::ErrorCode::Ok;
}

control::ErrorCode MixerEngine::set_bus_active(uint32_t bus_kind, uint32_t bus_idx, bool active) noexcept {
    if (mode_.load(std::memory_order_acquire) != control::EngineMode::CONFIG) {
        return control::ErrorCode::LockedInShowMode;
    }
    auto& sc = scene_staging_.staging();
    // bus_kind: 0=Aux, 1=Group, 2=Matrix
    if (bus_kind == 0 && bus_idx < kNumAux) {
        sc.aux[bus_idx].active = active;
    } else if (bus_kind == 1 && bus_idx < kNumGroups) {
        sc.grp[bus_idx].active = active;
    } else if (bus_kind == 2 && bus_idx < kNumMatrix) {
        sc.mtx[bus_idx].active = active;
    } else {
        return control::ErrorCode::InvalidArgument;
    }
    scene_staging_.commit(false);
    return control::ErrorCode::Ok;
}

control::ErrorCode MixerEngine::reconfigure_sample_rate(uint32_t sample_rate) noexcept {
    if (mode_.load(std::memory_order_acquire) != control::EngineMode::CONFIG) {
        return control::ErrorCode::LockedInShowMode;
    }
    if (sample_rate != 44100 && sample_rate != 48000 && sample_rate != 88200 && sample_rate != 96000) {
        return control::ErrorCode::InvalidArgument;
    }
    cfg_.sample_rate = sample_rate;
    for (uint32_t f = 0; f < kNumFx; ++f) {
        net_inserts_[f].configure(sample_rate, 5, 16);
    }
    return control::ErrorCode::Ok;
}

void MixerEngine::apply_scene_rt(const control::ConsoleScene& sc) noexcept {
    const uint32_t ramp = sc.ramp_samples;
    ch_stereo_link_rt_ = sc.ch_stereo_link;
    aux_stereo_link_rt_ = sc.aux_stereo_link;
    active_scene_gen_ = sc.generation;
    console_mode_rt_ = sc.console_mode;
    fx_mon_mask_rt_ = sc.fx_mon_mask;
    aux_mon_mask_rt_ = sc.aux_mon_mask;
    update_fx_mon_main_mask();
    monitor_b_active_rt_ = sc.monitor_b_active;
    talkback_b_active_rt_ = sc.talkback_b.active;
    intercom_foh_to_mon_rt_ = sc.intercom_foh_to_mon;
    intercom_mon_to_foh_rt_ = sc.intercom_mon_to_foh;

    const uint64_t clone_req = pending_mon_clone_mask_.exchange(0, std::memory_order_acq_rel);

    for (uint32_t c = 0; c < kNumChannels; ++c) {
        const auto& cc = sc.ch[c];
        strips_[c].apply_targets(
            cc.trim_gain, cc.polarity_invert, sc.eff_ch_gain[c],
            cc.pan, cc.solo_pfl, cc.solo_afl,
            cc.order, cc.hpf_lpf, sc.global_pan_law, ramp);

        if (__builtin_expect(!(cc.gate_sc == prev_foh_gate_sc_[c]), 0)) {
            strips_[c].set_gate_sidechain(cc.gate_sc, ramp);
            prev_foh_gate_sc_[c] = cc.gate_sc;
        }
        if (__builtin_expect(!(cc.comp_sc == prev_foh_comp_sc_[c]), 0)) {
            strips_[c].set_comp_sidechain(cc.comp_sc, ramp);
            prev_foh_comp_sc_[c] = cc.comp_sc;
        }

        if (__builtin_expect(!(cc.dsp == prev_foh_dsp_[c]), 0)) {
            if (!(cc.dsp.gate == prev_foh_dsp_[c].gate)) {
                const auto& g = cc.dsp.gate;
                strips_[c].set_gate(g.open_db, g.close_db, g.reduction_db,
                                    g.attack_ms, g.hold_ms, g.release_ms);
            }
            if (!(cc.dsp.comp == prev_foh_dsp_[c].comp)) {
                const auto& k = cc.dsp.comp;
                strips_[c].set_comp(k.thresh_db, k.knee_db, k.ratio,
                                    k.attack_ms, k.release_ms, k.hold_ms);
            }
            for (uint32_t b = 0; b < 8; ++b) {
                if (!(cc.dsp.eq[b] == prev_foh_dsp_[c].eq[b])) {
                    const auto& e = cc.dsp.eq[b];
                    strips_[c].set_eq_band(
                        b,
                        {static_cast<dsp::SvfMode>(e.mode), e.slope, e.freq, e.gain_db, e.q, e.enabled},
                        ramp);
                }
            }
            prev_foh_dsp_[c] = cc.dsp;
        }

        const uint64_t bit = 1ULL << c;
        const bool was_split = (mon_split_mask_rt_ & bit) != 0ULL;
        const bool now_split = cc.mon_split_enabled;
        aux_tap_rt_[c] = cc.aux_tap;
        slave_tap_rt_[c] = cc.slave_tap;

        if (now_split && !was_split) {
            // Atomic zero-click Clone FOH -> MON with 5-10 ms crossfade
            mon_strips_[c].clone_dsp_from(strips_[c], 0);
            if (!(cc.mon.gate_sc == control::GateSidechainConfig{})) {
                mon_strips_[c].set_gate_sidechain(cc.mon.gate_sc, 0);
            }
            if (!(cc.mon.comp_sc == control::CompSidechainConfig{})) {
                mon_strips_[c].set_comp_sidechain(cc.mon.comp_sc, 0);
            }
            mon_strips_[c].set_gain(sc.eff_ch_mon_gain[c], 0);
            mon_strips_[c].set_mute(sc.eff_ch_mon_gain[c] == 0.0f, 0);
            mon_strips_[c].set_solo(cc.mon.solo_pfl, false);
            prev_mon_cfg_[c] = cc.mon;
            mon_split_mask_rt_ |= bit;
            mon_active_mask_rt_ |= bit;
            split_xfade_tgt_[c] = 1.0f;
            split_xfade_step_[c] = (1.0f - split_xfade_cur_[c]) / static_cast<float>(ramp);
            split_xfade_rem_[c] = ramp;
        } else if (!now_split && was_split) {
            mon_split_mask_rt_ &= ~bit;
            split_xfade_tgt_[c] = 0.0f;
            split_xfade_step_[c] = -split_xfade_cur_[c] / static_cast<float>(ramp);
            split_xfade_rem_[c] = ramp;
        } else if (now_split) {
            const bool explicit_clone = (clone_req & bit) != 0ULL;
            if (explicit_clone) {
                mon_strips_[c].clone_dsp_from(strips_[c], ramp);
                prev_mon_cfg_[c] = cc.mon;
            }
            const bool dsp_changed =
                (cc.mon.trim_gain != prev_mon_cfg_[c].trim_gain) ||
                (cc.mon.polarity_invert != prev_mon_cfg_[c].polarity_invert) ||
                (cc.mon.order != prev_mon_cfg_[c].order) ||
                !(cc.mon.hpf_lpf == prev_mon_cfg_[c].hpf_lpf) ||
                !(cc.mon.dsp == prev_mon_cfg_[c].dsp) ||
                !(cc.mon.gate_sc == prev_mon_cfg_[c].gate_sc) ||
                !(cc.mon.comp_sc == prev_mon_cfg_[c].comp_sc);
            if (!explicit_clone && dsp_changed) {
                mon_strips_[c].apply_targets(
                    cc.mon.trim_gain, cc.mon.polarity_invert, sc.eff_ch_mon_gain[c],
                    0.0f, cc.mon.solo_pfl, false,
                    cc.mon.order, cc.mon.hpf_lpf, sc.global_pan_law, ramp);
                if (!(cc.mon.dsp.gate == prev_mon_cfg_[c].dsp.gate)) {
                    const auto& g = cc.mon.dsp.gate;
                    mon_strips_[c].set_gate(g.open_db, g.close_db, g.reduction_db,
                                            g.attack_ms, g.hold_ms, g.release_ms);
                }
                if (!(cc.mon.dsp.comp == prev_mon_cfg_[c].dsp.comp)) {
                    const auto& k = cc.mon.dsp.comp;
                    mon_strips_[c].set_comp(k.thresh_db, k.knee_db, k.ratio,
                                            k.attack_ms, k.release_ms, k.hold_ms);
                }
                for (uint32_t b = 0; b < 8; ++b) {
                    if (!(cc.mon.dsp.eq[b] == prev_mon_cfg_[c].dsp.eq[b])) {
                        const auto& e = cc.mon.dsp.eq[b];
                        mon_strips_[c].set_eq_band(
                            b,
                            {static_cast<dsp::SvfMode>(e.mode), e.slope, e.freq, e.gain_db, e.q, e.enabled},
                            ramp);
                    }
                }
                if (!(cc.mon.gate_sc == prev_mon_cfg_[c].gate_sc)) {
                    mon_strips_[c].set_gate_sidechain(cc.mon.gate_sc, ramp);
                }
                if (!(cc.mon.comp_sc == prev_mon_cfg_[c].comp_sc)) {
                    mon_strips_[c].set_comp_sidechain(cc.mon.comp_sc, ramp);
                }
                prev_mon_cfg_[c] = cc.mon;
            } else {
                // Keep cloned EQ/HPF/trim/polarity/order untouched; update MON gain & solo.
                mon_strips_[c].set_gain(sc.eff_ch_mon_gain[c], ramp);
                mon_strips_[c].set_mute(sc.eff_ch_mon_gain[c] == 0.0f, ramp);
                mon_strips_[c].set_solo(cc.mon.solo_pfl, false);
            }
        } else if ((clone_req & bit) != 0ULL) {
            mon_strips_[c].clone_dsp_from(strips_[c], 0);
            prev_mon_cfg_[c] = cc.mon;
        }

        const float vsc_t = cc.vsc_playback ? 1.0f : 0.0f;
        if (vsc_t != vsc_tgt_[c]) {
            const uint32_t vr = vsc_ramp_samples_.load(std::memory_order_relaxed);
            vsc_tgt_[c] = vsc_t;
            vsc_step_[c] = (vsc_t - vsc_cur_[c]) / static_cast<float>(vr);
            vsc_rem_[c] = vr;
        }
    }

    for (uint32_t i = 0; i < kNumAux; ++i) {
        aux_strips_[i].set_active(sc.aux[i].active);
        aux_strips_[i].set_limiter(sc.aux[i].limiter_enabled);
        aux_strips_[i].apply_targets(
            sc.aux[i].trim_gain, sc.eff_aux_gain[i], sc.aux[i].pan,
            false, sc.aux[i].solo_pfl, sc.aux[i].solo_afl, ramp);
    }
    for (uint32_t i = 0; i < kNumGroups; ++i) {
        grp_strips_[i].set_active(sc.grp[i].active);
        grp_strips_[i].set_limiter(sc.grp[i].limiter_enabled);
        grp_strips_[i].apply_targets(
            sc.grp[i].trim_gain, sc.eff_grp_gain[i], sc.grp[i].pan,
            false, sc.grp[i].solo_pfl, sc.grp[i].solo_afl, ramp);
    }
    for (uint32_t i = 0; i < kNumMatrix; ++i) {
        mtx_strips_[i].set_active(sc.mtx[i].active);
        mtx_strips_[i].set_limiter(sc.mtx[i].limiter_enabled);
        mtx_strips_[i].apply_targets(
            sc.mtx[i].trim_gain, sc.eff_mtx_gain[i], sc.mtx[i].pan,
            false, sc.mtx[i].solo_pfl, sc.mtx[i].solo_afl, ramp);
    }

    main_strip_.apply_targets(
        sc.main_mix.trim_gain, sc.eff_main_gain, sc.main_mix.pan,
        false, sc.main_mix.solo_pfl, sc.main_mix.solo_afl, ramp);
    master_strip_.set_limiter(sc.master.limiter_enabled);
    master_strip_.apply_targets(
        sc.master.trim_gain, sc.eff_master_gain, sc.master.pan,
        false, false, false, ramp);
    media_a_strip_.apply_targets(
        sc.media_a.trim_gain, sc.eff_media_a_gain, sc.media_a.pan,
        false, sc.media_a.solo_pfl, sc.media_a.solo_afl, ramp);
    media_b_strip_.apply_targets(
        sc.media_b.trim_gain, sc.eff_media_b_gain, sc.media_b.pan,
        false, sc.media_b.solo_pfl, sc.media_b.solo_afl, ramp);
    talkback_strip_.apply_targets(
        sc.talkback.trim_gain, sc.eff_talkback_gain, 0.0f,
        false, false, false, ramp);
    talkback_b_strip_.set_active(sc.talkback_b.active);
    talkback_b_strip_.apply_targets(
        sc.talkback_b.trim_gain, sc.eff_talkback_b_gain, 0.0f,
        false, false, false, ramp);
    monitor_strip_.apply_targets(
        1.0f, sc.eff_monitor_gain, 0.0f, false, false, false, ramp);
    monitor_b_strip_.set_active(sc.monitor_b_active);
    monitor_b_strip_.apply_targets(
        1.0f, sc.eff_monitor_b_gain, 0.0f, false, false, false, ramp);

    recompute_sc_masks();
    apply_fx_tempo_rt(sc);

    if (sc.apply_matrix && sc.matrix_send_count > 0) {
        matrix_.apply_target_gains(sc.matrix_gains, sc.matrix_send_count, ramp);
    }
}

void MixerEngine::recompute_sc_masks() noexcept {
    uint64_t pre_ch = 0, post_ch = 0;
    uint8_t pre_med = 0, post_med = 0, post_fx = 0;
    uint16_t post_aux = 0, post_grp = 0;
    bool any_listen = false;
    bool any_xfade = false;

    auto mark_src = [&](uint8_t src, control::ScTapMode tap) noexcept {
        if (src == control::kScSrcInternal) return;
        if (src >= control::kScSrcChBase && src < control::kScSrcChBase + kNumChannels) {
            const uint32_t idx = src - control::kScSrcChBase;
            if (tap == control::ScTapMode::PreDsp) pre_ch |= (1ULL << idx);
            else post_ch |= (1ULL << idx);
        } else if (src >= control::kScSrcGrpBase && src < control::kScSrcGrpBase + kNumGroups) {
            post_grp |= static_cast<uint16_t>(1u << (src - control::kScSrcGrpBase));
        } else if (src >= control::kScSrcAuxBase && src < control::kScSrcAuxBase + kNumAux) {
            post_aux |= static_cast<uint16_t>(1u << (src - control::kScSrcAuxBase));
        } else if (src >= control::kScSrcFxBase && src < control::kScSrcFxBase + kNumFx) {
            post_fx |= static_cast<uint8_t>(1u << (src - control::kScSrcFxBase));
        } else if (src == control::kScSrcMediaA) {
            if (tap == control::ScTapMode::PreDsp) pre_med |= 0x1u;
            else post_med |= 0x1u;
        } else if (src == control::kScSrcMediaB) {
            if (tap == control::ScTapMode::PreDsp) pre_med |= 0x2u;
            else post_med |= 0x2u;
        }
    };

    auto scan_strip = [&](const dsp::ChannelStrip& st) noexcept {
        const auto& gs = st.gate_sidechain();
        const auto& cs = st.comp_sidechain();
        mark_src(gs.source, gs.tap);
        mark_src(cs.source, cs.tap);
        if (st.gate_sc_xfading()) {
            any_xfade = true;
            mark_src(st.gate_sc_prev_source(), st.gate_sc_prev_tap());
        }
        if (st.comp_sc_xfading()) {
            any_xfade = true;
            mark_src(st.comp_sc_prev_source(), st.comp_sc_prev_tap());
        }
        if (st.sc_listen_active()) {
            any_listen = true;
        }
    };

    for (uint32_t c = 0; c < kNumChannels; ++c) {
        scan_strip(strips_[c]);
        if (__builtin_expect((mon_active_mask_rt_ & (1ULL << c)) != 0ULL, 0)) {
            scan_strip(mon_strips_[c]);
        }
    }

    sc_pre_ch_mask_ = pre_ch;
    sc_pre_media_mask_ = pre_med;
    sc_post_ch_mask_ = post_ch;
    sc_post_aux_mask_ = post_aux;
    sc_post_grp_mask_ = post_grp;
    sc_post_fx_mask_ = post_fx;
    sc_post_media_mask_ = post_med;
    sc_any_post_active_ = (post_ch != 0ULL || post_aux != 0u || post_grp != 0u ||
                           post_fx != 0u || post_med != 0u);
    sc_any_listen_active_ = any_listen;
    sc_any_xfading_ = any_xfade;
}

const float* MixerEngine::resolve_sc_ptr(uint8_t source, control::ScTapMode tap) const noexcept {
    if (source == control::kScSrcInternal) return nullptr;
    if (source >= control::kScSrcChBase && source < control::kScSrcChBase + kNumChannels) {
        const uint32_t idx = source - control::kScSrcChBase;
        return (tap == control::ScTapMode::PreDsp) ? sc_pre_ch_[idx] : sc_prev_ch_[idx];
    }
    if (source >= control::kScSrcGrpBase && source < control::kScSrcGrpBase + kNumGroups) {
        return sc_prev_grp_[source - control::kScSrcGrpBase];
    }
    if (source >= control::kScSrcAuxBase && source < control::kScSrcAuxBase + kNumAux) {
        return sc_prev_aux_[source - control::kScSrcAuxBase];
    }
    if (source >= control::kScSrcFxBase && source < control::kScSrcFxBase + kNumFx) {
        return sc_prev_fx_[source - control::kScSrcFxBase];
    }
    if (source == control::kScSrcMediaA) {
        return (tap == control::ScTapMode::PreDsp) ? sc_pre_media_[0] : sc_prev_media_[0];
    }
    if (source == control::kScSrcMediaB) {
        return (tap == control::ScTapMode::PreDsp) ? sc_pre_media_[1] : sc_prev_media_[1];
    }
    return nullptr;
}

void MixerEngine::prepare_sc_pre_taps(const backend::ProcessBuffers& bufs, uint32_t nframes) noexcept {
    const bool has_vsc = vsc_player_.is_playing();
    uint64_t m = sc_pre_ch_mask_;
    while (m != 0ULL) {
        const uint32_t c = static_cast<uint32_t>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        const float* live = bufs.ch_in[c] ? bufs.ch_in[c] : silence_buf_;
        const float* src = live;
        if (has_vsc || vsc_cur_[c] > 0.0f || vsc_rem_[c] > 0) {
            mix_vsc_input(c, live, ch_mix_in_[c], nframes);
            pre_vsc_mixed_mask_ |= (1ULL << c);
            src = ch_mix_in_[c];
        }
        const float tg = strips_[c].current_trim() * strips_[c].polarity();
        for (uint32_t i = 0; i < nframes; ++i) {
            sc_pre_ch_[c][i] = src[i] * tg;
        }
    }
    if (sc_pre_media_mask_ & 0x1u) {
        const float* l = bufs.media_a_in[0] ? bufs.media_a_in[0] : silence_buf_;
        const float* r = bufs.media_a_in[1] ? bufs.media_a_in[1] : silence_buf_;
        for (uint32_t i = 0; i < nframes; ++i) sc_pre_media_[0][i] = 0.5f * (l[i] + r[i]);
    }
    if (sc_pre_media_mask_ & 0x2u) {
        const float* l = bufs.media_b_in[0] ? bufs.media_b_in[0] : silence_buf_;
        const float* r = bufs.media_b_in[1] ? bufs.media_b_in[1] : silence_buf_;
        for (uint32_t i = 0; i < nframes; ++i) sc_pre_media_[1][i] = 0.5f * (l[i] + r[i]);
    }
}

void MixerEngine::capture_sc_post_taps(uint32_t nframes) noexcept {
    uint64_t cm = sc_post_ch_mask_;
    while (cm != 0ULL) {
        const uint32_t c = static_cast<uint32_t>(__builtin_ctzll(cm));
        cm &= (cm - 1ULL);
        std::memcpy(sc_prev_ch_[c], ch_post_[c], sizeof(float) * nframes);
    }
    uint32_t am = sc_post_aux_mask_;
    while (am != 0u) {
        const uint32_t a = static_cast<uint32_t>(__builtin_ctz(am));
        am &= (am - 1u);
        std::memcpy(sc_prev_aux_[a], aux_post_[a], sizeof(float) * nframes);
    }
    uint32_t gm = sc_post_grp_mask_;
    while (gm != 0u) {
        const uint32_t g = static_cast<uint32_t>(__builtin_ctz(gm));
        gm &= (gm - 1u);
        for (uint32_t i = 0; i < nframes; ++i) {
            sc_prev_grp_[g][i] = 0.5f * (grp_post_[g * 2][i] + grp_post_[g * 2 + 1][i]);
        }
    }
    uint32_t fm = sc_post_fx_mask_;
    while (fm != 0u) {
        const uint32_t f = static_cast<uint32_t>(__builtin_ctz(fm));
        fm &= (fm - 1u);
        for (uint32_t i = 0; i < nframes; ++i) {
            sc_prev_fx_[f][i] = 0.5f * (fx_out_[f * 2][i] + fx_out_[f * 2 + 1][i]);
        }
    }
    if (sc_post_media_mask_ & 0x1u) {
        for (uint32_t i = 0; i < nframes; ++i) {
            sc_prev_media_[0][i] = 0.5f * (media_a_post_[0][i] + media_a_post_[1][i]);
        }
    }
    if (sc_post_media_mask_ & 0x2u) {
        for (uint32_t i = 0; i < nframes; ++i) {
            sc_prev_media_[1][i] = 0.5f * (media_b_post_[0][i] + media_b_post_[1][i]);
        }
    }
}

void MixerEngine::apply_fx_tempo_rt(const control::ConsoleScene& sc) noexcept {
    // Slot 3 is the Stereo Ping-Pong Delay.
    const auto& cfg = sc.fx_tempo[3];
    const float bpm = std::clamp(sc.global_bpm, 30.0f, 300.0f);
    if (!(cfg == prev_fx_delay_cfg_) || (cfg.tempo_sync && bpm != prev_global_bpm_)) {
        float ms = cfg.delay_ms;
        if (cfg.tempo_sync) {
            ms = (60000.0f / bpm) * control::fx_subdiv_multiplier(cfg.subdiv);
        }
        fx_rack_.set_delay_params(ms, ms, cfg.feedback, false);
        prev_fx_delay_cfg_ = cfg;
        prev_global_bpm_ = bpm;
    }
}

void MixerEngine::mix_vsc_input(uint32_t ch, const float* live, float* dst, uint32_t nframes) noexcept {
    if (vsc_rem_[ch] == 0) {
        const float m = vsc_cur_[ch];
        if (m == 0.0f) {
            std::memcpy(dst, live, sizeof(float) * nframes);
        } else if (m == 1.0f) {
            std::memcpy(dst, vsc_buf_[ch], sizeof(float) * nframes);
        } else {
            const float inv = 1.0f - m;
            for (uint32_t i = 0; i < nframes; ++i) {
                dst[i] = inv * live[i] + m * vsc_buf_[ch][i];
            }
        }
        return;
    }

    float m = vsc_cur_[ch];
    const float step = vsc_step_[ch];
    uint32_t rem = vsc_rem_[ch];
    for (uint32_t i = 0; i < nframes; ++i) {
        if (rem > 0) {
            m += step;
            --rem;
            if (rem == 0) m = vsc_tgt_[ch];
        }
        dst[i] = (1.0f - m) * live[i] + m * vsc_buf_[ch][i];
    }
    vsc_cur_[ch] = m;
    vsc_rem_[ch] = rem;
    if (rem == 0) vsc_step_[ch] = 0.0f;
}

void MixerEngine::run_split_xfade_channel(uint32_t ch, const float* foh_aux_src, uint32_t nframes) noexcept {
    using namespace matrix::layout;
    float m = split_xfade_cur_[ch];
    const float step = split_xfade_step_[ch];
    uint32_t rem = split_xfade_rem_[ch];
    const float* mon_src = ch_mon_post_[ch];
    float* dst = ch_aux_blend_[ch];
    for (uint32_t i = 0; i < nframes; ++i) {
        if (rem > 0) {
            m += step;
            --rem;
            if (rem == 0) m = split_xfade_tgt_[ch];
        }
        dst[i] = (1.0f - m) * foh_aux_src[i] + m * mon_src[i];
    }
    split_xfade_cur_[ch] = m;
    split_xfade_rem_[ch] = rem;
    if (rem == 0) {
        split_xfade_step_[ch] = 0.0f;
        if (m <= 0.0f) {
            // Split fully faded out -> park MON shadow strip back to 0% CPU.
            mon_active_mask_rt_ &= ~(1ULL << ch);
            matrix_src_ptrs_aux_[kSrcChPostBase + ch] = foh_aux_src;
            matrix_src_ptrs_fx_mon_[kSrcChPostBase + ch] = foh_aux_src;
            return;
        }
    }
    matrix_src_ptrs_aux_[kSrcChPostBase + ch] = dst;
    matrix_src_ptrs_fx_mon_[kSrcChPostBase + ch] = dst;
}

void MixerEngine::run_stage1_range(uint32_t pair_begin, uint32_t pair_end, uint32_t nframes) noexcept {
    using namespace matrix::layout;
    const bool has_vsc = vsc_player_.is_playing();
    const uint32_t link_mask = ch_stereo_link_rt_;
    const uint64_t mon_active = mon_active_mask_rt_;

    for (uint32_t p = pair_begin; p < pair_end; ++p) {
        const uint32_t l = p * 2;
        const uint32_t r = l + 1;
        const float* live_l = (cur_bufs_ && cur_bufs_->ch_in[l]) ? cur_bufs_->ch_in[l] : silence_buf_;
        const float* live_r = (cur_bufs_ && cur_bufs_->ch_in[r]) ? cur_bufs_->ch_in[r] : silence_buf_;

        const float* in_l = live_l;
        const float* in_r = live_r;
        if (__builtin_expect((pre_vsc_mixed_mask_ & (1ULL << l)) != 0ULL, 0)) {
            in_l = ch_mix_in_[l];
        } else if (has_vsc || vsc_cur_[l] > 0.0f || vsc_rem_[l] > 0) {
            mix_vsc_input(l, live_l, ch_mix_in_[l], nframes);
            in_l = ch_mix_in_[l];
        }
        if (__builtin_expect((pre_vsc_mixed_mask_ & (1ULL << r)) != 0ULL, 0)) {
            in_r = ch_mix_in_[r];
        } else if (has_vsc || vsc_cur_[r] > 0.0f || vsc_rem_[r] > 0) {
            mix_vsc_input(r, live_r, ch_mix_in_[r], nframes);
            in_r = ch_mix_in_[r];
        }

        const bool pre_ins_l = (aux_tap_rt_[l] == control::AuxTapPoint::PreInsert);
        const bool pre_ins_r = (aux_tap_rt_[r] == control::AuxTapPoint::PreInsert);
        float* tap_l = __builtin_expect(pre_ins_l, 0) ? ch_pre_ins_[l] : nullptr;
        float* tap_r = __builtin_expect(pre_ins_r, 0) ? ch_pre_ins_[r] : nullptr;

        float* stap_l = (cur_bufs_ && l < cur_bufs_->slave_tap_count) ? cur_bufs_->slave_tap_out[l] : nullptr;
        float* stap_r = (cur_bufs_ && r < cur_bufs_->slave_tap_count) ? cur_bufs_->slave_tap_out[r] : nullptr;
        const bool post_fx_l = (slave_tap_rt_[l] == control::SlaveTapPoint::PostInstrumentFx);
        const bool post_fx_r = (slave_tap_rt_[r] == control::SlaveTapPoint::PostInstrumentFx);

        auto build_sc = [&](const dsp::ChannelStrip& st, float* listen_buf) noexcept -> dsp::ChannelStrip::SidechainInputs {
            dsp::ChannelStrip::SidechainInputs si{};
            const auto& gs = st.gate_sidechain();
            const auto& cs = st.comp_sidechain();
            si.gate_cur = resolve_sc_ptr(gs.source, gs.tap);
            if (st.gate_sc_xfading()) {
                si.gate_prev = resolve_sc_ptr(st.gate_sc_prev_source(), st.gate_sc_prev_tap());
            }
            si.comp_cur = resolve_sc_ptr(cs.source, cs.tap);
            if (st.comp_sc_xfading()) {
                si.comp_prev = resolve_sc_ptr(st.comp_sc_prev_source(), st.comp_sc_prev_tap());
            }
            if (st.sc_listen_active()) {
                si.out_listen = listen_buf;
            }
            return si;
        };

        const bool sc_l = __builtin_expect(strips_[l].gate_sc_any_active() || strips_[l].comp_sc_any_active(), 0);
        const bool sc_r = __builtin_expect(strips_[r].gate_sc_any_active() || strips_[r].comp_sc_any_active(), 0);

        if ((link_mask & (1u << p)) != 0) {
            dsp::ChannelStrip::SidechainInputs si_l{};
            const dsp::ChannelStrip::SidechainInputs* p_si = nullptr;
            if (sc_l) {
                si_l = build_sc(strips_[l], ch_sc_listen_[l]);
                p_si = &si_l;
            }
            dsp::ChannelStrip::process_stereo_linked(
                strips_[l], strips_[r], in_l, in_r,
                ch_pre_[l], ch_pre_[r], ch_post_[l], ch_post_[r], nframes,
                tap_l, tap_r, stap_l, stap_r, post_fx_l, post_fx_r, p_si);
        } else {
            if (sc_l) {
                const auto si = build_sc(strips_[l], ch_sc_listen_[l]);
                strips_[l].process_pre_post(in_l, ch_pre_[l], ch_post_[l], nframes, tap_l, stap_l, post_fx_l, &si);
            } else {
                strips_[l].process_pre_post(in_l, ch_pre_[l], ch_post_[l], nframes, tap_l, stap_l, post_fx_l);
            }
            if (sc_r) {
                const auto si = build_sc(strips_[r], ch_sc_listen_[r]);
                strips_[r].process_pre_post(in_r, ch_pre_[r], ch_post_[r], nframes, tap_r, stap_r, post_fx_r, &si);
            } else {
                strips_[r].process_pre_post(in_r, ch_pre_[r], ch_post_[r], nframes, tap_r, stap_r, post_fx_r);
            }
        }

        // Default zero-cost Aux/FX-MON pointers (FOH branch or PreInsert tap)
        const float* foh_aux_l = pre_ins_l ? ch_pre_ins_[l] : ch_post_[l];
        const float* foh_aux_r = pre_ins_r ? ch_pre_ins_[r] : ch_post_[r];

        const bool mon_l = __builtin_expect((mon_active & (1ULL << l)) != 0ULL, 0);
        const bool mon_r = __builtin_expect((mon_active & (1ULL << r)) != 0ULL, 0);

        if (__builtin_expect(!mon_l && !mon_r, 1)) {
            matrix_src_ptrs_aux_[kSrcChPostBase + l] = foh_aux_l;
            matrix_src_ptrs_aux_[kSrcChPostBase + r] = foh_aux_r;
            matrix_src_ptrs_fx_mon_[kSrcChPostBase + l] = foh_aux_l;
            matrix_src_ptrs_fx_mon_[kSrcChPostBase + r] = foh_aux_r;
            continue;
        }

        const bool msc_l = mon_l && (mon_strips_[l].gate_sc_any_active() || mon_strips_[l].comp_sc_any_active());
        const bool msc_r = mon_r && (mon_strips_[r].gate_sc_any_active() || mon_strips_[r].comp_sc_any_active());
        if (mon_l && mon_r && (link_mask & (1u << p)) != 0) {
            dsp::ChannelStrip::SidechainInputs si_m{};
            const dsp::ChannelStrip::SidechainInputs* p_sim = nullptr;
            if (msc_l) {
                si_m = build_sc(mon_strips_[l], ch_mon_sc_listen_[l]);
                p_sim = &si_m;
            }
            dsp::ChannelStrip::process_stereo_linked(
                mon_strips_[l], mon_strips_[r], in_l, in_r,
                ch_mon_pre_[l], ch_mon_pre_[r], ch_mon_post_[l], ch_mon_post_[r], nframes,
                nullptr, nullptr, nullptr, nullptr, false, false, p_sim);
        } else {
            if (mon_l) {
                if (msc_l) {
                    const auto si = build_sc(mon_strips_[l], ch_mon_sc_listen_[l]);
                    mon_strips_[l].process_pre_post(in_l, ch_mon_pre_[l], ch_mon_post_[l], nframes, nullptr, nullptr, false, &si);
                } else {
                    mon_strips_[l].process_pre_post(in_l, ch_mon_pre_[l], ch_mon_post_[l], nframes);
                }
            }
            if (mon_r) {
                if (msc_r) {
                    const auto si = build_sc(mon_strips_[r], ch_mon_sc_listen_[r]);
                    mon_strips_[r].process_pre_post(in_r, ch_mon_pre_[r], ch_mon_post_[r], nframes, nullptr, nullptr, false, &si);
                } else {
                    mon_strips_[r].process_pre_post(in_r, ch_mon_pre_[r], ch_mon_post_[r], nframes);
                }
            }
        }

        if (mon_l) {
            if (split_xfade_rem_[l] > 0) {
                run_split_xfade_channel(l, foh_aux_l, nframes);
            } else {
                matrix_src_ptrs_aux_[kSrcChPostBase + l] = ch_mon_post_[l];
                matrix_src_ptrs_fx_mon_[kSrcChPostBase + l] = ch_mon_post_[l];
            }
        } else {
            matrix_src_ptrs_aux_[kSrcChPostBase + l] = foh_aux_l;
            matrix_src_ptrs_fx_mon_[kSrcChPostBase + l] = foh_aux_l;
        }

        if (mon_r) {
            if (split_xfade_rem_[r] > 0) {
                run_split_xfade_channel(r, foh_aux_r, nframes);
            } else {
                matrix_src_ptrs_aux_[kSrcChPostBase + r] = ch_mon_post_[r];
                matrix_src_ptrs_fx_mon_[kSrcChPostBase + r] = ch_mon_post_[r];
            }
        } else {
            matrix_src_ptrs_aux_[kSrcChPostBase + r] = foh_aux_r;
            matrix_src_ptrs_fx_mon_[kSrcChPostBase + r] = foh_aux_r;
        }
    }
}

void MixerEngine::run_system_inputs(uint32_t nframes) noexcept {
    const float* ma_l = (cur_bufs_ && cur_bufs_->media_a_in[0]) ? cur_bufs_->media_a_in[0] : silence_buf_;
    const float* ma_r = (cur_bufs_ && cur_bufs_->media_a_in[1]) ? cur_bufs_->media_a_in[1] : silence_buf_;
    media_a_strip_.process_stereo(ma_l, ma_r, media_a_post_[0], media_a_post_[1], nframes);

    const float* mb_l = (cur_bufs_ && cur_bufs_->media_b_in[0]) ? cur_bufs_->media_b_in[0] : silence_buf_;
    const float* mb_r = (cur_bufs_ && cur_bufs_->media_b_in[1]) ? cur_bufs_->media_b_in[1] : silence_buf_;
    media_b_strip_.process_stereo(mb_l, mb_r, media_b_post_[0], media_b_post_[1], nframes);

    const float* tb = (cur_bufs_ && cur_bufs_->talkback_in) ? cur_bufs_->talkback_in : silence_buf_;
    talkback_strip_.process_mono(tb, talkback_post_, nframes);

    if (__builtin_expect(talkback_b_active_rt_, 0)) {
        const float* tbb = (cur_bufs_ && cur_bufs_->talkback_b_in) ? cur_bufs_->talkback_b_in : silence_buf_;
        talkback_b_strip_.process_mono(tbb, talkback_b_post_, nframes);
    }
}

void MixerEngine::run_fx_range(uint32_t begin, uint32_t end, uint32_t nframes) noexcept {
    for (uint32_t f = begin; f < end; ++f) {
        fx_pre_insert_[f].invoke(fx_in_[f * 2], fx_in_[f * 2 + 1], nframes);
        fx_rack_.process_slot(
            f,
            fx_in_[f * 2], fx_in_[f * 2 + 1],
            fx_out_[f * 2], fx_out_[f * 2 + 1],
            nframes);
        if (__builtin_expect(net_inserts_[f].enabled.load(std::memory_order_relaxed), 0) &&
            cur_bufs_ && f < cur_bufs_->net_insert_count) {
            float* send_l = cur_bufs_->net_ins_send[f][0];
            float* send_r = cur_bufs_->net_ins_send[f][1];
            if (send_l && send_r) {
                std::memcpy(send_l, fx_in_[f * 2], nframes * sizeof(float));
                std::memcpy(send_r, fx_in_[f * 2 + 1], nframes * sizeof(float));
            }
            const bool pri_conn = (cur_bufs_->net_ins_pri_conn_mask & (1u << f)) != 0u;
            const bool stb_conn = (cur_bufs_->net_ins_stb_conn_mask & (1u << f)) != 0u;
            net_inserts_[f].primary_connected.store(pri_conn, std::memory_order_relaxed);
            net_inserts_[f].standby_connected.store(stb_conn, std::memory_order_relaxed);
            net_inserts_[f].process(
                fx_out_[f * 2], fx_out_[f * 2 + 1],
                cur_bufs_->net_ins_ret_pri[f][0], cur_bufs_->net_ins_ret_pri[f][1],
                cur_bufs_->net_ins_ret_stb[f][0], cur_bufs_->net_ins_ret_stb[f][1],
                fx_out_[f * 2], fx_out_[f * 2 + 1],
                nframes);
        }
        fx_post_insert_[f].invoke(fx_out_[f * 2], fx_out_[f * 2 + 1], nframes);
    }
}

void MixerEngine::worker_stage1(void* ctx, uint32_t nframes) noexcept {
    auto* self = static_cast<MixerEngine*>(ctx);
    // Worker handles channel pairs 12..23 (channels 24..47)
    self->run_stage1_range(12, kNumChannels / 2, nframes);
}

void MixerEngine::worker_stage2(void* ctx, uint32_t nframes) noexcept {
    auto* self = static_cast<MixerEngine*>(ctx);
    using namespace matrix::layout;
    // Worker (Core 3) handles Groups 0..15 + FX slots 4..7 (balanced vs Core 2 Aux 0..15 + FX 0..3)
    self->matrix_.pull_range(self->matrix_src_ptrs_, self->matrix_dst_ptrs_,
                             kDstGroupBase, kDstFxBase, nframes);
    for (uint32_t g = 0; g < kNumGroups; ++g) {
        self->grp_strips_[g].process_stereo(self->grp_in_[g * 2], self->grp_in_[g * 2 + 1],
                                            self->grp_post_[g * 2], self->grp_post_[g * 2 + 1], nframes);
    }
    if (__builtin_expect((self->fx_mon_mask_rt_ & 0xF0u) == 0u, 1)) {
        self->matrix_.pull_range(self->matrix_src_ptrs_, self->matrix_dst_ptrs_,
                                 kDstFxBase + 8, kDstFxBase + 16, nframes);
    } else {
        for (uint32_t f = 4; f < kNumFx; ++f) {
            const float* const* srcs = ((self->fx_mon_mask_rt_ & (1u << f)) != 0u)
                                           ? self->matrix_src_ptrs_fx_mon_
                                           : self->matrix_src_ptrs_;
            self->matrix_.pull_range(srcs, self->matrix_dst_ptrs_,
                                     kDstFxBase + f * 2, kDstFxBase + f * 2 + 2, nframes);
        }
    }
    self->run_fx_range(4, kNumFx, nframes);
}

void MixerEngine::update_output_safety_ramp(float target, uint32_t nframes) noexcept {
    if (target != safety_tgt_) {
        safety_tgt_ = target;
        safety_step_ = (target - safety_cur_) / static_cast<float>(kSafetyMuteRampSamples);
        safety_rem_ = kSafetyMuteRampSamples;
    }
    if (safety_rem_ == 0) {
        for (uint32_t i = 0; i < nframes; ++i) safety_buf_[i] = safety_cur_;
        output_silenced_.store(safety_cur_ == 0.0f, std::memory_order_release);
        return;
    }
    float g = safety_cur_;
    const float step = safety_step_;
    uint32_t rem = safety_rem_;
    for (uint32_t i = 0; i < nframes; ++i) {
        if (rem > 0) {
            g += step;
            --rem;
            if (rem == 0) g = safety_tgt_;
        }
        safety_buf_[i] = g;
    }
    safety_cur_ = g;
    safety_rem_ = rem;
    if (rem == 0) {
        safety_step_ = 0.0f;
        output_silenced_.store(safety_cur_ == 0.0f, std::memory_order_release);
    }
}

void MixerEngine::process_block(const backend::ProcessBuffers& bufs, uint32_t nframes) noexcept {
    if (!initialized_ || nframes == 0 || nframes > kMaxBlock) {
        return;
    }

    rt::enable_ftz_daz();
    cur_bufs_ = &bufs;

    // 0. Atomic scene commit consume (single block-boundary check, zero heap alloc)
    if (const auto* new_sc = scene_staging_.try_consume_rt()) {
        apply_scene_rt(*new_sc);
    }

    // 0b. Pull next Virtual Soundcheck block (wait-free; zeros on EOF/underrun)
    if (vsc_player_.is_playing()) {
        vsc_player_.try_pop_block(vsc_buf_, nframes);
    }

    const bool use_worker = cfg_.dual_core && worker_.is_running();

    // 0c. Prepare Pre-DSP sidechain taps single-threaded before Stage 1 fork-join (0 extra latency)
    pre_vsc_mixed_mask_ = 0ULL;
    if (__builtin_expect(sc_pre_ch_mask_ != 0ULL || sc_pre_media_mask_ != 0u, 0)) {
        prepare_sc_pre_taps(bufs, nframes);
    }

    // Stage 1: 48 independent/stereo-linked strips + Media A/B + TalkBack
    if (use_worker) {
        worker_.dispatch(&MixerEngine::worker_stage1, this, nframes);
        run_stage1_range(0, 12, nframes);
        run_system_inputs(nframes);
        worker_.wait();
    } else {
        run_stage1_range(0, kNumChannels / 2, nframes);
        run_system_inputs(nframes);
    }

    // Barrier 1 -> Stage 2: Aux 0..15, Group 0..15, FX 0..7 (strictly 0-latency Aux/Group pulls)
    using namespace matrix::layout;
    if (use_worker) {
        worker_.dispatch(&MixerEngine::worker_stage2, this, nframes);
        if (__builtin_expect(aux_mon_mask_rt_ == 0xFFFFu, 1)) {
            matrix_.pull_range(matrix_src_ptrs_aux_, matrix_dst_ptrs_, kDstAuxBase, kDstGroupBase, nframes);
        } else {
            for (uint32_t a = 0; a < kNumAux; ++a) {
                const float* const* srcs = ((aux_mon_mask_rt_ & (1u << a)) != 0u)
                                               ? matrix_src_ptrs_aux_
                                               : matrix_src_ptrs_foh_aux_;
                matrix_.pull_range(srcs, matrix_dst_ptrs_, kDstAuxBase + a, kDstAuxBase + a + 1, nframes);
            }
        }
        for (uint32_t a = 0; a < kNumAux; ++a) {
            aux_strips_[a].process_mono(aux_in_[a], aux_post_[a], nframes);
        }
        if (__builtin_expect((fx_mon_mask_rt_ & 0x0Fu) == 0u, 1)) {
            matrix_.pull_range(matrix_src_ptrs_, matrix_dst_ptrs_, kDstFxBase, kDstFxBase + 8, nframes);
        } else {
            for (uint32_t f = 0; f < 4; ++f) {
                const float* const* srcs = ((fx_mon_mask_rt_ & (1u << f)) != 0u)
                                               ? matrix_src_ptrs_fx_mon_
                                               : matrix_src_ptrs_;
                matrix_.pull_range(srcs, matrix_dst_ptrs_,
                                   kDstFxBase + f * 2, kDstFxBase + f * 2 + 2, nframes);
            }
        }
        run_fx_range(0, 4, nframes);
        worker_.wait();
    } else {
        if (__builtin_expect(aux_mon_mask_rt_ == 0xFFFFu, 1)) {
            matrix_.pull_range(matrix_src_ptrs_aux_, matrix_dst_ptrs_, kDstAuxBase, kDstGroupBase, nframes);
        } else {
            for (uint32_t a = 0; a < kNumAux; ++a) {
                const float* const* srcs = ((aux_mon_mask_rt_ & (1u << a)) != 0u)
                                               ? matrix_src_ptrs_aux_
                                               : matrix_src_ptrs_foh_aux_;
                matrix_.pull_range(srcs, matrix_dst_ptrs_, kDstAuxBase + a, kDstAuxBase + a + 1, nframes);
            }
        }
        matrix_.pull_range(matrix_src_ptrs_, matrix_dst_ptrs_, kDstGroupBase, kDstFxBase, nframes);
        if (__builtin_expect(fx_mon_mask_rt_ == 0u, 1)) {
            matrix_.pull_range(matrix_src_ptrs_, matrix_dst_ptrs_, kDstFxBase, kDstMatrixBase, nframes);
        } else {
            for (uint32_t f = 0; f < kNumFx; ++f) {
                const float* const* srcs = ((fx_mon_mask_rt_ & (1u << f)) != 0u)
                                               ? matrix_src_ptrs_fx_mon_
                                               : matrix_src_ptrs_;
                matrix_.pull_range(srcs, matrix_dst_ptrs_,
                                   kDstFxBase + f * 2, kDstFxBase + f * 2 + 2, nframes);
            }
        }
        for (uint32_t a = 0; a < kNumAux; ++a) {
            aux_strips_[a].process_mono(aux_in_[a], aux_post_[a], nframes);
        }
        for (uint32_t g = 0; g < kNumGroups; ++g) {
            grp_strips_[g].process_stereo(grp_in_[g * 2], grp_in_[g * 2 + 1],
                                          grp_post_[g * 2], grp_post_[g * 2 + 1], nframes);
        }
        run_fx_range(0, kNumFx, nframes);
    }

    // Optional Stage-Level PDC alignment & ADR-014 MON-FX Main Mix isolation (0 cycles when inactive!)
    const float* const* main_srcs =
        __builtin_expect(stage_main_pdc_active_ || fx_mon_mask_rt_ != 0u, 0)
            ? matrix_src_ptrs_main_
            : matrix_src_ptrs_;
    if (__builtin_expect(stage_main_pdc_active_, 0)) {
        for (uint32_t c = 0; c < kNumChannels; ++c) {
            pdc_ch_[c].process(ch_post_[c], ch_post_pdc_[c], nframes);
        }
        for (uint32_t g = 0; g < kNumGroups * 2; ++g) {
            pdc_grp_[g].process(grp_post_[g], grp_post_pdc_[g], nframes);
        }
        for (uint32_t ch = 0; ch < 2; ++ch) {
            pdc_media_a_[ch].process(media_a_post_[ch], media_a_pdc_[ch], nframes);
            pdc_media_b_[ch].process(media_b_post_[ch], media_b_pdc_[ch], nframes);
        }
    }

    // Barrier 2 -> Stage 3 (Core 2):
    //   1) Main Mix L/R -> Master L/R
    matrix_.pull_range(main_srcs, matrix_dst_ptrs_, kDstMainL, kDstMainR + 1, nframes);
    main_strip_.process_stereo(main_in_[0], main_in_[1], main_post_[0], main_post_[1], nframes);
    master_strip_.process_stereo(main_post_[0], main_post_[1], master_post_[0], master_post_[1], nframes);

    //   2) Matrix 0..7 L/R (pulled AFTER Main Mix -> zero 1-block latency!)
    matrix_.pull_range(main_srcs, matrix_dst_ptrs_, kDstMatrixBase, kDstMainL, nframes);
    for (uint32_t m = 0; m < kNumMatrix; ++m) {
        mtx_strips_[m].process_stereo(mtx_in_[m * 2], mtx_in_[m * 2 + 1],
                                      mtx_post_[m * 2], mtx_post_[m * 2 + 1], nframes);
        if (__builtin_expect(stage_mtx_pdc_active_, 0)) {
            pdc_mtx_[m * 2].process(mtx_post_[m * 2], mtx_post_[m * 2], nframes);
            pdc_mtx_[m * 2 + 1].process(mtx_post_[m * 2 + 1], mtx_post_[m * 2 + 1], nframes);
        }
    }

    //   3) Monitor A/Solo bus (any active PFL/AFL overrides Main Mix fallback)
    bool any_solo = false;
    std::memset(mon_in_[0], 0, sizeof(float) * nframes);
    std::memset(mon_in_[1], 0, sizeof(float) * nframes);
    for (uint32_t c = 0; c < kNumChannels; ++c) {
        if (strips_[c].solo_pfl() || strips_[c].solo_afl()) {
            any_solo = true;
            const float* src = strips_[c].solo_pfl() ? ch_pre_[c] : ch_post_[c];
            const float pl = strips_[c].pan_l();
            const float pr = strips_[c].pan_r();
            for (uint32_t i = 0; i < nframes; ++i) {
                mon_in_[0][i] += src[i] * pl;
                mon_in_[1][i] += src[i] * pr;
            }
        }
        // In SingleEngineer mode (Monitor B inactive), PFL MON routes to Monitor A.
        if (__builtin_expect(!monitor_b_active_rt_ &&
                             ((mon_active_mask_rt_ & (1ULL << c)) != 0ULL) &&
                             mon_strips_[c].solo_pfl(), 0)) {
            any_solo = true;
            for (uint32_t i = 0; i < nframes; ++i) {
                mon_in_[0][i] += ch_mon_pre_[c][i];
                mon_in_[1][i] += ch_mon_pre_[c][i];
            }
        }
    }
    if (media_a_strip_.solo_pfl() || media_a_strip_.solo_afl()) {
        any_solo = true;
        for (uint32_t i = 0; i < nframes; ++i) {
            mon_in_[0][i] += media_a_post_[0][i];
            mon_in_[1][i] += media_a_post_[1][i];
        }
    }
    if (media_b_strip_.solo_pfl() || media_b_strip_.solo_afl()) {
        any_solo = true;
        for (uint32_t i = 0; i < nframes; ++i) {
            mon_in_[0][i] += media_b_post_[0][i];
            mon_in_[1][i] += media_b_post_[1][i];
        }
    }
    for (uint32_t a = 0; a < kNumAux; ++a) {
        const bool is_foh_aux = (aux_mon_mask_rt_ & (1u << a)) == 0u;
        if ((!monitor_b_active_rt_ || is_foh_aux) &&
            (aux_strips_[a].solo_pfl() || aux_strips_[a].solo_afl())) {
            any_solo = true;
            for (uint32_t i = 0; i < nframes; ++i) {
                mon_in_[0][i] += aux_post_[a][i];
                mon_in_[1][i] += aux_post_[a][i];
            }
        }
    }
    for (uint32_t g = 0; g < kNumGroups; ++g) {
        if (grp_strips_[g].solo_pfl() || grp_strips_[g].solo_afl()) {
            any_solo = true;
            for (uint32_t i = 0; i < nframes; ++i) {
                mon_in_[0][i] += grp_post_[g * 2][i];
                mon_in_[1][i] += grp_post_[g * 2 + 1][i];
            }
        }
    }
    for (uint32_t m = 0; m < kNumMatrix; ++m) {
        if (mtx_strips_[m].solo_pfl() || mtx_strips_[m].solo_afl()) {
            any_solo = true;
            for (uint32_t i = 0; i < nframes; ++i) {
                mon_in_[0][i] += mtx_post_[m * 2][i];
                mon_in_[1][i] += mtx_post_[m * 2 + 1][i];
            }
        }
    }
    // Block 3 Momentary Key Listen (Monitor/Solo bus only — never Main/Aux/RF64)
    if (__builtin_expect(sc_any_listen_active_, 0)) {
        for (uint32_t c = 0; c < kNumChannels; ++c) {
            if (strips_[c].sc_listen_active()) {
                any_solo = true;
                for (uint32_t i = 0; i < nframes; ++i) {
                    mon_in_[0][i] += ch_sc_listen_[c][i];
                    mon_in_[1][i] += ch_sc_listen_[c][i];
                }
            }
            if (!monitor_b_active_rt_ &&
                ((mon_active_mask_rt_ & (1ULL << c)) != 0ULL) &&
                mon_strips_[c].sc_listen_active()) {
                any_solo = true;
                for (uint32_t i = 0; i < nframes; ++i) {
                    mon_in_[0][i] += ch_mon_sc_listen_[c][i];
                    mon_in_[1][i] += ch_mon_sc_listen_[c][i];
                }
            }
        }
    }
    if (!any_solo) {
        std::memcpy(mon_in_[0], main_post_[0], sizeof(float) * nframes);
        std::memcpy(mon_in_[1], main_post_[1], sizeof(float) * nframes);
    }
    // ADR-014 Intercom MON -> FOH (TalkBack B -> Monitor A)
    if (__builtin_expect(intercom_mon_to_foh_rt_ && talkback_b_active_rt_, 0)) {
        for (uint32_t i = 0; i < nframes; ++i) {
            mon_in_[0][i] += talkback_b_post_[i];
            mon_in_[1][i] += talkback_b_post_[i];
        }
    }
    monitor_strip_.process_stereo(mon_in_[0], mon_in_[1], mon_post_[0], mon_post_[1], nframes);

    //   3b) Dormant ADR-014 Monitor B (Stereo MON cue bus, 0% CPU when inactive)
    if (__builtin_expect(monitor_b_active_rt_, 0)) {
        std::memset(mon_b_in_[0], 0, sizeof(float) * nframes);
        std::memset(mon_b_in_[1], 0, sizeof(float) * nframes);
        for (uint32_t c = 0; c < kNumChannels; ++c) {
            if (((mon_active_mask_rt_ & (1ULL << c)) != 0ULL) && mon_strips_[c].solo_pfl()) {
                for (uint32_t i = 0; i < nframes; ++i) {
                    mon_b_in_[0][i] += ch_mon_pre_[c][i];
                    mon_b_in_[1][i] += ch_mon_pre_[c][i];
                }
            }
        }
        for (uint32_t a = 0; a < kNumAux; ++a) {
            if (((aux_mon_mask_rt_ & (1u << a)) != 0u) &&
                (aux_strips_[a].solo_pfl() || aux_strips_[a].solo_afl())) {
                for (uint32_t i = 0; i < nframes; ++i) {
                    mon_b_in_[0][i] += aux_post_[a][i];
                    mon_b_in_[1][i] += aux_post_[a][i];
                }
            }
        }
        if (__builtin_expect(sc_any_listen_active_, 0)) {
            for (uint32_t c = 0; c < kNumChannels; ++c) {
                if (((mon_active_mask_rt_ & (1ULL << c)) != 0ULL) && mon_strips_[c].sc_listen_active()) {
                    for (uint32_t i = 0; i < nframes; ++i) {
                        mon_b_in_[0][i] += ch_mon_sc_listen_[c][i];
                        mon_b_in_[1][i] += ch_mon_sc_listen_[c][i];
                    }
                }
            }
        }
        if (intercom_foh_to_mon_rt_) {
            for (uint32_t i = 0; i < nframes; ++i) {
                mon_b_in_[0][i] += talkback_post_[i];
                mon_b_in_[1][i] += talkback_post_[i];
            }
        }
        monitor_b_strip_.process_stereo(mon_b_in_[0], mon_b_in_[1], mon_b_post_[0], mon_b_post_[1], nframes);
    }

    //   4) Output safety mute ramp (CONFIG MODE or SIGTERM graceful teardown)
    const bool mute_all = graceful_mute_req_.load(std::memory_order_acquire) ||
                          (mode_.load(std::memory_order_acquire) == control::EngineMode::CONFIG);
    update_output_safety_ramp(mute_all ? 0.0f : 1.0f, nframes);

    if (bufs.master_out[0]) {
        if (cfg_.passthrough_ch0 && bufs.ch_in[0]) {
            for (uint32_t i = 0; i < nframes; ++i) bufs.master_out[0][i] = bufs.ch_in[0][i] * safety_buf_[i];
        } else {
            for (uint32_t i = 0; i < nframes; ++i) bufs.master_out[0][i] = master_post_[0][i] * safety_buf_[i];
        }
    }
    if (bufs.master_out[1]) {
        for (uint32_t i = 0; i < nframes; ++i) bufs.master_out[1][i] = master_post_[1][i] * safety_buf_[i];
    }
    if (bufs.monitor_out[0]) {
        for (uint32_t i = 0; i < nframes; ++i) bufs.monitor_out[0][i] = mon_post_[0][i] * safety_buf_[i];
    }
    if (bufs.monitor_out[1]) {
        for (uint32_t i = 0; i < nframes; ++i) bufs.monitor_out[1][i] = mon_post_[1][i] * safety_buf_[i];
    }
    if (__builtin_expect(monitor_b_active_rt_, 0)) {
        if (bufs.monitor_b_out[0]) {
            for (uint32_t i = 0; i < nframes; ++i) bufs.monitor_b_out[0][i] = mon_b_post_[0][i] * safety_buf_[i];
        }
        if (bufs.monitor_b_out[1]) {
            for (uint32_t i = 0; i < nframes; ++i) bufs.monitor_b_out[1][i] = mon_b_post_[1][i] * safety_buf_[i];
        }
    } else {
        if (bufs.monitor_b_out[0]) std::memset(bufs.monitor_b_out[0], 0, sizeof(float) * nframes);
        if (bufs.monitor_b_out[1]) std::memset(bufs.monitor_b_out[1], 0, sizeof(float) * nframes);
    }
    for (uint32_t a = 0; a < kNumAux; ++a) {
        if (bufs.aux_out[a]) {
            for (uint32_t i = 0; i < nframes; ++i) bufs.aux_out[a][i] = aux_post_[a][i] * safety_buf_[i];
        }
    }
    for (uint32_t m = 0; m < kNumMatrix; ++m) {
        if (bufs.matrix_out[m * 2]) {
            for (uint32_t i = 0; i < nframes; ++i) bufs.matrix_out[m * 2][i] = mtx_post_[m * 2][i] * safety_buf_[i];
        }
        if (bufs.matrix_out[m * 2 + 1]) {
            for (uint32_t i = 0; i < nframes; ++i) bufs.matrix_out[m * 2 + 1][i] = mtx_post_[m * 2 + 1][i] * safety_buf_[i];
        }
    }

    //   4b) Capture previous-block Post-DSP / Bus sidechain taps (0 main audio latency)
    if (__builtin_expect(sc_any_post_active_, 0)) {
        capture_sc_post_taps(nframes);
    }
    if (__builtin_expect(sc_any_xfading_, 0)) {
        recompute_sc_masks();
    }

    //   5) Wait-free enqueue of raw LIVE inputs to Core 0 RF64 recorder
    if (recorder_.is_recording()) {
        recorder_.try_push_block(bufs.ch_in, nframes);
    }

    //   6) Wait-free SeqLock telemetry publish
    MeterSnapshot snap{};
    snap.block_counter = ++block_counter_;
    snap.scene_generation = active_scene_gen_;
    for (uint32_t ch = 0; ch < kNumChannels; ++ch) {
        snap.ch_peak[ch] = strips_[ch].peak_level();
        snap.ch_gate_gr[ch] = strips_[ch].gate_gr();
        snap.ch_comp_gr[ch] = strips_[ch].comp_gr();
    }
    for (uint32_t a = 0; a < kNumAux; ++a) snap.aux_peak[a] = aux_strips_[a].peak_max();
    for (uint32_t g = 0; g < kNumGroups; ++g) snap.grp_peak[g] = grp_strips_[g].peak_max();
    for (uint32_t m = 0; m < kNumMatrix; ++m) snap.mtx_peak[m] = mtx_strips_[m].peak_max();
    snap.media_a_peak[0] = media_a_strip_.peak_l();
    snap.media_a_peak[1] = media_a_strip_.peak_r();
    snap.media_b_peak[0] = media_b_strip_.peak_l();
    snap.media_b_peak[1] = media_b_strip_.peak_r();
    snap.talkback_peak = talkback_strip_.peak_max();
    snap.main_l_peak = main_strip_.peak_l();
    snap.main_r_peak = main_strip_.peak_r();
    snap.master_l_peak = master_strip_.peak_l();
    snap.master_r_peak = master_strip_.peak_r();
    snap.master_lim_gr = master_strip_.limiter_gr();
    snap.monitor_l_peak = monitor_strip_.peak_l();
    snap.monitor_r_peak = monitor_strip_.peak_r();
    if (__builtin_expect(mon_active_mask_rt_ != 0ULL, 0)) {
        for (uint32_t ch = 0; ch < kNumChannels; ++ch) {
            if ((mon_active_mask_rt_ & (1ULL << ch)) != 0ULL) {
                snap.ch_mon_peak[ch] = mon_strips_[ch].peak_level();
            }
        }
    }
    snap.talkback_b_peak = talkback_b_active_rt_ ? talkback_b_strip_.peak_max() : 0.0f;
    snap.monitor_b_l_peak = monitor_b_active_rt_ ? monitor_b_strip_.peak_l() : 0.0f;
    snap.monitor_b_r_peak = monitor_b_active_rt_ ? monitor_b_strip_.peak_r() : 0.0f;
    meters_.store(snap);
    if (__builtin_expect(shm_meter_bridge_ != nullptr, 0)) {
        shm_meter_bridge_->publish_rt(snap,
                                      active_tier_ch_.load(std::memory_order_relaxed),
                                      static_cast<uint32_t>(mode_.load(std::memory_order_relaxed)),
                                      sandbox_fault_mask_.load(std::memory_order_relaxed),
                                      xrun_count_.load(std::memory_order_relaxed),
                                      cpu_load_pct_.load(std::memory_order_relaxed),
                                      cb_max_us_window_.load(std::memory_order_relaxed),
                                      cb_spike_count_.load(std::memory_order_relaxed),
                                      sandbox_fault_count_.load(std::memory_order_relaxed),
                                      sandbox_restart_count_.load(std::memory_order_relaxed));
    }

    cur_bufs_ = nullptr;
}

void MixerEngine::process_block(const float* const* inputs,
                                float* out_l,
                                float* out_r,
                                uint32_t nframes) noexcept {
    backend::ProcessBuffers bufs{};
    if (inputs) {
        for (uint32_t c = 0; c < kNumChannels; ++c) {
            bufs.ch_in[c] = inputs[c];
        }
    }
    bufs.master_out[0] = out_l;
    bufs.master_out[1] = out_r;
    process_block(bufs, nframes);
}

} // namespace olms::graph

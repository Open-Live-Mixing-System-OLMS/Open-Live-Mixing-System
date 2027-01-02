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

#include "dsp/channel_strip.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <lsp-plug.in/dsp-units/units.h>

namespace olms::dsp {

namespace {

constexpr float kHalfPi = 1.5707963267948966f;

// 0 = Gate, 1 = EQ (8-band TPT SVF f64), 2 = Compressor
constexpr uint8_t kOrderTable[6][3] = {
    {0, 1, 2}, // GEC
    {0, 2, 1}, // GCE
    {1, 0, 2}, // EGC
    {1, 2, 0}, // ECG
    {2, 0, 1}, // CGE
    {2, 1, 0}, // CEG
};

inline float clamp_pan(float p) noexcept {
    if (p < -1.0f) return -1.0f;
    if (p > 1.0f) return 1.0f;
    return p;
}

} // namespace

void ChannelStrip::update_pan_gains() noexcept {
    const float p_norm = (pan_cur_ + 1.0f) * 0.5f;
    const float theta = p_norm * kHalfPi;
    switch (pan_law_) {
        case control::PanLaw::Neg3_0dB:
            pan_l_ = std::cos(theta);
            pan_r_ = std::sin(theta);
            break;
        case control::PanLaw::Neg4_5dB:
            pan_l_ = std::sqrt(std::max(0.0f, std::cos(theta) * (1.0f - p_norm)));
            pan_r_ = std::sqrt(std::max(0.0f, std::sin(theta) * p_norm));
            break;
        case control::PanLaw::Neg6_0dB:
            pan_l_ = 1.0f - p_norm;
            pan_r_ = p_norm;
            break;
    }
}

void ChannelStrip::set_pan_law(control::PanLaw law) noexcept {
    if (pan_law_ != law) {
        pan_law_ = law;
        update_pan_gains();
    }
}

bool ChannelStrip::init(double sample_rate) noexcept {
    const size_t sr = static_cast<size_t>(sample_rate);
    order_half_samples_ = static_cast<uint32_t>(std::max(60.0, sample_rate * 0.0025));

    // 1. Gate: live vocal/instrument gate with hysteresis & hold
    gate_params_ = GateParams{};
    gate_.set_sample_rate(sr);
    gate_.set_threshold(
        lsp::dspu::db_to_gain(gate_params_.open_db),
        lsp::dspu::db_to_gain(gate_params_.close_db)
    );
    gate_.set_zone(lsp::dspu::db_to_gain(-6.0f), lsp::dspu::db_to_gain(-6.0f));
    gate_.set_reduction(lsp::dspu::db_to_gain(gate_params_.reduction_db));
    gate_.set_attack(gate_params_.attack_ms);
    gate_.set_hold(gate_params_.hold_ms);
    gate_.set_release(gate_params_.release_ms);
    gate_.update_settings();

    // 2. Fixed dedicated HPF/LPF (Cytomic TPT SVF float64, strictly 0-sample latency)
    hpf_lpf_.init(sample_rate);
    cur_hpf_lpf_ = control::HpfLpfConfig{};
    hpf_lpf_.set_hpf(cur_hpf_lpf_.hpf_enabled, cur_hpf_lpf_.hpf_freq, cur_hpf_lpf_.hpf_slope, 0);
    hpf_lpf_.set_lpf(cur_hpf_lpf_.lpf_enabled, cur_hpf_lpf_.lpf_freq, cur_hpf_lpf_.lpf_slope, 0);

    // 3. 8-band Cytomic TPT SVF float64 Parametric EQ (strictly 0-sample latency)
    eq_.init(sample_rate);
    const EqBandParams bands[kEqBands] = {
        {SvfMode::LowShelf,  1, 90.0f,    0.0f,  0.707f, true},
        {SvfMode::Bell,      1, 180.0f,   0.5f,  1.0f,   true},
        {SvfMode::Bell,      1, 280.0f,  -1.5f,  1.2f,   true},
        {SvfMode::Bell,      1, 800.0f,   0.0f,  1.0f,   true},
        {SvfMode::Bell,      1, 2500.0f,  1.2f,  1.1f,   true},
        {SvfMode::Bell,      1, 5000.0f,  0.8f,  1.0f,   true},
        {SvfMode::HighShelf, 1, 10000.0f, 1.0f,  0.707f, true},
        {SvfMode::Bell,      1, 14000.0f, 0.0f,  1.0f,   true},
    };
    for (uint32_t i = 0; i < kEqBands; ++i) {
        set_eq_band(i, bands[i], 0);
    }

    // 4. Compressor: downward 3:1 with soft knee (strictly 0-sample latency)
    comp_params_ = CompParams{};
    comp_.set_sample_rate(sr);
    comp_.set_mode(lsp::dspu::CM_DOWNWARD);
    comp_.set_threshold(
        lsp::dspu::db_to_gain(comp_params_.thresh_db),
        lsp::dspu::db_to_gain(comp_params_.thresh_db - 6.0f)
    );
    comp_.set_knee(lsp::dspu::db_to_gain(comp_params_.knee_db));
    comp_.set_ratio(comp_params_.ratio);
    comp_.set_attack(comp_params_.attack_ms);
    comp_.set_release(comp_params_.release_ms);
    comp_.set_hold(comp_params_.hold_ms);
    comp_.update_settings();

    for (uint32_t i = 0; i < kNumInserts; ++i) {
        ins_ch_[i].clear();
    }

    active_order_ = control::StripOrder::GEC;
    target_order_ = control::StripOrder::GEC;
    order_phase_ = OrderSwapPhase::Idle;
    order_env_ = 1.0f;
    order_step_ = 0.0f;
    order_rem_ = 0;

    trim_ramp_ = {1.0f, 1.0f, 0.0f, 0};
    fader_ramp_ = {1.0f, 1.0f, 0.0f, 0};
    pan_ramp_ = {0.0f, 0.0f, 0.0f, 0};
    trim_cur_ = 1.0f;
    fader_cur_ = 1.0f;
    fader_tgt_ = 1.0f;
    last_unmuted_gain_ = 1.0f;
    pan_cur_ = 0.0f;
    pan_law_ = control::PanLaw::Neg4_5dB;
    update_pan_gains();
    polarity_ = 1.0f;
    muted_ = false;
    solo_pfl_ = false;
    solo_afl_ = false;
    peak_ = 0.0f;
    pre_peak_ = 0.0f;
    rms_ = 0.0f;
    gate_gr_ = 1.0f;
    comp_gr_ = 1.0f;

    std::memset(scratch_a_, 0, sizeof(scratch_a_));
    std::memset(gr_buf_, 0, sizeof(gr_buf_));
    std::memset(env_buf_, 0, sizeof(env_buf_));
    std::memset(sc_buf_, 0, sizeof(sc_buf_));
    return true;
}

void ChannelStrip::destroy() noexcept {
    gate_.destroy();
    comp_.destroy();
}

void ChannelStrip::set_eq_band(uint32_t band,
                               const EqBandParams& params,
                               uint32_t smooth_samples) noexcept {
    if (band >= kEqBands) {
        return;
    }
    eq_params_[band] = params;
    eq_.set_band(band, params, smooth_samples);
}

void ChannelStrip::set_hpf_lpf(const control::HpfLpfConfig& cfg,
                               uint32_t smooth_samples) noexcept {
    if (cfg == cur_hpf_lpf_) {
        return;
    }
    if (cfg.hpf_enabled != cur_hpf_lpf_.hpf_enabled ||
        cfg.hpf_freq != cur_hpf_lpf_.hpf_freq ||
        cfg.hpf_slope != cur_hpf_lpf_.hpf_slope) {
        hpf_lpf_.set_hpf(cfg.hpf_enabled, cfg.hpf_freq, cfg.hpf_slope, smooth_samples);
    }
    if (cfg.lpf_enabled != cur_hpf_lpf_.lpf_enabled ||
        cfg.lpf_freq != cur_hpf_lpf_.lpf_freq ||
        cfg.lpf_slope != cur_hpf_lpf_.lpf_slope) {
        hpf_lpf_.set_lpf(cfg.lpf_enabled, cfg.lpf_freq, cfg.lpf_slope, smooth_samples);
    }
    cur_hpf_lpf_ = cfg;
}

void ChannelStrip::set_gate(float open_db, float close_db, float reduction_db,
                            float attack_ms, float hold_ms, float release_ms) noexcept {
    gate_params_ = {open_db, close_db, reduction_db, attack_ms, hold_ms, release_ms};
    gate_.set_threshold(lsp::dspu::db_to_gain(open_db), lsp::dspu::db_to_gain(close_db));
    gate_.set_reduction(lsp::dspu::db_to_gain(reduction_db));
    gate_.set_attack(attack_ms);
    gate_.set_hold(hold_ms);
    gate_.set_release(release_ms);
    gate_.update_settings();
}

void ChannelStrip::set_comp(float thresh_db, float knee_db, float ratio,
                            float attack_ms, float release_ms, float hold_ms) noexcept {
    comp_params_ = {thresh_db, knee_db, ratio, attack_ms, release_ms, hold_ms};
    comp_.set_threshold(lsp::dspu::db_to_gain(thresh_db), lsp::dspu::db_to_gain(thresh_db - 6.0f));
    comp_.set_knee(lsp::dspu::db_to_gain(knee_db));
    comp_.set_ratio(ratio);
    comp_.set_attack(attack_ms);
    comp_.set_release(release_ms);
    comp_.set_hold(hold_ms);
    comp_.update_settings();
}

void ChannelStrip::clone_dsp_from(const ChannelStrip& src, uint32_t smooth_samples) noexcept {
    trim_ramp_.set(src.trim_ramp_.tgt, smooth_samples);
    if (smooth_samples == 0) {
        trim_cur_ = src.trim_ramp_.tgt;
    }
    polarity_ = src.polarity_;
    set_hpf_lpf(src.cur_hpf_lpf_, smooth_samples);
    for (uint32_t i = 0; i < kEqBands; ++i) {
        set_eq_band(i, src.eq_params_[i], smooth_samples);
    }
    set_gate(src.gate_params_.open_db, src.gate_params_.close_db,
             src.gate_params_.reduction_db, src.gate_params_.attack_ms,
             src.gate_params_.hold_ms, src.gate_params_.release_ms);
    set_comp(src.comp_params_.thresh_db, src.comp_params_.knee_db,
             src.comp_params_.ratio, src.comp_params_.attack_ms,
             src.comp_params_.release_ms, src.comp_params_.hold_ms);
    if (smooth_samples == 0) {
        active_order_ = src.active_order_;
        target_order_ = src.active_order_;
        order_phase_ = OrderSwapPhase::Idle;
        order_env_ = 1.0f;
        order_step_ = 0.0f;
        order_rem_ = 0;
    } else {
        set_order(src.active_order_);
    }
}

void ChannelStrip::set_order(control::StripOrder order) noexcept {
    const uint8_t idx = static_cast<uint8_t>(order);
    if (idx > 5) return;

    if (order == active_order_) {
        target_order_ = order;
        if (order_phase_ == OrderSwapPhase::FadeOut) {
            // Smoothly fade back in on current active order
            order_phase_ = OrderSwapPhase::FadeIn;
            order_rem_ = order_half_samples_;
            order_step_ = (1.0f - order_env_) / static_cast<float>(order_rem_);
        }
        return;
    }

    if (order == target_order_ && order_phase_ != OrderSwapPhase::Idle) {
        return;
    }

    target_order_ = order;
    if (order_phase_ == OrderSwapPhase::Idle || order_phase_ == OrderSwapPhase::FadeIn) {
        order_phase_ = OrderSwapPhase::FadeOut;
        order_rem_ = order_half_samples_;
        order_step_ = -order_env_ / static_cast<float>(order_rem_);
    }
}

void ChannelStrip::apply_order_swap_env(float* buf_l, float* buf_r, uint32_t nframes) noexcept {
    if (__builtin_expect(order_phase_ == OrderSwapPhase::Idle, 1)) {
        return;
    }

    float g = order_env_;
    float step = order_step_;
    uint32_t rem = order_rem_;

    if (order_phase_ == OrderSwapPhase::FadeOut) {
        for (uint32_t i = 0; i < nframes; ++i) {
            if (rem > 0) {
                g += step;
                --rem;
                if (rem == 0) g = 0.0f;
            }
            buf_l[i] *= g;
            if (buf_r) buf_r[i] *= g;
        }
        if (rem == 0) {
            active_order_ = target_order_;
            order_phase_ = OrderSwapPhase::FadeIn;
            order_env_ = 0.0f;
            order_rem_ = order_half_samples_;
            order_step_ = 1.0f / static_cast<float>(order_half_samples_);
        } else {
            order_env_ = g;
            order_rem_ = rem;
        }
        return;
    }

    // OrderSwapPhase::FadeIn
    for (uint32_t i = 0; i < nframes; ++i) {
        if (rem > 0) {
            g += step;
            --rem;
            if (rem == 0) g = 1.0f;
        }
        buf_l[i] *= g;
        if (buf_r) buf_r[i] *= g;
    }
    if (rem == 0) {
        order_phase_ = OrderSwapPhase::Idle;
        order_env_ = 1.0f;
        order_step_ = 0.0f;
        order_rem_ = 0;
    } else {
        order_env_ = g;
        order_rem_ = rem;
    }
}

void ChannelStrip::set_gain(float linear_gain, uint32_t ramp_samples) noexcept {
    last_unmuted_gain_ = linear_gain;
    if (!muted_) {
        fader_tgt_ = linear_gain;
        fader_ramp_.set(linear_gain, ramp_samples);
    }
}

void ChannelStrip::set_trim(float linear_trim, uint32_t ramp_samples) noexcept {
    trim_ramp_.set(linear_trim, ramp_samples);
}

void ChannelStrip::set_mute(bool muted, uint32_t ramp_samples) noexcept {
    muted_ = muted;
    const float tgt = muted_ ? 0.0f : last_unmuted_gain_;
    fader_tgt_ = tgt;
    fader_ramp_.set(tgt, ramp_samples);
}

void ChannelStrip::set_pan(float pan, uint32_t ramp_samples) noexcept {
    pan_ramp_.set(clamp_pan(pan), ramp_samples);
    if (ramp_samples == 0) {
        pan_cur_ = pan_ramp_.cur;
        update_pan_gains();
    }
}

void ChannelStrip::apply_targets(float trim_linear,
                                 bool polarity_invert,
                                 float effective_post_gain,
                                 float pan,
                                 bool solo_pfl,
                                 bool solo_afl,
                                 control::StripOrder order,
                                 const control::HpfLpfConfig& hpf_lpf,
                                 control::PanLaw pan_law,
                                 uint32_t ramp_samples) noexcept {
    trim_ramp_.set(trim_linear, ramp_samples);
    polarity_ = polarity_invert ? -1.0f : 1.0f;
    fader_tgt_ = effective_post_gain;
    fader_ramp_.set(effective_post_gain, ramp_samples);
    muted_ = (effective_post_gain == 0.0f);
    pan_law_ = pan_law;
    pan_ramp_.set(clamp_pan(pan), ramp_samples);
    if (ramp_samples == 0) pan_cur_ = pan_ramp_.cur;
    update_pan_gains();
    solo_pfl_ = solo_pfl;
    solo_afl_ = solo_afl;
    set_order(order);
    set_hpf_lpf(hpf_lpf, ramp_samples);
}

void ChannelStrip::process(const float* in, float* out, uint32_t nframes) noexcept {
    process_pre_post(in, sc_buf_, out, nframes);
}

void ChannelStrip::process_pre_post(const float* in,
                                    float* out_pre,
                                    float* out_post,
                                    uint32_t nframes,
                                    float* out_pre_insert) noexcept {
    if (nframes == 0 || nframes > kMaxBlock) {
        return;
    }
    bool pre_ins_captured = false;
    auto capture_pre_ins = [&](uint32_t slot_idx, const float* buf) noexcept {
        if (__builtin_expect(out_pre_insert != nullptr && !pre_ins_captured, 0)) {
            if (ins_ch_[slot_idx].is_active() && ins_ch_[slot_idx].latency_samples > 0) {
                std::memcpy(out_pre_insert, buf, sizeof(float) * nframes);
                pre_ins_captured = true;
            }
        }
    };

    // 1. INS-CH-01 (Post-VSC / Pre-Trim) — zero cost when empty
    const float* src_in = in;
    if (ins_ch_[0].is_active()) {
        capture_pre_ins(0, in);
        std::memcpy(scratch_a_, in, sizeof(float) * nframes);
        ins_ch_[0].invoke(scratch_a_, nframes);
        src_in = scratch_a_;
    }

    // 2. Input trim + polarity invert (smoothed)
    const float pol = polarity_;
    if (trim_ramp_.rem == 0) {
        const float tg = trim_ramp_.cur * pol;
        for (uint32_t i = 0; i < nframes; ++i) {
            scratch_a_[i] = src_in[i] * tg;
        }
        trim_cur_ = trim_ramp_.cur;
    } else {
        for (uint32_t i = 0; i < nframes; ++i) {
            const float tr = trim_ramp_.next();
            scratch_a_[i] = src_in[i] * tr * pol;
        }
        trim_cur_ = trim_ramp_.cur;
    }

    // 3. Fixed dedicated HPF/LPF (Cytomic TPT SVF float64)
    hpf_lpf_.process_in_place(scratch_a_, nframes);

    // 4. INS-CH-02 (Post-HPF/LPF, Pre-DSP Slot 1)
    capture_pre_ins(1, scratch_a_);
    ins_ch_[1].invoke(scratch_a_, nframes);

    // 5. Dynamic 3-slot loop over 6 permutations of {Gate, EQ, Comp}
    const uint8_t* ord = kOrderTable[static_cast<uint8_t>(active_order_)];
    for (uint32_t s = 0; s < 3; ++s) {
        switch (ord[s]) {
            case 0: { // Gate
                gate_.process(gr_buf_, env_buf_, scratch_a_, nframes);
                float min_gate_gr = 1.0f;
                for (uint32_t i = 0; i < nframes; ++i) {
                    const float gr = gr_buf_[i];
                    scratch_a_[i] *= gr;
                    if (gr < min_gate_gr) min_gate_gr = gr;
                }
                gate_gr_ = min_gate_gr;
                break;
            }
            case 1: { // 8-band Cytomic TPT SVF float64 EQ
                eq_.process_in_place(scratch_a_, nframes);
                break;
            }
            case 2: { // Compressor
                comp_.process(gr_buf_, env_buf_, scratch_a_, nframes);
                float min_comp_gr = 1.0f;
                for (uint32_t i = 0; i < nframes; ++i) {
                    const float gr = gr_buf_[i];
                    scratch_a_[i] *= gr;
                    if (gr < min_comp_gr) min_comp_gr = gr;
                }
                comp_gr_ = min_comp_gr;
                break;
            }
        }
        if (s == 0) { capture_pre_ins(2, scratch_a_); ins_ch_[2].invoke(scratch_a_, nframes); } // INS-CH-03
        if (s == 1) { capture_pre_ins(3, scratch_a_); ins_ch_[3].invoke(scratch_a_, nframes); } // INS-CH-04
    }

    // 6. Click-free 5 ms live SHOW MODE order-swap envelope (zero cost when Idle)
    apply_order_swap_env(scratch_a_, nullptr, nframes);

    // 7. INS-CH-05 (Post-DSP Slot 3, Pre-Fader)
    capture_pre_ins(4, scratch_a_);
    ins_ch_[4].invoke(scratch_a_, nframes);

    // 8. Pre-fader tap + metering
    float pre_pk = 0.0f;
    for (uint32_t i = 0; i < nframes; ++i) {
        const float s = scratch_a_[i];
        out_pre[i] = s;
        const float a = std::fabs(s);
        if (a > pre_pk) pre_pk = a;
    }
    pre_peak_ = pre_pk;
    if (__builtin_expect(out_pre_insert != nullptr && !pre_ins_captured, 0)) {
        std::memcpy(out_pre_insert, out_pre, sizeof(float) * nframes);
        pre_ins_captured = true;
    }

    // 9. Update pan ramp
    if (pan_ramp_.rem > 0) {
        for (uint32_t i = 0; i < nframes; ++i) {
            pan_cur_ = pan_ramp_.next();
        }
        update_pan_gains();
    }

    // 10. Post-fader smoothed gain (includes Mute / VCA / Mute Group)
    const bool has_post_ins = ins_ch_[5].is_active();
    if (fader_ramp_.rem == 0) {
        const float g = fader_ramp_.cur;
        fader_cur_ = g;
        if (g == 0.0f && !has_post_ins) {
            std::memset(out_post, 0, sizeof(float) * nframes);
            peak_ = 0.0f;
            rms_ = 0.0f;
            return;
        }
        for (uint32_t i = 0; i < nframes; ++i) {
            out_post[i] = out_pre[i] * g;
        }
    } else {
        for (uint32_t i = 0; i < nframes; ++i) {
            out_post[i] = out_pre[i] * fader_ramp_.next();
        }
        fader_cur_ = fader_ramp_.cur;
    }

    // 11. INS-CH-06 (Post-Fader, Pre-Matrix Sends)
    if (has_post_ins) {
        ins_ch_[5].invoke(out_post, nframes);
    }

    // 12. Post-fader metering
    float pk = 0.0f;
    float sum_sq = 0.0f;
    for (uint32_t i = 0; i < nframes; ++i) {
        const float s = out_post[i];
        const float a = std::fabs(s);
        if (a > pk) pk = a;
        sum_sq += s * s;
    }
    peak_ = pk;
    rms_ = std::sqrt(sum_sq / static_cast<float>(nframes));
}

void ChannelStrip::process_stereo_linked(ChannelStrip& left,
                                         ChannelStrip& right,
                                         const float* in_l,
                                         const float* in_r,
                                         float* pre_l,
                                         float* pre_r,
                                         float* post_l,
                                         float* post_r,
                                         uint32_t nframes,
                                         float* pre_ins_l,
                                         float* pre_ins_r) noexcept {
    if (nframes == 0 || nframes > kMaxBlock) {
        return;
    }
    bool cap_l = false;
    bool cap_r = false;
    auto maybe_cap = [&](ChannelStrip& st, uint32_t slot_idx, const float* buf,
                         float* dst, bool& done) noexcept {
        if (__builtin_expect(dst != nullptr && !done, 0)) {
            if (st.ins_ch_[slot_idx].is_active() && st.ins_ch_[slot_idx].latency_samples > 0) {
                std::memcpy(dst, buf, sizeof(float) * nframes);
                done = true;
            }
        }
    };

    // 1. INS-CH-01 on L and R
    const float* src_l = in_l;
    const float* src_r = in_r;
    if (left.ins_ch_[0].is_active()) {
        maybe_cap(left, 0, in_l, pre_ins_l, cap_l);
        std::memcpy(left.scratch_a_, in_l, sizeof(float) * nframes);
        left.ins_ch_[0].invoke(left.scratch_a_, nframes);
        src_l = left.scratch_a_;
    }
    if (right.ins_ch_[0].is_active()) {
        maybe_cap(right, 0, in_r, pre_ins_r, cap_r);
        std::memcpy(right.scratch_a_, in_r, sizeof(float) * nframes);
        right.ins_ch_[0].invoke(right.scratch_a_, nframes);
        src_r = right.scratch_a_;
    }

    // 2. Trim + polarity on L and R
    const float pol_l = left.polarity_;
    const float pol_r = right.polarity_;
    for (uint32_t i = 0; i < nframes; ++i) {
        left.scratch_a_[i] = src_l[i] * left.trim_ramp_.next() * pol_l;
        right.scratch_a_[i] = src_r[i] * right.trim_ramp_.next() * pol_r;
    }
    left.trim_cur_ = left.trim_ramp_.cur;
    right.trim_cur_ = right.trim_ramp_.cur;

    // 3. Fixed dedicated HPF/LPF (mirrored config)
    left.hpf_lpf_.process_in_place(left.scratch_a_, nframes);
    right.hpf_lpf_.process_in_place(right.scratch_a_, nframes);

    // 4. INS-CH-02
    maybe_cap(left, 1, left.scratch_a_, pre_ins_l, cap_l);
    maybe_cap(right, 1, right.scratch_a_, pre_ins_r, cap_r);
    left.ins_ch_[1].invoke(left.scratch_a_, nframes);
    right.ins_ch_[1].invoke(right.scratch_a_, nframes);

    // 5. Dynamic 3-slot loop (lockstep using left active_order_)
    const uint8_t* ord = kOrderTable[static_cast<uint8_t>(left.active_order_)];
    for (uint32_t s = 0; s < 3; ++s) {
        switch (ord[s]) {
            case 0: { // Stereo-linked Gate
                for (uint32_t i = 0; i < nframes; ++i) {
                    const float al = std::fabs(left.scratch_a_[i]);
                    const float ar = std::fabs(right.scratch_a_[i]);
                    left.sc_buf_[i] = (al > ar) ? al : ar;
                }
                left.gate_.process(left.gr_buf_, left.env_buf_, left.sc_buf_, nframes);
                float min_gate_gr = 1.0f;
                for (uint32_t i = 0; i < nframes; ++i) {
                    const float gr = left.gr_buf_[i];
                    left.scratch_a_[i] *= gr;
                    right.scratch_a_[i] *= gr;
                    if (gr < min_gate_gr) min_gate_gr = gr;
                }
                left.gate_gr_ = min_gate_gr;
                right.gate_gr_ = min_gate_gr;
                break;
            }
            case 1: { // Independent L/R 8-band TPT SVF float64 EQ
                left.eq_.process_in_place(left.scratch_a_, nframes);
                right.eq_.process_in_place(right.scratch_a_, nframes);
                break;
            }
            case 2: { // Stereo-linked Compressor
                for (uint32_t i = 0; i < nframes; ++i) {
                    const float al = std::fabs(left.scratch_a_[i]);
                    const float ar = std::fabs(right.scratch_a_[i]);
                    left.sc_buf_[i] = (al > ar) ? al : ar;
                }
                left.comp_.process(left.gr_buf_, left.env_buf_, left.sc_buf_, nframes);
                float min_comp_gr = 1.0f;
                for (uint32_t i = 0; i < nframes; ++i) {
                    const float gr = left.gr_buf_[i];
                    left.scratch_a_[i] *= gr;
                    right.scratch_a_[i] *= gr;
                    if (gr < min_comp_gr) min_comp_gr = gr;
                }
                left.comp_gr_ = min_comp_gr;
                right.comp_gr_ = min_comp_gr;
                break;
            }
        }
        if (s == 0) {
            maybe_cap(left, 2, left.scratch_a_, pre_ins_l, cap_l);
            maybe_cap(right, 2, right.scratch_a_, pre_ins_r, cap_r);
            left.ins_ch_[2].invoke(left.scratch_a_, nframes);
            right.ins_ch_[2].invoke(right.scratch_a_, nframes);
        }
        if (s == 1) {
            maybe_cap(left, 3, left.scratch_a_, pre_ins_l, cap_l);
            maybe_cap(right, 3, right.scratch_a_, pre_ins_r, cap_r);
            left.ins_ch_[3].invoke(left.scratch_a_, nframes);
            right.ins_ch_[3].invoke(right.scratch_a_, nframes);
        }
    }

    // 6. Lockstep order-swap anti-click envelope
    left.apply_order_swap_env(left.scratch_a_, right.scratch_a_, nframes);
    right.active_order_ = left.active_order_;

    // 7. INS-CH-05 (Pre-Fader)
    maybe_cap(left, 4, left.scratch_a_, pre_ins_l, cap_l);
    maybe_cap(right, 4, right.scratch_a_, pre_ins_r, cap_r);
    left.ins_ch_[4].invoke(left.scratch_a_, nframes);
    right.ins_ch_[4].invoke(right.scratch_a_, nframes);

    // 8. Pre-fader tap + metering
    float pre_pk_l = 0.0f;
    float pre_pk_r = 0.0f;
    for (uint32_t i = 0; i < nframes; ++i) {
        const float sl = left.scratch_a_[i];
        const float sr = right.scratch_a_[i];
        pre_l[i] = sl;
        pre_r[i] = sr;
        const float al = std::fabs(sl);
        const float ar = std::fabs(sr);
        if (al > pre_pk_l) pre_pk_l = al;
        if (ar > pre_pk_r) pre_pk_r = ar;
    }
    left.pre_peak_ = pre_pk_l;
    right.pre_peak_ = pre_pk_r;
    if (__builtin_expect(pre_ins_l != nullptr && !cap_l, 0)) {
        std::memcpy(pre_ins_l, pre_l, sizeof(float) * nframes);
    }
    if (__builtin_expect(pre_ins_r != nullptr && !cap_r, 0)) {
        std::memcpy(pre_ins_r, pre_r, sizeof(float) * nframes);
    }

    // 9. Pan ramps
    if (left.pan_ramp_.rem > 0) {
        for (uint32_t i = 0; i < nframes; ++i) left.pan_cur_ = left.pan_ramp_.next();
        left.update_pan_gains();
    }
    if (right.pan_ramp_.rem > 0) {
        for (uint32_t i = 0; i < nframes; ++i) right.pan_cur_ = right.pan_ramp_.next();
        right.update_pan_gains();
    }

    // 10-12. Post-fader gain + INS-CH-06 + metering
    auto apply_post = [&](ChannelStrip& st, const float* pre, float* post) noexcept {
        for (uint32_t i = 0; i < nframes; ++i) {
            post[i] = pre[i] * st.fader_ramp_.next();
        }
        st.fader_cur_ = st.fader_ramp_.cur;
        st.ins_ch_[5].invoke(post, nframes);
        float pk = 0.0f;
        float sum_sq = 0.0f;
        for (uint32_t i = 0; i < nframes; ++i) {
            const float s = post[i];
            const float a = std::fabs(s);
            if (a > pk) pk = a;
            sum_sq += s * s;
        }
        st.peak_ = pk;
        st.rms_ = std::sqrt(sum_sq / static_cast<float>(nframes));
    };
    apply_post(left, pre_l, post_l);
    apply_post(right, pre_r, post_r);
}

} // namespace olms::dsp

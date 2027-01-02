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

inline SvfMode sc_mode_to_svf(control::ScFilterMode mode) noexcept {
    switch (mode) {
        case control::ScFilterMode::Hpf: return SvfMode::HighPass;
        case control::ScFilterMode::Lpf: return SvfMode::LowPass;
        case control::ScFilterMode::Bpf: return SvfMode::BandPass;
        case control::ScFilterMode::Off:
        default: return SvfMode::Bypass;
    }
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

    // 5. Sidechain detector filters (dormant bypassed by default, 0 extra CPU)
    gate_sc_svf_.init(sample_rate);
    comp_sc_svf_.init(sample_rate);
    gate_sc_ = control::GateSidechainConfig{};
    comp_sc_ = control::CompSidechainConfig{};
    gate_sc_prev_src_ = control::kScSrcInternal;
    comp_sc_prev_src_ = control::kScSrcInternal;
    gate_sc_prev_tap_ = control::ScTapMode::PreDsp;
    comp_sc_prev_tap_ = control::ScTapMode::PreDsp;
    gate_sc_xfade_ = {1.0f, 1.0f, 0.0f, 0};
    comp_sc_xfade_ = {1.0f, 1.0f, 0.0f, 0};
    listen_ramp_ = {0.0f, 0.0f, 0.0f, 0};
    comp_min_gr_ = 0.0f;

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

void ChannelStrip::set_gate_sidechain(const control::GateSidechainConfig& cfg,
                                      uint32_t smooth_samples) noexcept {
    control::GateSidechainConfig c = cfg;
    if (!control::is_valid_sc_source(c.source)) c.source = control::kScSrcInternal;
    c.freq_hz = std::clamp(c.freq_hz, 20.0f, 20000.0f);
    c.q = std::clamp(c.q, 0.3f, 10.0f);
    if (c == gate_sc_) return;

    if (c.source != gate_sc_.source || c.tap != gate_sc_.tap) {
        gate_sc_prev_src_ = gate_sc_.source;
        gate_sc_prev_tap_ = gate_sc_.tap;
        if (smooth_samples > 0) {
            gate_sc_xfade_.cur = 0.0f;
            gate_sc_xfade_.tgt = 0.0f;
            gate_sc_xfade_.step = 0.0f;
            gate_sc_xfade_.rem = 0;
            gate_sc_xfade_.set(1.0f, smooth_samples);
        } else {
            gate_sc_xfade_ = {1.0f, 1.0f, 0.0f, 0};
            gate_sc_prev_src_ = c.source;
            gate_sc_prev_tap_ = c.tap;
        }
    }
    if (c.filter_mode != gate_sc_.filter_mode ||
        c.freq_hz != gate_sc_.freq_hz ||
        c.q != gate_sc_.q) {
        gate_sc_svf_.set_params(sc_mode_to_svf(c.filter_mode),
                                static_cast<double>(c.freq_hz),
                                static_cast<double>(c.q),
                                0.0,
                                smooth_samples);
    }
    gate_sc_ = c;
    const float lt = (gate_sc_.listen || comp_sc_.listen) ? 1.0f : 0.0f;
    listen_ramp_.set(lt, smooth_samples);
}

void ChannelStrip::set_comp_sidechain(const control::CompSidechainConfig& cfg,
                                      uint32_t smooth_samples) noexcept {
    control::CompSidechainConfig c = cfg;
    if (!control::is_valid_sc_source(c.source)) c.source = control::kScSrcInternal;
    c.freq_hz = std::clamp(c.freq_hz, 20.0f, 20000.0f);
    c.q = std::clamp(c.q, 0.3f, 10.0f);
    c.range_db = std::clamp(c.range_db, -60.0f, 0.0f);
    if (c == comp_sc_) return;

    if (c.source != comp_sc_.source || c.tap != comp_sc_.tap) {
        comp_sc_prev_src_ = comp_sc_.source;
        comp_sc_prev_tap_ = comp_sc_.tap;
        if (smooth_samples > 0) {
            comp_sc_xfade_.cur = 0.0f;
            comp_sc_xfade_.tgt = 0.0f;
            comp_sc_xfade_.step = 0.0f;
            comp_sc_xfade_.rem = 0;
            comp_sc_xfade_.set(1.0f, smooth_samples);
        } else {
            comp_sc_xfade_ = {1.0f, 1.0f, 0.0f, 0};
            comp_sc_prev_src_ = c.source;
            comp_sc_prev_tap_ = c.tap;
        }
    }
    if (c.filter_mode != comp_sc_.filter_mode ||
        c.freq_hz != comp_sc_.freq_hz ||
        c.q != comp_sc_.q) {
        comp_sc_svf_.set_params(sc_mode_to_svf(c.filter_mode),
                                static_cast<double>(c.freq_hz),
                                static_cast<double>(c.q),
                                0.0,
                                smooth_samples);
    }
    comp_min_gr_ = (c.range_db <= -59.5f) ? 0.0f : lsp::dspu::db_to_gain(c.range_db);
    comp_sc_ = c;
    const float lt = (gate_sc_.listen || comp_sc_.listen) ? 1.0f : 0.0f;
    listen_ramp_.set(lt, smooth_samples);
}

void ChannelStrip::build_sc_detector(float* dst,
                                     const float* self_sig,
                                     const float* ext_cur,
                                     const float* ext_prev,
                                     RampState& xfade,
                                     uint32_t nframes) noexcept {
    const float* cur_ptr = ext_cur ? ext_cur : self_sig;
    if (__builtin_expect(xfade.rem == 0, 1)) {
        std::memcpy(dst, cur_ptr, sizeof(float) * nframes);
        return;
    }
    const float* prev_ptr = ext_prev ? ext_prev : self_sig;
    for (uint32_t i = 0; i < nframes; ++i) {
        const float m = xfade.next();
        dst[i] = (1.0f - m) * prev_ptr[i] + m * cur_ptr[i];
    }
}

void ChannelStrip::capture_key_listen(float* dst_listen,
                                      const float* sig,
                                      bool& listen_written,
                                      uint32_t nframes) noexcept {
    if (!dst_listen) return;
    if (!listen_written) {
        for (uint32_t i = 0; i < nframes; ++i) {
            dst_listen[i] = sig[i] * listen_ramp_.next();
        }
        listen_written = true;
    } else {
        const float g = listen_ramp_.cur;
        for (uint32_t i = 0; i < nframes; ++i) {
            dst_listen[i] += sig[i] * g;
        }
    }
}

void ChannelStrip::advance_listen_ramp_if_unused(bool listen_written, uint32_t nframes) noexcept {
    if (!listen_written && listen_ramp_.rem > 0) {
        for (uint32_t i = 0; i < nframes; ++i) {
            (void)listen_ramp_.next();
        }
    }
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
    auto gsc = src.gate_sc_;
    gsc.listen = false;
    set_gate_sidechain(gsc, smooth_samples);
    auto csc = src.comp_sc_;
    csc.listen = false;
    set_comp_sidechain(csc, smooth_samples);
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
                                    float* out_pre_insert,
                                    float* out_slave_tap,
                                    bool slave_tap_post_inst_fx,
                                    const SidechainInputs* sc_in) noexcept {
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
    if (__builtin_expect(out_slave_tap != nullptr, 0)) {
        const float* tap_src = slave_tap_post_inst_fx ? src_in : in;
        std::memcpy(out_slave_tap, tap_src, sizeof(float) * nframes);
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
    bool listen_written = false;
    float* dst_listen = sc_in ? sc_in->out_listen : nullptr;
    const uint8_t* ord = kOrderTable[static_cast<uint8_t>(active_order_)];
    for (uint32_t s = 0; s < 3; ++s) {
        switch (ord[s]) {
            case 0: { // Gate (zero-cost self-detect fast path when SC inactive)
                const bool sc_fast =
                    (gate_sc_.source == control::kScSrcInternal) &&
                    (gate_sc_xfade_.rem == 0) &&
                    gate_sc_svf_.is_bypassed() &&
                    !gate_sc_.listen &&
                    !gate_sc_.duck;
                if (__builtin_expect(sc_fast, 1)) {
                    gate_.process(gr_buf_, env_buf_, scratch_a_, nframes);
                    float min_gate_gr = 1.0f;
                    for (uint32_t i = 0; i < nframes; ++i) {
                        const float gr = gr_buf_[i];
                        scratch_a_[i] *= gr;
                        if (gr < min_gate_gr) min_gate_gr = gr;
                    }
                    gate_gr_ = min_gate_gr;
                } else {
                    const float* ext_c = (sc_in && gate_sc_.source != control::kScSrcInternal) ? sc_in->gate_cur : nullptr;
                    const float* ext_p = sc_in ? sc_in->gate_prev : nullptr;
                    build_sc_detector(sc_buf_, scratch_a_, ext_c, ext_p, gate_sc_xfade_, nframes);
                    if (!gate_sc_svf_.is_bypassed()) {
                        gate_sc_svf_.process_float(sc_buf_, nframes);
                    }
                    if (gate_sc_.listen && dst_listen) {
                        capture_key_listen(dst_listen, sc_buf_, listen_written, nframes);
                    }
                    gate_.process(gr_buf_, env_buf_, sc_buf_, nframes);
                    float min_gate_gr = 1.0f;
                    if (!gate_sc_.duck) {
                        for (uint32_t i = 0; i < nframes; ++i) {
                            const float gr = gr_buf_[i];
                            scratch_a_[i] *= gr;
                            if (gr < min_gate_gr) min_gate_gr = gr;
                        }
                    } else {
                        const float r = gate_.reduction();
                        for (uint32_t i = 0; i < nframes; ++i) {
                            const float gr = gr_buf_[i];
                            float gr_eff = 1.0f;
                            if (r > 1e-6f) {
                                const float denom = (gr > r) ? gr : r;
                                gr_eff = std::clamp(r / denom, r, 1.0f);
                            } else {
                                gr_eff = std::clamp(1.0f - gr, 0.0f, 1.0f);
                            }
                            scratch_a_[i] *= gr_eff;
                            if (gr_eff < min_gate_gr) min_gate_gr = gr_eff;
                        }
                    }
                    gate_gr_ = min_gate_gr;
                }
                break;
            }
            case 1: { // 8-band Cytomic TPT SVF float64 EQ
                eq_.process_in_place(scratch_a_, nframes);
                break;
            }
            case 2: { // Compressor (zero-cost self-detect fast path when SC inactive)
                const bool sc_fast =
                    (comp_sc_.source == control::kScSrcInternal) &&
                    (comp_sc_xfade_.rem == 0) &&
                    comp_sc_svf_.is_bypassed() &&
                    !comp_sc_.listen &&
                    (comp_min_gr_ <= 0.0f);
                if (__builtin_expect(sc_fast, 1)) {
                    comp_.process(gr_buf_, env_buf_, scratch_a_, nframes);
                    float min_comp_gr = 1.0f;
                    for (uint32_t i = 0; i < nframes; ++i) {
                        const float gr = gr_buf_[i];
                        scratch_a_[i] *= gr;
                        if (gr < min_comp_gr) min_comp_gr = gr;
                    }
                    comp_gr_ = min_comp_gr;
                } else {
                    const float* ext_c = (sc_in && comp_sc_.source != control::kScSrcInternal) ? sc_in->comp_cur : nullptr;
                    const float* ext_p = sc_in ? sc_in->comp_prev : nullptr;
                    build_sc_detector(sc_buf_, scratch_a_, ext_c, ext_p, comp_sc_xfade_, nframes);
                    if (!comp_sc_svf_.is_bypassed()) {
                        comp_sc_svf_.process_float(sc_buf_, nframes);
                    }
                    if (comp_sc_.listen && dst_listen) {
                        capture_key_listen(dst_listen, sc_buf_, listen_written, nframes);
                    }
                    comp_.process(gr_buf_, env_buf_, sc_buf_, nframes);
                    const float min_cap = comp_min_gr_;
                    float min_comp_gr = 1.0f;
                    for (uint32_t i = 0; i < nframes; ++i) {
                        float gr = gr_buf_[i];
                        if (min_cap > 0.0f && gr < min_cap) gr = min_cap;
                        scratch_a_[i] *= gr;
                        if (gr < min_comp_gr) min_comp_gr = gr;
                    }
                    comp_gr_ = min_comp_gr;
                }
                break;
            }
        }
        if (s == 0) { capture_pre_ins(2, scratch_a_); ins_ch_[2].invoke(scratch_a_, nframes); } // INS-CH-03
        if (s == 1) { capture_pre_ins(3, scratch_a_); ins_ch_[3].invoke(scratch_a_, nframes); } // INS-CH-04
    }
    if (__builtin_expect(!listen_written && dst_listen != nullptr && listen_ramp_.cur > 0.0f, 0)) {
        std::memset(dst_listen, 0, sizeof(float) * nframes);
    }
    advance_listen_ramp_if_unused(listen_written, nframes);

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
                                         float* pre_ins_r,
                                         float* slave_tap_l,
                                         float* slave_tap_r,
                                         bool slave_tap_post_inst_fx_l,
                                         bool slave_tap_post_inst_fx_r,
                                         const SidechainInputs* sc_in) noexcept {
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
    if (__builtin_expect(slave_tap_l != nullptr, 0)) {
        std::memcpy(slave_tap_l, slave_tap_post_inst_fx_l ? src_l : in_l, sizeof(float) * nframes);
    }
    if (__builtin_expect(slave_tap_r != nullptr, 0)) {
        std::memcpy(slave_tap_r, slave_tap_post_inst_fx_r ? src_r : in_r, sizeof(float) * nframes);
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
    bool listen_written = false;
    float* dst_listen = sc_in ? sc_in->out_listen : nullptr;
    const uint8_t* ord = kOrderTable[static_cast<uint8_t>(left.active_order_)];
    for (uint32_t s = 0; s < 3; ++s) {
        switch (ord[s]) {
            case 0: { // Stereo-linked Gate
                const bool use_ext = (left.gate_sc_.source != control::kScSrcInternal) ||
                                     (left.gate_sc_xfade_.rem > 0);
                const bool sc_fast = !use_ext &&
                                     left.gate_sc_svf_.is_bypassed() &&
                                     !left.gate_sc_.listen &&
                                     !left.gate_sc_.duck;
                if (__builtin_expect(sc_fast, 1)) {
                    for (uint32_t i = 0; i < nframes; ++i) {
                        const float al = std::fabs(left.scratch_a_[i]);
                        const float ar = std::fabs(right.scratch_a_[i]);
                        left.sc_buf_[i] = (al > ar) ? al : ar;
                    }
                } else if (use_ext) {
                    const float* ext_c = (sc_in && left.gate_sc_.source != control::kScSrcInternal) ? sc_in->gate_cur : nullptr;
                    const float* ext_p = sc_in ? sc_in->gate_prev : nullptr;
                    for (uint32_t i = 0; i < nframes; ++i) {
                        right.env_buf_[i] = 0.5f * (left.scratch_a_[i] + right.scratch_a_[i]);
                    }
                    left.build_sc_detector(left.sc_buf_, right.env_buf_, ext_c, ext_p, left.gate_sc_xfade_, nframes);
                    if (!left.gate_sc_svf_.is_bypassed()) {
                        left.gate_sc_svf_.process_float(left.sc_buf_, nframes);
                    }
                    if (left.gate_sc_.listen && dst_listen) {
                        left.capture_key_listen(dst_listen, left.sc_buf_, listen_written, nframes);
                    }
                } else {
                    std::memcpy(left.sc_buf_, left.scratch_a_, sizeof(float) * nframes);
                    std::memcpy(right.sc_buf_, right.scratch_a_, sizeof(float) * nframes);
                    if (!left.gate_sc_svf_.is_bypassed()) {
                        left.gate_sc_svf_.process_float(left.sc_buf_, nframes);
                        right.gate_sc_svf_.process_float(right.sc_buf_, nframes);
                    }
                    if (left.gate_sc_.listen && dst_listen) {
                        for (uint32_t i = 0; i < nframes; ++i) {
                            right.env_buf_[i] = 0.5f * (left.sc_buf_[i] + right.sc_buf_[i]);
                        }
                        left.capture_key_listen(dst_listen, right.env_buf_, listen_written, nframes);
                    }
                    for (uint32_t i = 0; i < nframes; ++i) {
                        const float al = std::fabs(left.sc_buf_[i]);
                        const float ar = std::fabs(right.sc_buf_[i]);
                        left.sc_buf_[i] = (al > ar) ? al : ar;
                    }
                }
                left.gate_.process(left.gr_buf_, left.env_buf_, left.sc_buf_, nframes);
                float min_gate_gr = 1.0f;
                if (!left.gate_sc_.duck) {
                    for (uint32_t i = 0; i < nframes; ++i) {
                        const float gr = left.gr_buf_[i];
                        left.scratch_a_[i] *= gr;
                        right.scratch_a_[i] *= gr;
                        if (gr < min_gate_gr) min_gate_gr = gr;
                    }
                } else {
                    const float r = left.gate_.reduction();
                    for (uint32_t i = 0; i < nframes; ++i) {
                        const float gr = left.gr_buf_[i];
                        float gr_eff = 1.0f;
                        if (r > 1e-6f) {
                            const float denom = (gr > r) ? gr : r;
                            gr_eff = std::clamp(r / denom, r, 1.0f);
                        } else {
                            gr_eff = std::clamp(1.0f - gr, 0.0f, 1.0f);
                        }
                        left.scratch_a_[i] *= gr_eff;
                        right.scratch_a_[i] *= gr_eff;
                        if (gr_eff < min_gate_gr) min_gate_gr = gr_eff;
                    }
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
                const bool use_ext = (left.comp_sc_.source != control::kScSrcInternal) ||
                                     (left.comp_sc_xfade_.rem > 0);
                const bool sc_fast = !use_ext &&
                                     left.comp_sc_svf_.is_bypassed() &&
                                     !left.comp_sc_.listen &&
                                     (left.comp_min_gr_ <= 0.0f);
                if (__builtin_expect(sc_fast, 1)) {
                    for (uint32_t i = 0; i < nframes; ++i) {
                        const float al = std::fabs(left.scratch_a_[i]);
                        const float ar = std::fabs(right.scratch_a_[i]);
                        left.sc_buf_[i] = (al > ar) ? al : ar;
                    }
                } else if (use_ext) {
                    const float* ext_c = (sc_in && left.comp_sc_.source != control::kScSrcInternal) ? sc_in->comp_cur : nullptr;
                    const float* ext_p = sc_in ? sc_in->comp_prev : nullptr;
                    for (uint32_t i = 0; i < nframes; ++i) {
                        right.env_buf_[i] = 0.5f * (left.scratch_a_[i] + right.scratch_a_[i]);
                    }
                    left.build_sc_detector(left.sc_buf_, right.env_buf_, ext_c, ext_p, left.comp_sc_xfade_, nframes);
                    if (!left.comp_sc_svf_.is_bypassed()) {
                        left.comp_sc_svf_.process_float(left.sc_buf_, nframes);
                    }
                    if (left.comp_sc_.listen && dst_listen) {
                        left.capture_key_listen(dst_listen, left.sc_buf_, listen_written, nframes);
                    }
                } else {
                    std::memcpy(left.sc_buf_, left.scratch_a_, sizeof(float) * nframes);
                    std::memcpy(right.sc_buf_, right.scratch_a_, sizeof(float) * nframes);
                    if (!left.comp_sc_svf_.is_bypassed()) {
                        left.comp_sc_svf_.process_float(left.sc_buf_, nframes);
                        right.comp_sc_svf_.process_float(right.sc_buf_, nframes);
                    }
                    if (left.comp_sc_.listen && dst_listen) {
                        for (uint32_t i = 0; i < nframes; ++i) {
                            right.env_buf_[i] = 0.5f * (left.sc_buf_[i] + right.sc_buf_[i]);
                        }
                        left.capture_key_listen(dst_listen, right.env_buf_, listen_written, nframes);
                    }
                    for (uint32_t i = 0; i < nframes; ++i) {
                        const float al = std::fabs(left.sc_buf_[i]);
                        const float ar = std::fabs(right.sc_buf_[i]);
                        left.sc_buf_[i] = (al > ar) ? al : ar;
                    }
                }
                left.comp_.process(left.gr_buf_, left.env_buf_, left.sc_buf_, nframes);
                const float min_cap = left.comp_min_gr_;
                float min_comp_gr = 1.0f;
                for (uint32_t i = 0; i < nframes; ++i) {
                    float gr = left.gr_buf_[i];
                    if (min_cap > 0.0f && gr < min_cap) gr = min_cap;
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
    if (__builtin_expect(!listen_written && dst_listen != nullptr && left.listen_ramp_.cur > 0.0f, 0)) {
        std::memset(dst_listen, 0, sizeof(float) * nframes);
    }
    left.advance_listen_ramp_if_unused(listen_written, nframes);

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

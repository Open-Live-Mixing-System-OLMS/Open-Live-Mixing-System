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

#include <cmath>
#include <cstring>

#include <lsp-plug.in/dsp-units/units.h>

namespace olms::dsp {

namespace {

constexpr float kHalfPi = 1.5707963267948966f;

inline float clamp_pan(float p) noexcept {
    if (p < -1.0f) return -1.0f;
    if (p > 1.0f) return 1.0f;
    return p;
}

} // namespace

void ChannelStrip::update_pan_gains() noexcept {
    // Equal-power (-3 dB center) pan law
    const float angle = (pan_cur_ + 1.0f) * 0.5f * kHalfPi;
    pan_l_ = std::cos(angle);
    pan_r_ = std::sin(angle);
}

bool ChannelStrip::init(double sample_rate) noexcept {
    const size_t sr = static_cast<size_t>(sample_rate);

    // 1. Gate: live vocal/instrument gate with hysteresis & hold
    gate_.set_sample_rate(sr);
    gate_.set_threshold(
        lsp::dspu::db_to_gain(-42.0f),
        lsp::dspu::db_to_gain(-48.0f)
    );
    gate_.set_zone(lsp::dspu::db_to_gain(-6.0f), lsp::dspu::db_to_gain(-6.0f));
    gate_.set_reduction(lsp::dspu::db_to_gain(-24.0f));
    gate_.set_attack(1.5f);
    gate_.set_hold(25.0f);
    gate_.set_release(120.0f);
    gate_.update_settings();

    // 2. 8-band IIR Equalizer (strictly 0-sample algorithmic latency)
    if (!eq_.init(kEqBands, 0, nullptr)) {
        return false;
    }
    eq_.set_sample_rate(sr);
    eq_.set_mode(lsp::dspu::EQM_IIR);
    eq_.set_smooth(false);

    const EqBandParams bands[kEqBands] = {
        {lsp::dspu::FLT_BT_BWC_HIPASS,  2, 80.0f,    0.0f,  0.707f, true},
        {lsp::dspu::FLT_MT_RLC_LOSHELF, 1, 120.0f,   0.5f,  0.707f, true},
        {lsp::dspu::FLT_MT_RLC_BELL,    1, 280.0f,  -1.5f,  1.2f,   true},
        {lsp::dspu::FLT_MT_RLC_BELL,    1, 800.0f,   0.0f,  1.0f,   true},
        {lsp::dspu::FLT_MT_RLC_BELL,    1, 2500.0f,  1.2f,  1.1f,   true},
        {lsp::dspu::FLT_MT_RLC_BELL,    1, 5000.0f,  0.8f,  1.0f,   true},
        {lsp::dspu::FLT_MT_RLC_HISHELF, 1, 10000.0f, 1.0f,  0.707f, true},
        {lsp::dspu::FLT_BT_BWC_LOPASS,  2, 18000.0f, 0.0f,  0.707f, true},
    };
    for (uint32_t i = 0; i < kEqBands; ++i) {
        set_eq_band(i, bands[i]);
    }

    // 3. Compressor: downward 3:1 with soft knee (strictly 0-sample latency)
    comp_.set_sample_rate(sr);
    comp_.set_mode(lsp::dspu::CM_DOWNWARD);
    comp_.set_threshold(
        lsp::dspu::db_to_gain(-18.0f),
        lsp::dspu::db_to_gain(-24.0f)
    );
    comp_.set_knee(lsp::dspu::db_to_gain(6.0f));
    comp_.set_ratio(3.0f);
    comp_.set_attack(5.0f);
    comp_.set_release(80.0f);
    comp_.set_hold(0.0f);
    comp_.update_settings();

    trim_ramp_ = {1.0f, 1.0f, 0.0f, 0};
    fader_ramp_ = {1.0f, 1.0f, 0.0f, 0};
    pan_ramp_ = {0.0f, 0.0f, 0.0f, 0};
    trim_cur_ = 1.0f;
    fader_cur_ = 1.0f;
    fader_tgt_ = 1.0f;
    last_unmuted_gain_ = 1.0f;
    pan_cur_ = 0.0f;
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
    std::memset(scratch_b_, 0, sizeof(scratch_b_));
    std::memset(gr_buf_, 0, sizeof(gr_buf_));
    std::memset(env_buf_, 0, sizeof(env_buf_));
    std::memset(sc_buf_, 0, sizeof(sc_buf_));
    return eq_.get_latency() == 0;
}

void ChannelStrip::destroy() noexcept {
    eq_.destroy();
    gate_.destroy();
    comp_.destroy();
}

void ChannelStrip::set_eq_band(uint32_t band, const EqBandParams& params) noexcept {
    if (band >= kEqBands) {
        return;
    }
    lsp::dspu::filter_params_t fp{};
    fp.nType = params.enabled ? params.type : lsp::dspu::FLT_NONE;
    fp.nSlope = params.slope;
    fp.fFreq = params.freq;
    fp.fFreq2 = params.freq;
    fp.fGain = lsp::dspu::db_to_gain(params.gain_db);
    fp.fQuality = params.q;
    eq_.set_params(band, &fp);
}

void ChannelStrip::set_gate(float open_db, float close_db, float reduction_db,
                            float attack_ms, float hold_ms, float release_ms) noexcept {
    gate_.set_threshold(lsp::dspu::db_to_gain(open_db), lsp::dspu::db_to_gain(close_db));
    gate_.set_reduction(lsp::dspu::db_to_gain(reduction_db));
    gate_.set_attack(attack_ms);
    gate_.set_hold(hold_ms);
    gate_.set_release(release_ms);
    gate_.update_settings();
}

void ChannelStrip::set_comp(float thresh_db, float knee_db, float ratio,
                            float attack_ms, float release_ms, float hold_ms) noexcept {
    comp_.set_threshold(lsp::dspu::db_to_gain(thresh_db), lsp::dspu::db_to_gain(thresh_db - 6.0f));
    comp_.set_knee(lsp::dspu::db_to_gain(knee_db));
    comp_.set_ratio(ratio);
    comp_.set_attack(attack_ms);
    comp_.set_release(release_ms);
    comp_.set_hold(hold_ms);
    comp_.update_settings();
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
}

void ChannelStrip::apply_targets(float trim_linear,
                                 bool polarity_invert,
                                 float effective_post_gain,
                                 float pan,
                                 bool solo_pfl,
                                 bool solo_afl,
                                 uint32_t ramp_samples) noexcept {
    trim_ramp_.set(trim_linear, ramp_samples);
    polarity_ = polarity_invert ? -1.0f : 1.0f;
    fader_tgt_ = effective_post_gain;
    fader_ramp_.set(effective_post_gain, ramp_samples);
    muted_ = (effective_post_gain == 0.0f);
    pan_ramp_.set(clamp_pan(pan), ramp_samples);
    solo_pfl_ = solo_pfl;
    solo_afl_ = solo_afl;
}

void ChannelStrip::process(const float* in, float* out, uint32_t nframes) noexcept {
    process_pre_post(in, scratch_b_, out, nframes);
}

void ChannelStrip::process_pre_post(const float* in,
                                    float* out_pre,
                                    float* out_post,
                                    uint32_t nframes) noexcept {
    if (nframes == 0 || nframes > kMaxBlock) {
        return;
    }

    // 1. Input trim + polarity invert (smoothed)
    const float pol = polarity_;
    if (trim_ramp_.rem == 0) {
        const float tg = trim_ramp_.cur * pol;
        for (uint32_t i = 0; i < nframes; ++i) {
            scratch_a_[i] = in[i] * tg;
        }
        trim_cur_ = trim_ramp_.cur;
    } else {
        for (uint32_t i = 0; i < nframes; ++i) {
            const float tr = trim_ramp_.next();
            scratch_a_[i] = in[i] * tr * pol;
        }
        trim_cur_ = trim_ramp_.cur;
    }

    // 2. Gate (returns VCA gain curve in gr_buf_; apply multiplicatively)
    gate_.process(gr_buf_, env_buf_, scratch_a_, nframes);
    float min_gate_gr = 1.0f;
    for (uint32_t i = 0; i < nframes; ++i) {
        const float gr = gr_buf_[i];
        scratch_a_[i] *= gr;
        if (gr < min_gate_gr) min_gate_gr = gr;
    }
    gate_gr_ = min_gate_gr;

    // 3. 8-band IIR Equalizer (0-sample algorithmic latency)
    eq_.process(scratch_b_, scratch_a_, nframes);

    // 4. Compressor (returns VCA gain curve in gr_buf_; apply multiplicatively -> pre-fader tap)
    comp_.process(gr_buf_, env_buf_, scratch_b_, nframes);
    float min_comp_gr = 1.0f;
    float pre_pk = 0.0f;
    for (uint32_t i = 0; i < nframes; ++i) {
        const float gr = gr_buf_[i];
        const float s = scratch_b_[i] * gr;
        out_pre[i] = s;
        if (gr < min_comp_gr) min_comp_gr = gr;
        const float a = std::fabs(s);
        if (a > pre_pk) pre_pk = a;
    }
    comp_gr_ = min_comp_gr;
    pre_peak_ = pre_pk;

    // 5. Update pan ramp
    if (pan_ramp_.rem > 0) {
        for (uint32_t i = 0; i < nframes; ++i) {
            pan_cur_ = pan_ramp_.next();
        }
        update_pan_gains();
    }

    // 6. Post-fader smoothed gain (includes Mute / VCA / Mute Group) + metering
    float pk = 0.0f;
    float sum_sq = 0.0f;
    if (fader_ramp_.rem == 0) {
        const float g = fader_ramp_.cur;
        fader_cur_ = g;
        if (g == 0.0f) {
            std::memset(out_post, 0, sizeof(float) * nframes);
            peak_ = 0.0f;
            rms_ = 0.0f;
            return;
        }
        for (uint32_t i = 0; i < nframes; ++i) {
            const float s = out_pre[i] * g;
            out_post[i] = s;
            const float a = std::fabs(s);
            if (a > pk) pk = a;
            sum_sq += s * s;
        }
    } else {
        for (uint32_t i = 0; i < nframes; ++i) {
            const float g = fader_ramp_.next();
            const float s = out_pre[i] * g;
            out_post[i] = s;
            const float a = std::fabs(s);
            if (a > pk) pk = a;
            sum_sq += s * s;
        }
        fader_cur_ = fader_ramp_.cur;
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
                                         uint32_t nframes) noexcept {
    if (nframes == 0 || nframes > kMaxBlock) {
        return;
    }

    // 1. Trim + polarity on L and R
    const float pol_l = left.polarity_;
    const float pol_r = right.polarity_;
    for (uint32_t i = 0; i < nframes; ++i) {
        left.scratch_a_[i] = in_l[i] * left.trim_ramp_.next() * pol_l;
        right.scratch_a_[i] = in_r[i] * right.trim_ramp_.next() * pol_r;
        const float al = std::fabs(left.scratch_a_[i]);
        const float ar = std::fabs(right.scratch_a_[i]);
        left.sc_buf_[i] = (al > ar) ? al : ar;
    }
    left.trim_cur_ = left.trim_ramp_.cur;
    right.trim_cur_ = right.trim_ramp_.cur;

    // 2. Stereo-linked Gate (shared max(|L|, |R|) sidechain detector)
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

    // 3. Independent L/R 8-band IIR EQ (mirrored params set off-RT)
    left.eq_.process(left.scratch_b_, left.scratch_a_, nframes);
    right.eq_.process(right.scratch_b_, right.scratch_a_, nframes);

    // 4. Stereo-linked Compressor (shared max(|L|, |R|) sidechain detector)
    for (uint32_t i = 0; i < nframes; ++i) {
        const float al = std::fabs(left.scratch_b_[i]);
        const float ar = std::fabs(right.scratch_b_[i]);
        left.sc_buf_[i] = (al > ar) ? al : ar;
    }
    left.comp_.process(left.gr_buf_, left.env_buf_, left.sc_buf_, nframes);
    float min_comp_gr = 1.0f;
    float pre_pk_l = 0.0f;
    float pre_pk_r = 0.0f;
    for (uint32_t i = 0; i < nframes; ++i) {
        const float gr = left.gr_buf_[i];
        const float sl = left.scratch_b_[i] * gr;
        const float sr = right.scratch_b_[i] * gr;
        pre_l[i] = sl;
        pre_r[i] = sr;
        if (gr < min_comp_gr) min_comp_gr = gr;
        const float al = std::fabs(sl);
        const float ar = std::fabs(sr);
        if (al > pre_pk_l) pre_pk_l = al;
        if (ar > pre_pk_r) pre_pk_r = ar;
    }
    left.comp_gr_ = min_comp_gr;
    right.comp_gr_ = min_comp_gr;
    left.pre_peak_ = pre_pk_l;
    right.pre_peak_ = pre_pk_r;

    // 5. Pan ramps
    if (left.pan_ramp_.rem > 0) {
        for (uint32_t i = 0; i < nframes; ++i) left.pan_cur_ = left.pan_ramp_.next();
        left.update_pan_gains();
    }
    if (right.pan_ramp_.rem > 0) {
        for (uint32_t i = 0; i < nframes; ++i) right.pan_cur_ = right.pan_ramp_.next();
        right.update_pan_gains();
    }

    // 6. Post-fader smoothed gain + metering
    auto apply_post = [&](ChannelStrip& st, const float* pre, float* post) noexcept {
        float pk = 0.0f;
        float sum_sq = 0.0f;
        for (uint32_t i = 0; i < nframes; ++i) {
            const float g = st.fader_ramp_.next();
            const float s = pre[i] * g;
            post[i] = s;
            const float a = std::fabs(s);
            if (a > pk) pk = a;
            sum_sq += s * s;
        }
        st.fader_cur_ = st.fader_ramp_.cur;
        st.peak_ = pk;
        st.rms_ = std::sqrt(sum_sq / static_cast<float>(nframes));
    };
    apply_post(left, pre_l, post_l);
    apply_post(right, pre_r, post_r);
}

} // namespace olms::dsp

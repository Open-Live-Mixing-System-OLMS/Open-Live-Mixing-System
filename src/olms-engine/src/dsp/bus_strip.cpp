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

#include "dsp/bus_strip.hpp"

#include <cmath>
#include <cstring>

#include <lsp-plug.in/dsp-units/units.h>

namespace olms::dsp {

namespace {

constexpr float kDimLinear = 0.1f; // -20 dB Monitor Dim

inline float clamp_pan(float p) noexcept {
    if (p < -1.0f) return -1.0f;
    if (p > 1.0f) return 1.0f;
    return p;
}

} // namespace

void BusStrip::update_balance() noexcept {
    // Stereo balance control (center = unity 1.0 / 1.0)
    if (pan_cur_ <= 0.0f) {
        bal_l_ = 1.0f;
        bal_r_ = 1.0f + pan_cur_;
    } else {
        bal_l_ = 1.0f - pan_cur_;
        bal_r_ = 1.0f;
    }
}

bool BusStrip::init(double sample_rate,
                    bool stereo,
                    bool with_eq,
                    bool active_default) noexcept {
    sample_rate_ = (sample_rate > 0.0) ? sample_rate : 48000.0;
    stereo_ = stereo;
    active_ = active_default;
    eq_bypass_ = true; // bypassed by default (e.g. Media A/B per ADR-012)
    eq_allocated_ = false;
    limiter_enabled_ = false;
    limiter_env_gr_ = 1.0f;
    limiter_gr_ = 1.0f;

    trim_ramp_ = {1.0f, 1.0f, 0.0f, 0};
    gain_ramp_ = {1.0f, 1.0f, 0.0f, 0};
    pan_ramp_ = {0.0f, 0.0f, 0.0f, 0};
    dim_ramp_ = {1.0f, 1.0f, 0.0f, 0};
    pan_cur_ = 0.0f;
    gain_tgt_ = 1.0f;
    update_balance();
    solo_pfl_ = false;
    solo_afl_ = false;
    peak_l_ = peak_r_ = 0.0f;
    rms_l_ = rms_r_ = 0.0f;

    set_limiter(false, 0.9885531f, 60.0f);

    if (with_eq) {
        const size_t sr = static_cast<size_t>(sample_rate_);
        if (!eq_l_.init(kEqBands, 0, nullptr)) {
            return false;
        }
        eq_l_.set_sample_rate(sr);
        eq_l_.set_mode(lsp::dspu::EQM_IIR);
        eq_l_.set_smooth(false);

        if (stereo_) {
            if (!eq_r_.init(kEqBands, 0, nullptr)) {
                eq_l_.destroy();
                return false;
            }
            eq_r_.set_sample_rate(sr);
            eq_r_.set_mode(lsp::dspu::EQM_IIR);
            eq_r_.set_smooth(false);
        }

        const EqBandParams defaults[kEqBands] = {
            {lsp::dspu::FLT_BT_BWC_HIPASS,  2, 30.0f,    0.0f, 0.707f, false},
            {lsp::dspu::FLT_MT_RLC_LOSHELF, 1, 100.0f,   0.0f, 0.707f, true},
            {lsp::dspu::FLT_MT_RLC_BELL,    1, 250.0f,   0.0f, 1.0f,   true},
            {lsp::dspu::FLT_MT_RLC_BELL,    1, 700.0f,   0.0f, 1.0f,   true},
            {lsp::dspu::FLT_MT_RLC_BELL,    1, 2000.0f,  0.0f, 1.0f,   true},
            {lsp::dspu::FLT_MT_RLC_BELL,    1, 5000.0f,  0.0f, 1.0f,   true},
            {lsp::dspu::FLT_MT_RLC_HISHELF, 1, 10000.0f, 0.0f, 0.707f, true},
            {lsp::dspu::FLT_BT_BWC_LOPASS,  2, 20000.0f, 0.0f, 0.707f, false},
        };
        eq_allocated_ = true;
        for (uint32_t i = 0; i < kEqBands; ++i) {
            set_eq_band(i, defaults[i]);
        }
        if (eq_l_.get_latency() != 0 || (stereo_ && eq_r_.get_latency() != 0)) {
            destroy();
            return false;
        }
    }

    std::memset(scratch_l_, 0, sizeof(scratch_l_));
    std::memset(scratch_r_, 0, sizeof(scratch_r_));
    return true;
}

void BusStrip::destroy() noexcept {
    if (eq_allocated_) {
        eq_l_.destroy();
        if (stereo_) {
            eq_r_.destroy();
        }
        eq_allocated_ = false;
    }
}

void BusStrip::set_eq_band(uint32_t band, const EqBandParams& params) noexcept {
    if (!eq_allocated_ || band >= kEqBands) {
        return;
    }
    lsp::dspu::filter_params_t fp{};
    fp.nType = params.enabled ? params.type : lsp::dspu::FLT_NONE;
    fp.nSlope = params.slope;
    fp.fFreq = params.freq;
    fp.fFreq2 = params.freq;
    fp.fGain = lsp::dspu::db_to_gain(params.gain_db);
    fp.fQuality = params.q;
    eq_l_.set_params(band, &fp);
    if (stereo_) {
        eq_r_.set_params(band, &fp);
    }
}

void BusStrip::set_limiter(bool enabled, float ceiling_linear, float release_ms) noexcept {
    limiter_enabled_ = enabled;
    limiter_ceiling_ = (ceiling_linear > 0.01f) ? ceiling_linear : 0.01f;
    const float rel_samples = (release_ms > 1.0f ? release_ms : 1.0f) * 0.001f *
                              static_cast<float>(sample_rate_);
    limiter_release_coeff_ = std::exp(-1.0f / rel_samples);
    if (!enabled) {
        limiter_env_gr_ = 1.0f;
        limiter_gr_ = 1.0f;
    }
}

void BusStrip::apply_targets(float trim_linear,
                             float effective_gain,
                             float pan,
                             bool dim,
                             bool solo_pfl,
                             bool solo_afl,
                             uint32_t ramp_samples) noexcept {
    trim_ramp_.set(trim_linear, ramp_samples);
    gain_tgt_ = effective_gain;
    gain_ramp_.set(effective_gain, ramp_samples);
    pan_ramp_.set(clamp_pan(pan), ramp_samples);
    dim_ramp_.set(dim ? kDimLinear : 1.0f, ramp_samples);
    solo_pfl_ = solo_pfl;
    solo_afl_ = solo_afl;
}

inline float BusStrip::limit_sample_zero_lat(float s, float& min_gr) noexcept {
    const float a = std::fabs(s);
    const float target_gr = (a > limiter_ceiling_) ? (limiter_ceiling_ / a) : 1.0f;
    if (target_gr < limiter_env_gr_) {
        // Instant attack -> strictly 0-sample algorithmic latency
        limiter_env_gr_ = target_gr;
    } else {
        limiter_env_gr_ = limiter_release_coeff_ * limiter_env_gr_ +
                          (1.0f - limiter_release_coeff_) * target_gr;
    }
    if (limiter_env_gr_ < min_gr) {
        min_gr = limiter_env_gr_;
    }
    float y = s * limiter_env_gr_;
    if (y > limiter_ceiling_) y = limiter_ceiling_;
    else if (y < -limiter_ceiling_) y = -limiter_ceiling_;
    return y;
}

void BusStrip::process_mono(const float* in, float* out, uint32_t nframes) noexcept {
    if (nframes == 0 || nframes > kMaxBlock) {
        return;
    }
    if (!active_) {
        std::memset(out, 0, sizeof(float) * nframes);
        peak_l_ = peak_r_ = 0.0f;
        rms_l_ = rms_r_ = 0.0f;
        limiter_gr_ = 1.0f;
        return;
    }

    const float* src = in;
    if (eq_allocated_ && !eq_bypass_) {
        for (uint32_t i = 0; i < nframes; ++i) {
            scratch_l_[i] = in[i] * trim_ramp_.next();
        }
        eq_l_.process(out, scratch_l_, nframes);
        src = out;
    }

    float pk = 0.0f;
    float sum_sq = 0.0f;
    float min_gr = 1.0f;
    const bool use_trim = !(eq_allocated_ && !eq_bypass_);
    const bool use_lim = limiter_enabled_;

    for (uint32_t i = 0; i < nframes; ++i) {
        const float tr = use_trim ? trim_ramp_.next() : 1.0f;
        const float g = gain_ramp_.next() * dim_ramp_.next();
        float s = src[i] * tr * g;
        if (use_lim) {
            s = limit_sample_zero_lat(s, min_gr);
        }
        out[i] = s;
        const float a = std::fabs(s);
        if (a > pk) pk = a;
        sum_sq += s * s;
    }
    peak_l_ = peak_r_ = pk;
    rms_l_ = rms_r_ = std::sqrt(sum_sq / static_cast<float>(nframes));
    limiter_gr_ = use_lim ? min_gr : 1.0f;
}

void BusStrip::process_stereo(const float* in_l,
                              const float* in_r,
                              float* out_l,
                              float* out_r,
                              uint32_t nframes) noexcept {
    if (nframes == 0 || nframes > kMaxBlock) {
        return;
    }
    if (!active_) {
        std::memset(out_l, 0, sizeof(float) * nframes);
        std::memset(out_r, 0, sizeof(float) * nframes);
        peak_l_ = peak_r_ = 0.0f;
        rms_l_ = rms_r_ = 0.0f;
        limiter_gr_ = 1.0f;
        return;
    }

    const float* src_l = in_l;
    const float* src_r = in_r;
    const bool do_eq = eq_allocated_ && !eq_bypass_ && stereo_;
    if (do_eq) {
        for (uint32_t i = 0; i < nframes; ++i) {
            const float tr = trim_ramp_.next();
            scratch_l_[i] = in_l[i] * tr;
            scratch_r_[i] = in_r[i] * tr;
        }
        eq_l_.process(out_l, scratch_l_, nframes);
        eq_r_.process(out_r, scratch_r_, nframes);
        src_l = out_l;
        src_r = out_r;
    }

    float pkl = 0.0f;
    float pkr = 0.0f;
    float sql = 0.0f;
    float sqr = 0.0f;
    float min_gr = 1.0f;
    const bool use_trim = !do_eq;
    const bool use_lim = limiter_enabled_;

    for (uint32_t i = 0; i < nframes; ++i) {
        if (pan_ramp_.rem > 0) {
            pan_cur_ = pan_ramp_.next();
            update_balance();
        }
        const float tr = use_trim ? trim_ramp_.next() : 1.0f;
        const float g = gain_ramp_.next() * dim_ramp_.next();
        float sl = src_l[i] * tr * g * bal_l_;
        float sr = src_r[i] * tr * g * bal_r_;
        if (use_lim) {
            // Stereo-linked 0-latency peak detector
            const float al = std::fabs(sl);
            const float ar = std::fabs(sr);
            const float peak = (al > ar) ? al : ar;
            const float target_gr = (peak > limiter_ceiling_) ? (limiter_ceiling_ / peak) : 1.0f;
            if (target_gr < limiter_env_gr_) {
                limiter_env_gr_ = target_gr;
            } else {
                limiter_env_gr_ = limiter_release_coeff_ * limiter_env_gr_ +
                                  (1.0f - limiter_release_coeff_) * target_gr;
            }
            if (limiter_env_gr_ < min_gr) {
                min_gr = limiter_env_gr_;
            }
            sl *= limiter_env_gr_;
            sr *= limiter_env_gr_;
            if (sl > limiter_ceiling_) sl = limiter_ceiling_;
            else if (sl < -limiter_ceiling_) sl = -limiter_ceiling_;
            if (sr > limiter_ceiling_) sr = limiter_ceiling_;
            else if (sr < -limiter_ceiling_) sr = -limiter_ceiling_;
        }
        out_l[i] = sl;
        out_r[i] = sr;
        const float al = std::fabs(sl);
        const float ar = std::fabs(sr);
        if (al > pkl) pkl = al;
        if (ar > pkr) pkr = ar;
        sql += sl * sl;
        sqr += sr * sr;
    }

    peak_l_ = pkl;
    peak_r_ = pkr;
    const float inv_n = 1.0f / static_cast<float>(nframes);
    rms_l_ = std::sqrt(sql * inv_n);
    rms_r_ = std::sqrt(sqr * inv_n);
    limiter_gr_ = use_lim ? min_gr : 1.0f;
}

} // namespace olms::dsp

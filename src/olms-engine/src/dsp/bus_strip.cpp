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
                    bool active_default,
                    bool is_master) noexcept {
    sample_rate_ = (sample_rate > 0.0) ? sample_rate : 48000.0;
    stereo_ = stereo;
    is_master_ = is_master;
    active_ = active_default;
    eq_bypass_ = true; // bypassed by default (e.g. Media A/B per ADR-012)
    eq_allocated_ = false;
    limiter_enabled_ = false;
    limiter_env_gr_ = 1.0f;
    limiter_gr_ = 1.0f;

    pre_insert_mono_.clear();
    post_insert_mono_.clear();
    pre_insert_stereo_.clear();
    post_insert_stereo_.clear();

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
        eq_l_.init(sample_rate_);
        if (stereo_) {
            eq_r_.init(sample_rate_);
        }
        const EqBandParams defaults[kEqBands] = {
            {SvfMode::HighPass,  2, 30.0f,    0.0f, 0.707f, false},
            {SvfMode::LowShelf,  1, 100.0f,   0.0f, 0.707f, true},
            {SvfMode::Bell,      1, 250.0f,   0.0f, 1.0f,   true},
            {SvfMode::Bell,      1, 700.0f,   0.0f, 1.0f,   true},
            {SvfMode::Bell,      1, 2000.0f,  0.0f, 1.0f,   true},
            {SvfMode::Bell,      1, 5000.0f,  0.0f, 1.0f,   true},
            {SvfMode::HighShelf, 1, 10000.0f, 0.0f, 0.707f, true},
            {SvfMode::LowPass,   2, 20000.0f, 0.0f, 0.707f, false},
        };
        eq_allocated_ = true;
        for (uint32_t i = 0; i < kEqBands; ++i) {
            set_eq_band(i, defaults[i], 0);
        }
    }

    std::memset(scratch_l_, 0, sizeof(scratch_l_));
    std::memset(scratch_r_, 0, sizeof(scratch_r_));
    return true;
}

void BusStrip::destroy() noexcept {
    pre_insert_mono_.clear();
    post_insert_mono_.clear();
    pre_insert_stereo_.clear();
    post_insert_stereo_.clear();
    eq_allocated_ = false;
}

void BusStrip::set_eq_band(uint32_t band,
                           const EqBandParams& params,
                           uint32_t smooth_samples) noexcept {
    if (!eq_allocated_ || band >= kEqBands) {
        return;
    }
    eq_l_.set_band(band, params, smooth_samples);
    if (stereo_) {
        eq_r_.set_band(band, params, smooth_samples);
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
    const bool do_eq = eq_allocated_ && !eq_bypass_;
    const bool do_pre = pre_insert_mono_.is_active();
    const bool trimmed = do_eq || do_pre;

    if (trimmed) {
        for (uint32_t i = 0; i < nframes; ++i) {
            scratch_l_[i] = in[i] * trim_ramp_.next();
        }
        if (do_eq) {
            eq_l_.process_in_place(scratch_l_, nframes);
        }
        if (do_pre) {
            pre_insert_mono_.invoke(scratch_l_, nframes);
        }
        src = scratch_l_;
    }

    float min_gr = 1.0f;
    const bool use_trim = !trimmed;
    const bool use_lim = limiter_enabled_;
    float pk = 0.0f;
    float sum_sq = 0.0f;

    if (!post_insert_mono_.is_active()) {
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
    } else {
        for (uint32_t i = 0; i < nframes; ++i) {
            const float tr = use_trim ? trim_ramp_.next() : 1.0f;
            const float g = gain_ramp_.next() * dim_ramp_.next();
            float s = src[i] * tr * g;
            if (use_lim) {
                s = limit_sample_zero_lat(s, min_gr);
            }
            out[i] = s;
        }
        post_insert_mono_.invoke(out, nframes);
        for (uint32_t i = 0; i < nframes; ++i) {
            const float s = out[i];
            const float a = std::fabs(s);
            if (a > pk) pk = a;
            sum_sq += s * s;
        }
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
    const bool do_pre_non_master = !is_master_ && pre_insert_stereo_.is_active();
    const bool trimmed = do_eq || do_pre_non_master;

    if (trimmed) {
        for (uint32_t i = 0; i < nframes; ++i) {
            const float tr = trim_ramp_.next();
            scratch_l_[i] = in_l[i] * tr;
            scratch_r_[i] = in_r[i] * tr;
        }
        if (do_eq) {
            eq_l_.process_in_place(scratch_l_, nframes);
            eq_r_.process_in_place(scratch_r_, nframes);
        }
        if (do_pre_non_master) {
            pre_insert_stereo_.invoke(scratch_l_, scratch_r_, nframes);
        }
        src_l = scratch_l_;
        src_r = scratch_r_;
    }

    const bool use_trim = !trimmed;
    const bool use_lim = limiter_enabled_;
    const bool has_master_pre = is_master_ && pre_insert_stereo_.is_active();
    const bool has_post = post_insert_stereo_.is_active();
    float min_gr = 1.0f;
    float pkl = 0.0f;
    float pkr = 0.0f;
    float sql = 0.0f;
    float sqr = 0.0f;

    if (!has_master_pre && !has_post) {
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
                const float al0 = std::fabs(sl);
                const float ar0 = std::fabs(sr);
                const float peak = (al0 > ar0) ? al0 : ar0;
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
    } else {
        for (uint32_t i = 0; i < nframes; ++i) {
            if (pan_ramp_.rem > 0) {
                pan_cur_ = pan_ramp_.next();
                update_balance();
            }
            const float tr = use_trim ? trim_ramp_.next() : 1.0f;
            const float g = gain_ramp_.next() * dim_ramp_.next();
            out_l[i] = src_l[i] * tr * g * bal_l_;
            out_r[i] = src_r[i] * tr * g * bal_r_;
        }
        if (has_master_pre) {
            pre_insert_stereo_.invoke(out_l, out_r, nframes);
        }
        if (use_lim) {
            for (uint32_t i = 0; i < nframes; ++i) {
                float sl = out_l[i];
                float sr = out_r[i];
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
                out_l[i] = sl;
                out_r[i] = sr;
            }
        }
        if (has_post) {
            post_insert_stereo_.invoke(out_l, out_r, nframes);
        }
        for (uint32_t i = 0; i < nframes; ++i) {
            const float sl = out_l[i];
            const float sr = out_r[i];
            const float al = std::fabs(sl);
            const float ar = std::fabs(sr);
            if (al > pkl) pkl = al;
            if (ar > pkr) pkr = ar;
            sql += sl * sl;
            sqr += sr * sr;
        }
    }

    peak_l_ = pkl;
    peak_r_ = pkr;
    const float inv_n = 1.0f / static_cast<float>(nframes);
    rms_l_ = std::sqrt(sql * inv_n);
    rms_r_ = std::sqrt(sqr * inv_n);
    limiter_gr_ = use_lim ? min_gr : 1.0f;
}

} // namespace olms::dsp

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

#ifndef OLMS_ENGINE_BUS_STRIP_HPP
#define OLMS_ENGINE_BUS_STRIP_HPP

#include <cstdint>

#include "dsp/insert_point.hpp"
#include "dsp/tpt_svf.hpp"

namespace olms::dsp {

// Lightweight zero-latency mono or stereo bus strip (Aux, Group, Matrix, Main Mix,
// Master, TalkBack, Monitor/Solo, Media A/B) with zero-cost coded pre/post inserts.
//   - Optional bypassed-by-default 8-band Cytomic TPT SVF float64 PEQ (Media A/B
//     per ADR-012; zero Gate/Comp on Media A/B).
//   - Optional strictly 0-sample-latency brickwall safety limiter (instant attack,
//     exponential release + hard ceiling clamp).
//   - On Master (`is_master=true`), `pre_insert_stereo_` executes immediately before
//     the limiter (INS-MST-01) and `post_insert_stereo_` immediately after (INS-MST-02).
//   - Inactive buses skip DSP and clear output buffers with zero runtime graph edits.
class BusStrip {
public:
    static constexpr uint32_t kMaxBlock = 256;
    static constexpr uint32_t kEqBands = TptSvfEq8::kNumBands;
    static constexpr uint32_t kDefaultRampSamples = 240; // 5 ms @ 48 kHz

    bool init(double sample_rate,
              bool stereo,
              bool with_eq = false,
              bool active_default = true,
              bool is_master = false) noexcept;
    void destroy() noexcept;

    // Mono processing (Aux 1..16, TalkBack). Strictly zero-alloc RT path.
    void process_mono(const float* in, float* out, uint32_t nframes) noexcept;

    // Stereo processing (Group, Matrix, Main Mix, Master, Media A/B, Monitor/Solo).
    void process_stereo(const float* in_l,
                        const float* in_r,
                        float* out_l,
                        float* out_r,
                        uint32_t nframes) noexcept;

    void set_active(bool active) noexcept { active_ = active; }
    bool is_active() const noexcept { return active_; }

    void set_eq_bypass(bool bypass) noexcept { eq_bypass_ = bypass; }
    bool is_eq_bypassed() const noexcept { return eq_bypass_; }
    void set_eq_band(uint32_t band,
                     const EqBandParams& params,
                     uint32_t smooth_samples = kDefaultRampSamples) noexcept;

    void set_limiter(bool enabled, float ceiling_linear = 0.9885531f, float release_ms = 60.0f) noexcept;
    static constexpr size_t latency_samples() noexcept { return 0; }

    // Coded zero-cost insert slot accessors
    MonoInsertSlot& pre_insert_mono() noexcept { return pre_insert_mono_; }
    const MonoInsertSlot& pre_insert_mono() const noexcept { return pre_insert_mono_; }
    MonoInsertSlot& post_insert_mono() noexcept { return post_insert_mono_; }
    const MonoInsertSlot& post_insert_mono() const noexcept { return post_insert_mono_; }

    StereoInsertSlot& pre_insert_stereo() noexcept { return pre_insert_stereo_; }
    const StereoInsertSlot& pre_insert_stereo() const noexcept { return pre_insert_stereo_; }
    StereoInsertSlot& post_insert_stereo() noexcept { return post_insert_stereo_; }
    const StereoInsertSlot& post_insert_stereo() const noexcept { return post_insert_stereo_; }

    void apply_targets(float trim_linear,
                       float effective_gain,
                       float pan,
                       bool dim,
                       bool solo_pfl,
                       bool solo_afl,
                       uint32_t ramp_samples) noexcept;

    void set_effective_gain(float effective_gain, uint32_t ramp_samples = kDefaultRampSamples) noexcept {
        gain_tgt_ = effective_gain;
        gain_ramp_.set(effective_gain, ramp_samples);
    }

    float peak_l() const noexcept { return peak_l_; }
    float peak_r() const noexcept { return peak_r_; }
    float peak_max() const noexcept { return (peak_l_ > peak_r_) ? peak_l_ : peak_r_; }
    float rms_l() const noexcept { return rms_l_; }
    float rms_r() const noexcept { return rms_r_; }
    float limiter_gr() const noexcept { return limiter_gr_; }
    bool solo_pfl() const noexcept { return solo_pfl_; }
    bool solo_afl() const noexcept { return solo_afl_; }

private:
    struct RampState {
        float cur{1.0f};
        float tgt{1.0f};
        float step{0.0f};
        uint32_t rem{0};

        void set(float target, uint32_t samples) noexcept {
            if (samples == 0) {
                cur = target;
                tgt = target;
                step = 0.0f;
                rem = 0;
                return;
            }
            if (target == tgt && rem > 0) {
                return;
            }
            if (target == cur && rem == 0) {
                tgt = target;
                step = 0.0f;
                return;
            }
            tgt = target;
            step = (target - cur) / static_cast<float>(samples);
            rem = samples;
        }

        inline float next() noexcept {
            if (rem == 0) {
                return cur;
            }
            cur += step;
            --rem;
            if (rem == 0) {
                cur = tgt;
                step = 0.0f;
            }
            return cur;
        }
    };

    inline float limit_sample_zero_lat(float s, float& min_gr) noexcept;
    void update_balance() noexcept;

    double sample_rate_{48000.0};
    bool stereo_{false};
    bool is_master_{false};
    bool active_{true};
    bool eq_allocated_{false};
    bool eq_bypass_{true};
    bool limiter_enabled_{false};
    float limiter_ceiling_{0.9885531f}; // -0.1 dBFS
    float limiter_release_coeff_{0.9996f};
    float limiter_env_gr_{1.0f};
    float limiter_gr_{1.0f};

    bool solo_pfl_{false};
    bool solo_afl_{false};

    RampState trim_ramp_{};
    RampState gain_ramp_{};
    RampState pan_ramp_{};
    RampState dim_ramp_{};

    float pan_cur_{0.0f};
    float bal_l_{1.0f};
    float bal_r_{1.0f};
    float gain_tgt_{1.0f};

    float peak_l_{0.0f};
    float peak_r_{0.0f};
    float rms_l_{0.0f};
    float rms_r_{0.0f};

    MonoInsertSlot pre_insert_mono_{};
    MonoInsertSlot post_insert_mono_{};
    StereoInsertSlot pre_insert_stereo_{};
    StereoInsertSlot post_insert_stereo_{};

    TptSvfEq8 eq_l_{};
    TptSvfEq8 eq_r_{};

    alignas(64) float scratch_l_[kMaxBlock]{};
    alignas(64) float scratch_r_[kMaxBlock]{};
};

} // namespace olms::dsp

#endif // OLMS_ENGINE_BUS_STRIP_HPP

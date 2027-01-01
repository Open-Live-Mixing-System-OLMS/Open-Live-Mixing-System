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

#ifndef OLMS_ENGINE_CHANNEL_STRIP_HPP
#define OLMS_ENGINE_CHANNEL_STRIP_HPP

#include <cstdint>

#include <lsp-plug.in/dsp-units/dynamics/Compressor.h>
#include <lsp-plug.in/dsp-units/dynamics/Gate.h>
#include <lsp-plug.in/dsp-units/filters/Equalizer.h>

namespace olms::dsp {

struct EqBandParams {
    uint32_t type{0};
    uint32_t slope{1};
    float freq{1000.0f};
    float gain_db{0.0f};
    float q{1.0f};
    bool enabled{true};
};

// Zero-latency mono channel strip backed by lsp-dsp-units:
//   Trim * Polarity -> Gate (hysteresis/hold/range) -> 8-band IIR PEQ -> Compressor
//   -> Pre-fader tap -> Smoothed Fader * Mute (with VCA/MG folded in) -> Post-fader tap.
// Supports click-free linear ramping and stereo-linked sidechain dynamics.
class ChannelStrip {
public:
    static constexpr uint32_t kMaxBlock = 256;
    static constexpr uint32_t kEqBands = 8;
    static constexpr uint32_t kDefaultRampSamples = 240; // 5 ms @ 48 kHz

    bool init(double sample_rate) noexcept;
    void destroy() noexcept;

    // Legacy single-output RT processing (post-fader).
    void process(const float* in, float* out, uint32_t nframes) noexcept;

    // Full pre-fader + post-fader mono processing (strictly zero-alloc RT path).
    void process_pre_post(const float* in,
                          float* out_pre,
                          float* out_post,
                          uint32_t nframes) noexcept;

    // Stereo-linked pair processing: L/R share max(|L|, |R|) sidechain detector
    // for both Gate and Compressor while keeping independent EQ and fader ramps.
    static void process_stereo_linked(ChannelStrip& left,
                                      ChannelStrip& right,
                                      const float* in_l,
                                      const float* in_r,
                                      float* pre_l,
                                      float* pre_r,
                                      float* post_l,
                                      float* post_r,
                                      uint32_t nframes) noexcept;

    size_t latency_samples() noexcept { return eq_.get_latency(); }

    // Off-RT parameter configuration (EQ / Gate / Compressor).
    void set_eq_band(uint32_t band, const EqBandParams& params) noexcept;
    void set_gate(float open_db, float close_db, float reduction_db,
                  float attack_ms, float hold_ms, float release_ms) noexcept;
    void set_comp(float thresh_db, float knee_db, float ratio,
                  float attack_ms, float release_ms, float hold_ms) noexcept;

    // RT-safe smoothed target updates (click-free linear ramps).
    void set_gain(float linear_gain, uint32_t ramp_samples = kDefaultRampSamples) noexcept;
    void set_trim(float linear_trim, uint32_t ramp_samples = kDefaultRampSamples) noexcept;
    void set_polarity_invert(bool invert) noexcept { polarity_ = invert ? -1.0f : 1.0f; }
    void set_mute(bool muted, uint32_t ramp_samples = kDefaultRampSamples) noexcept;
    void set_pan(float pan, uint32_t ramp_samples = kDefaultRampSamples) noexcept;
    void set_solo(bool pfl, bool afl) noexcept {
        solo_pfl_ = pfl;
        solo_afl_ = afl;
    }

    // Atomic scene-commit helper applying all strip gain targets synchronously.
    void apply_targets(float trim_linear,
                       bool polarity_invert,
                       float effective_post_gain,
                       float pan,
                       bool solo_pfl,
                       bool solo_afl,
                       uint32_t ramp_samples) noexcept;

    float current_gain() const noexcept { return fader_cur_; }
    float target_gain() const noexcept { return fader_tgt_; }
    float current_trim() const noexcept { return trim_cur_; }
    float pan() const noexcept { return pan_cur_; }
    float pan_l() const noexcept { return pan_l_; }
    float pan_r() const noexcept { return pan_r_; }
    bool is_muted() const noexcept { return muted_; }
    bool solo_pfl() const noexcept { return solo_pfl_; }
    bool solo_afl() const noexcept { return solo_afl_; }

    float peak_level() const noexcept { return peak_; }
    float pre_peak_level() const noexcept { return pre_peak_; }
    float rms_level() const noexcept { return rms_; }
    float gate_gr() const noexcept { return gate_gr_; }
    float comp_gr() const noexcept { return comp_gr_; }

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

    void update_pan_gains() noexcept;

    lsp::dspu::Gate gate_;
    lsp::dspu::Equalizer eq_;
    lsp::dspu::Compressor comp_;

    RampState trim_ramp_{};
    RampState fader_ramp_{};
    RampState pan_ramp_{};

    float trim_cur_{1.0f};
    float fader_cur_{1.0f};
    float fader_tgt_{1.0f};
    float pan_cur_{0.0f};
    float pan_l_{0.70710678f};
    float pan_r_{0.70710678f};
    float polarity_{1.0f};
    float last_unmuted_gain_{1.0f};
    bool muted_{false};
    bool solo_pfl_{false};
    bool solo_afl_{false};

    float peak_{0.0f};
    float pre_peak_{0.0f};
    float rms_{0.0f};
    float gate_gr_{1.0f};
    float comp_gr_{1.0f};

    alignas(64) float scratch_a_[kMaxBlock]{};
    alignas(64) float scratch_b_[kMaxBlock]{};
    alignas(64) float gr_buf_[kMaxBlock]{};
    alignas(64) float env_buf_[kMaxBlock]{};
    alignas(64) float sc_buf_[kMaxBlock]{};
};

} // namespace olms::dsp

#endif // OLMS_ENGINE_CHANNEL_STRIP_HPP

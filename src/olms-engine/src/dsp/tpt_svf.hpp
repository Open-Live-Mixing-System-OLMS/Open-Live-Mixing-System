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

#ifndef OLMS_ENGINE_TPT_SVF_HPP
#define OLMS_ENGINE_TPT_SVF_HPP

#include <cstdint>

namespace olms::dsp {

enum class SvfMode : uint8_t {
    Bypass = 0,
    LowPass,
    HighPass,
    LowShelf,
    HighShelf,
    Bell,
    Notch,
    Allpass,
    BandPass,
};

struct EqBandParams {
    SvfMode mode{SvfMode::Bell};
    uint8_t slope{1}; // 1=12 dB/oct, 2=24 dB/oct (used by HPF/LPF helpers)
    float freq{1000.0f};
    float gain_db{0.0f};
    float q{1.0f};
    bool enabled{true};
};

// Clean-room Andrew Simper Cytomic TPT SVF with internal float64 state & coefficients.
// Audio-rate linear coefficient smoothing ensures unconditionally passive, click-free
// live frequency/Q/gain sweeps at strictly 0-sample algorithmic latency.
class TptSvfSection {
public:
    static constexpr uint32_t kDefaultSmoothSamples = 240; // 5 ms @ 48 kHz

    void init(double sample_rate) noexcept;
    void reset() noexcept;

    void set_params(SvfMode mode,
                    double freq_hz,
                    double q,
                    double gain_db,
                    uint32_t smooth_samples = kDefaultSmoothSamples) noexcept;

    void process_double(double* buf, uint32_t nframes) noexcept;
    void process_float(float* buf, uint32_t nframes) noexcept;

    bool is_bypassed() const noexcept {
        return bypassed_ && smooth_rem_ == 0;
    }

    bool is_smoothing() const noexcept {
        return smooth_rem_ > 0;
    }

    bool is_unity_steady() const noexcept {
        return smooth_rem_ == 0 && (bypassed_ || (m0_ == 1.0 && m1_ == 0.0 && m2_ == 0.0));
    }

    void export_steady(double& a1, double& a2, double& a3,
                       double& m0, double& m1, double& m2,
                       double& s1, double& s2) const noexcept {
        a1 = a1_; a2 = a2_; a3 = a3_;
        m0 = m0_; m1 = m1_; m2 = m2_;
        s1 = ic1eq_; s2 = ic2eq_;
    }

    void import_state(double s1, double s2) noexcept {
        ic1eq_ = s1;
        ic2eq_ = s2;
    }

private:
    struct Coeffs {
        double g{0.0};
        double k{1.0};
        double m0{1.0};
        double m1{0.0};
        double m2{0.0};
    };

    void update_cached_a() noexcept;
    void flush_denormals() noexcept;
    static Coeffs compute_coeffs(double sample_rate,
                                 SvfMode mode,
                                 double freq_hz,
                                 double q,
                                 double gain_db) noexcept;

    double sample_rate_{48000.0};

    // State (float64)
    double ic1eq_{0.0};
    double ic2eq_{0.0};

    // Current coefficients
    double g_{0.0};
    double k_{1.4142135623730951};
    double m0_{1.0};
    double m1_{0.0};
    double m2_{0.0};

    // Cached steady-state solving factors
    double a1_{1.0};
    double a2_{0.0};
    double a3_{0.0};

    // Target & linear ramp state
    double g_tgt_{0.0};
    double k_tgt_{1.4142135623730951};
    double m0_tgt_{1.0};
    double m1_tgt_{0.0};
    double m2_tgt_{0.0};

    double g_step_{0.0};
    double k_step_{0.0};
    double m0_step_{0.0};
    double m1_step_{0.0};
    double m2_step_{0.0};

    uint32_t smooth_rem_{0};
    bool bypassed_{true};
    bool target_bypassed_{true};
};

// Dedicated fixed input HPF (20-500 Hz, 12/24 dB/oct) + LPF (2-20 kHz, 12/24 dB/oct)
// implemented as cascaded Butterworth Cytomic TPT SVF float64 sections.
class TptSvfHpfLpf {
public:
    static constexpr uint32_t kMaxBlock = 256;

    void init(double sample_rate) noexcept;
    void reset() noexcept;

    void set_hpf(bool enabled,
                 float freq_hz,
                 uint8_t slope,
                 uint32_t smooth_samples = TptSvfSection::kDefaultSmoothSamples) noexcept;
    void set_lpf(bool enabled,
                 float freq_hz,
                 uint8_t slope,
                 uint32_t smooth_samples = TptSvfSection::kDefaultSmoothSamples) noexcept;

    void process_in_place(float* buf, uint32_t nframes) noexcept;

private:
    double sample_rate_{48000.0};
    TptSvfSection hpf_[2]{};
    TptSvfSection lpf_[2]{};
};

// 8-band parametric EQ built from cascaded Cytomic TPT SVF float64 sections.
// Uses Google Highway AVX2 FMA diagonal wave-front pipelining in steady state.
// Zero heap allocations, strictly 0-sample latency.
class TptSvfEq8 {
public:
    static constexpr uint32_t kMaxBlock = 256;
    static constexpr uint32_t kNumBands = 8;

    void init(double sample_rate) noexcept;
    void reset() noexcept;

    void set_band(uint32_t band,
                  const EqBandParams& params,
                  uint32_t smooth_samples = TptSvfSection::kDefaultSmoothSamples) noexcept;

    void process_in_place(float* buf, uint32_t nframes) noexcept;

    static constexpr uint32_t latency_samples() noexcept { return 0; }

private:
    TptSvfSection bands_[kNumBands]{};
};

} // namespace olms::dsp

#endif // OLMS_ENGINE_TPT_SVF_HPP

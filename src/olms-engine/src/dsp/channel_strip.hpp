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

// Zero-latency mono channel strip backed by lsp-dsp-units:
//   Gate (hysteresis/hold/range) -> 8-band IIR PEQ (HPF/LPF + 6 bell/shelf) -> Compressor.
class ChannelStrip {
public:
    static constexpr uint32_t kMaxBlock = 256;
    static constexpr uint32_t kEqBands = 8;

    bool init(double sample_rate) noexcept;
    void destroy() noexcept;

    // Strictly zero-allocation RT processing (nframes <= kMaxBlock).
    void process(const float* in, float* out, uint32_t nframes) noexcept;

    size_t latency_samples() noexcept { return eq_.get_latency(); }

    void set_gain(float linear_gain) noexcept { gain_ = linear_gain; }
    void set_mute(bool muted) noexcept { muted_ = muted; }

    float peak_level() const noexcept { return peak_; }
    float rms_level() const noexcept { return rms_; }

private:
    lsp::dspu::Gate gate_;
    lsp::dspu::Equalizer eq_;
    lsp::dspu::Compressor comp_;

    float gain_{1.0f};
    bool muted_{false};
    float peak_{0.0f};
    float rms_{0.0f};

    alignas(64) float scratch_a_[kMaxBlock]{};
    alignas(64) float scratch_b_[kMaxBlock]{};
    alignas(64) float env_buf_[kMaxBlock]{};
};

} // namespace olms::dsp

#endif // OLMS_ENGINE_CHANNEL_STRIP_HPP

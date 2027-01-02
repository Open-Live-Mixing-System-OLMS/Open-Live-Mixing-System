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

#ifndef OLMS_ENGINE_STEREO_FX_RACK_HPP
#define OLMS_ENGINE_STEREO_FX_RACK_HPP

#include <cstdint>

namespace olms::fx {

// 8 zero-latency stereo FX slots (Pimpl isolates C++14 Freeverb3 headers from C++20 core):
//   0, 1 : Dragonfly Hall (fv3::earlyref_f + fv3::zrev2_f)
//   2, 3 : Dragonfly Room (fv3::earlyref_f + fv3::progenitor2_f)
//   4, 5 : Dragonfly Plate (fv3::nrevb_f + fv3::strev_f)
//   6    : Signalsmith Stereo Ping-Pong Delay
//   7    : Signalsmith Stereo Chorus
class StereoFxRack {
public:
    static constexpr uint32_t kNumSlots = 8;
    static constexpr uint32_t kMaxBlock = 256;

    StereoFxRack() noexcept;
    ~StereoFxRack() noexcept;

    StereoFxRack(const StereoFxRack&) = delete;
    StereoFxRack& operator=(const StereoFxRack&) = delete;

    // Allocates and initializes all 8 slots strictly off-RT.
    bool init(double sample_rate) noexcept;

    // Strictly zero-allocation RT processing for slot [0..7].
    void process_slot(uint32_t slot_idx,
                      const float* in_l,
                      const float* in_r,
                      float* out_l,
                      float* out_r,
                      uint32_t nframes) noexcept;

    // RT-safe click-free dual-tap crossfade delay update (Slot 3 Stereo Delay).
    void set_delay_params(float delay_ms_l,
                          float delay_ms_r,
                          float feedback,
                          bool immediate = false) noexcept;

    float delay_ms_l() const noexcept;
    float delay_ms_r() const noexcept;
    float delay_feedback() const noexcept;

private:
    struct Impl;
    Impl* impl_{nullptr};
};

} // namespace olms::fx

#endif // OLMS_ENGINE_STEREO_FX_RACK_HPP

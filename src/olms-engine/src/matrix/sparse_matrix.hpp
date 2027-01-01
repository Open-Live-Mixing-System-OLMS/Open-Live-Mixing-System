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

#ifndef OLMS_ENGINE_SPARSE_MATRIX_HPP
#define OLMS_ENGINE_SPARSE_MATRIX_HPP

#include <cstddef>
#include <cstdint>
#include <vector>

namespace olms::matrix {

// Output-pull sparse ramped summing matrix powered by Google Highway runtime SIMD dispatch.
// Entries are stored in CSR order grouped by destination buffer (zero write contention
// across worker threads).
class SparseMatrix {
public:
    static constexpr uint32_t kDefaultRampSamples = 256;

    struct SendSpec {
        uint32_t src_idx;
        uint32_t dst_idx;
        float gain;
    };

    // Initializes CSR storage and pre-faults all arrays (strictly off-RT).
    void init(uint32_t num_dst, const std::vector<SendSpec>& specs) noexcept;

    // Pulls active sends into destination buffers [dst_begin, dst_end).
    // Strictly zero-allocation RT path.
    void pull_range(const float* const* src_ptrs,
                    float* const* dst_ptrs,
                    uint32_t dst_begin,
                    uint32_t dst_end,
                    uint32_t nframes) noexcept;

    // Arms a click-free linear gain ramp for a single send index.
    void set_send_target(size_t send_idx, float target_gain, uint32_t ramp_samples) noexcept;

    size_t send_count() const noexcept { return src_idx_.size(); }
    uint32_t dst_count() const noexcept { return num_dst_; }

    // Canonical 48ch/48bus routing (1,312 logical sends / >= 2,016 float ops per sample).
    // Layout of dst indices:
    //   [0..15]  : Aux 1..16 (mono)
    //   [16..47] : Group 1..16 (stereo L/R pairs: 16 + 2*g, 16 + 2*g + 1)
    //   [48..63] : FX 1..8 (stereo L/R pairs: 48 + 2*f, 48 + 2*f + 1)
    //   [64..79] : Matrix 1..8 (stereo L/R pairs: 64 + 2*m, 64 + 2*m + 1)
    //   [80..81] : Main Mix L/R
    // Layout of src indices:
    //   [0..47]  : Post-strip mono channels 1..48
    //   [48..79] : Post-bus Group 1..16 L/R (not used in Stage 1->2 pull for Ch)
    //   [80..95] : Post-FX 1..8 L/R
    //   [96..97] : Main Mix L/R
    static std::vector<SendSpec> build_canonical_48x48_routing(size_t* out_logical_sends = nullptr);

private:
    uint32_t num_dst_{0};

    // CSR offsets per destination (size = num_dst_ + 1)
    std::vector<uint32_t> dst_offsets_;

    // SoA send entries (aligned for cache efficiency)
    std::vector<uint32_t> src_idx_;
    std::vector<float> current_gain_;
    std::vector<float> target_gain_;
    std::vector<float> ramp_step_;
    std::vector<uint32_t> ramp_remaining_;
};

} // namespace olms::matrix

#endif // OLMS_ENGINE_SPARSE_MATRIX_HPP

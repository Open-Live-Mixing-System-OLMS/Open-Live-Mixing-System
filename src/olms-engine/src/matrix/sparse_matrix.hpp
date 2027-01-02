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

#include "dsp/insert_point.hpp"

namespace olms::matrix {

// Canonical 48ch/48bus source index layout (151 sources):
//   [0..47]    : Ch 1..48 post-fader mono
//   [48..95]   : Ch 1..48 pre-fader mono
//   [96..97]   : Media A L/R (post-strip)
//   [98..99]   : Media B L/R (post-strip)
//   [100]      : TalkBack mono (post-strip)
//   [101..132] : Group 1..16 L/R (post-bus)
//   [133..148] : FX 1..8 L/R return
//   [149..150] : Main Mix L/R (post-bus)
//
// Canonical destination index layout (82 destinations):
//   [0..15]    : Aux 1..16 mono (Stage 2)
//   [16..47]   : Group 1..16 L/R (Stage 2)
//   [48..63]   : FX 1..8 L/R send (Stage 2)
//   [64..79]   : Matrix 1..8 L/R (Stage 3, after Main Mix!)
//   [80..81]   : Main Mix L/R (Stage 3)
namespace layout {
constexpr uint32_t kSrcChPostBase   = 0;    // 48
constexpr uint32_t kSrcChPreBase    = 48;   // 48
constexpr uint32_t kSrcMediaAL      = 96;
constexpr uint32_t kSrcMediaAR      = 97;
constexpr uint32_t kSrcMediaBL      = 98;
constexpr uint32_t kSrcMediaBR      = 99;
constexpr uint32_t kSrcTalkback     = 100;
constexpr uint32_t kSrcGroupBase    = 101;  // 32
constexpr uint32_t kSrcFxBase       = 133;  // 16
constexpr uint32_t kSrcMainL        = 149;
constexpr uint32_t kSrcMainR        = 150;
constexpr uint32_t kSrcTalkbackB    = 151; // Dormant ADR-014 MON TalkBack (Aux only)
constexpr uint32_t kNumSrc          = 152;

constexpr uint32_t kDstAuxBase      = 0;    // 16
constexpr uint32_t kDstGroupBase    = 16;   // 32
constexpr uint32_t kDstFxBase       = 48;   // 16
constexpr uint32_t kDstMatrixBase   = 64;   // 16
constexpr uint32_t kDstMainL        = 80;
constexpr uint32_t kDstMainR        = 81;
constexpr uint32_t kNumDst          = 82;
} // namespace layout

// Output-pull sparse ramped summing matrix powered by Google Highway runtime SIMD dispatch
// with internal float64 AVX2 FMA bus accumulation and zero-cost INS-SUM-01/02 hooks.
// Entries are stored in CSR order grouped by destination buffer (zero write contention
// across worker threads). Structural isolation invariants (TalkBack/Media/Aux/Matrix)
// are enforced strictly inside is_route_allowed() and init().
class SparseMatrix {
public:
    static constexpr uint32_t kDefaultRampSamples = 240; // 5 ms @ 48 kHz
    static constexpr uint32_t kMaxBlock = 256;
    static constexpr uint32_t kInvalidIndex = 0xFFFFFFFFu;

    struct SendSpec {
        uint32_t src_idx;
        uint32_t dst_idx;
        float gain;
    };

    // Enforces hard-coded console isolation rules:
    //   - TalkBack may ONLY feed Aux and Matrix (never Group, FX, Main Mix)
    //   - Media A/B may ONLY feed Aux, Matrix, Main Mix (never Group or FX)
    //   - Aux & Matrix are absent from sources (never feed Main Mix or Master)
    static bool is_route_allowed(uint32_t src_idx, uint32_t dst_idx) noexcept;

    // Initializes CSR storage and pre-faults all arrays (strictly off-RT).
    // Forbidden routes are silently dropped to guarantee structural isolation.
    void init(uint32_t num_dst, const std::vector<SendSpec>& specs,
              bool enforce_isolation = true) noexcept;

    // Pulls active sends into destination buffers [dst_begin, dst_end) using float64 accumulation.
    // Strictly zero-allocation RT path.
    void pull_range(const float* const* src_ptrs,
                    float* const* dst_ptrs,
                    uint32_t dst_begin,
                    uint32_t dst_end,
                    uint32_t nframes) noexcept;

    // Zero-cost coded summing boundary hooks (INS-SUM-01 per source, INS-SUM-02 per destination bus).
    // Non-const direct accessors conservatively mark the active flag; prefer set_sum_*_slot().
    dsp::SumEncSlot& sum_enc_slot(uint32_t src_idx) noexcept { has_any_sum_enc_ = true; return sum_enc_[src_idx]; }
    const dsp::SumEncSlot& sum_enc_slot(uint32_t src_idx) const noexcept { return sum_enc_[src_idx]; }
    dsp::SumDecSlot& sum_dec_slot(uint32_t dst_idx) noexcept { has_any_sum_dec_ = true; return sum_dec_[dst_idx]; }
    const dsp::SumDecSlot& sum_dec_slot(uint32_t dst_idx) const noexcept { return sum_dec_[dst_idx]; }
    void set_sum_enc_slot(uint32_t src_idx, dsp::SumEncFn fn, void* ctx) noexcept;
    void set_sum_dec_slot(uint32_t dst_idx, dsp::SumDecFn fn, void* ctx) noexcept;

    // Arms a click-free linear gain ramp for a single CSR send index (RT-safe).
    void set_send_target(size_t send_idx, float target_gain, uint32_t ramp_samples) noexcept;

    // Off-RT convenience: finds CSR index for (src, dst) or kInvalidIndex if absent.
    uint32_t find_send_index(uint32_t src_idx, uint32_t dst_idx) const noexcept;

    // Arms a send target by (src, dst) if present and allowed.
    bool set_send_target_by_route(uint32_t src_idx, uint32_t dst_idx,
                                  float target_gain, uint32_t ramp_samples) noexcept;

    // Copies current gains into out_buf (size >= send_count()).
    void export_target_gains(float* out_buf, size_t max_count) const noexcept;

    // Applies an entire target gain table atomically at block boundary (RT-safe).
    void apply_target_gains(const float* gains, size_t count, uint32_t ramp_samples) noexcept;

    size_t send_count() const noexcept { return src_idx_.size(); }
    uint32_t dst_count() const noexcept { return num_dst_; }
    uint32_t dst_offset(uint32_t d) const noexcept { return (d <= num_dst_) ? dst_offsets_[d] : 0; }

    // Canonical 48ch/48bus + Media A/B + TalkBack + Main Mix -> Matrix routing.
    // Guarantees all 1,312 canonical logical sends + zero forbidden routes.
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

    // Coded summing boundary insert slots (empty = zero cost)
    std::vector<dsp::SumEncSlot> sum_enc_;
    std::vector<dsp::SumDecSlot> sum_dec_;
    bool has_any_sum_enc_{false};
    bool has_any_sum_dec_{false};
};

} // namespace olms::matrix

#endif // OLMS_ENGINE_SPARSE_MATRIX_HPP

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

#include "matrix/sparse_matrix.hpp"

#include <cstring>

#undef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "matrix/sparse_matrix.cpp"
#include <hwy/foreach_target.h>
#include <hwy/highway.h>

HWY_BEFORE_NAMESPACE();
namespace olms::matrix::HWY_NAMESPACE {

namespace hn = hwy::HWY_NAMESPACE;

static void MacConstKernelF64(const float* HWY_RESTRICT src,
                              double* HWY_RESTRICT acc,
                              double gain,
                              uint32_t nframes) {
#if HWY_HAVE_FLOAT64
    const hn::ScalableTag<double> d64;
    const hn::Rebind<float, decltype(d64)> df32;
    const auto vg = hn::Set(d64, gain);
    const size_t lanes = hn::Lanes(d64);
    size_t i = 0;
    for (; i + 2 * lanes <= nframes; i += 2 * lanes) {
        const auto vs0 = hn::PromoteTo(d64, hn::LoadU(df32, src + i));
        const auto vs1 = hn::PromoteTo(d64, hn::LoadU(df32, src + i + lanes));
        const auto va0 = hn::LoadU(d64, acc + i);
        const auto va1 = hn::LoadU(d64, acc + i + lanes);
        hn::StoreU(hn::MulAdd(vs0, vg, va0), d64, acc + i);
        hn::StoreU(hn::MulAdd(vs1, vg, va1), d64, acc + i + lanes);
    }
    for (; i + lanes <= nframes; i += lanes) {
        const auto vs = hn::PromoteTo(d64, hn::LoadU(df32, src + i));
        const auto va = hn::LoadU(d64, acc + i);
        hn::StoreU(hn::MulAdd(vs, vg, va), d64, acc + i);
    }
    for (; i < nframes; ++i) {
        acc[i] += static_cast<double>(src[i]) * gain;
    }
#else
    for (uint32_t i = 0; i < nframes; ++i) {
        acc[i] += static_cast<double>(src[i]) * gain;
    }
#endif
}

static void ConvertF64ToF32Kernel(const double* HWY_RESTRICT acc,
                                  float* HWY_RESTRICT dst,
                                  uint32_t nframes) {
#if HWY_HAVE_FLOAT64
    const hn::ScalableTag<double> d64;
    const hn::Rebind<float, decltype(d64)> df32;
    const size_t lanes = hn::Lanes(d64);
    size_t i = 0;
    for (; i + lanes <= nframes; i += lanes) {
        const auto va = hn::LoadU(d64, acc + i);
        hn::StoreU(hn::DemoteTo(df32, va), df32, dst + i);
    }
    for (; i < nframes; ++i) {
        dst[i] = static_cast<float>(acc[i]);
    }
#else
    for (uint32_t i = 0; i < nframes; ++i) {
        dst[i] = static_cast<float>(acc[i]);
    }
#endif
}

} // namespace olms::matrix::HWY_NAMESPACE
HWY_AFTER_NAMESPACE();

#if HWY_ONCE

namespace olms::matrix {

HWY_EXPORT(MacConstKernelF64);
HWY_EXPORT(ConvertF64ToF32Kernel);

bool SparseMatrix::is_route_allowed(uint32_t src_idx, uint32_t dst_idx) noexcept {
    using namespace layout;
    if (src_idx >= kNumSrc || dst_idx >= kNumDst) {
        return false;
    }

    const bool dst_is_aux = (dst_idx >= kDstAuxBase && dst_idx < kDstGroupBase);
    const bool dst_is_grp = (dst_idx >= kDstGroupBase && dst_idx < kDstFxBase);
    const bool dst_is_fx  = (dst_idx >= kDstFxBase && dst_idx < kDstMatrixBase);
    const bool dst_is_mtx = (dst_idx >= kDstMatrixBase && dst_idx < kDstMainL);
    const bool dst_is_main = (dst_idx == kDstMainL || dst_idx == kDstMainR);

    // TalkBack A: ONLY Aux and Matrix (hard isolation from Main Mix, Group, FX)
    if (src_idx == kSrcTalkback) {
        return dst_is_aux || dst_is_mtx;
    }

    // TalkBack B (ADR-014): STRICTLY Aux 1..16 only (never Main, Master, Group, FX, Matrix)
    if (src_idx == kSrcTalkbackB) {
        return dst_is_aux;
    }

    // Media A/B: ONLY Aux, Matrix, Main Mix (strictly excluded from FX and Group)
    if (src_idx >= kSrcMediaAL && src_idx <= kSrcMediaBR) {
        return dst_is_aux || dst_is_mtx || dst_is_main;
    }

    // Pre-fader channel taps: Aux only (avoid duplicate paths into Grp/FX/Main)
    if (src_idx >= kSrcChPreBase && src_idx < kSrcMediaAL) {
        return dst_is_aux;
    }

    // Main Mix feeds Matrix only (zero feedback loop)
    if (src_idx == kSrcMainL || src_idx == kSrcMainR) {
        return dst_is_mtx;
    }

    // FX returns feed Main Mix, Matrix, and Aux (for ADR-014 MON-assigned FX; no FX->FX feedback)
    if (src_idx >= kSrcFxBase && src_idx < kSrcMainL) {
        return dst_is_main || dst_is_mtx || dst_is_aux;
    }

    // Groups feed Main Mix and Matrix only
    if (src_idx >= kSrcGroupBase && src_idx < kSrcFxBase) {
        return dst_is_main || dst_is_mtx;
    }

    // Post-fader channels may feed Aux, Group, FX, Main Mix (not Matrix directly)
    if (src_idx < kSrcChPreBase) {
        return dst_is_aux || dst_is_grp || dst_is_fx || dst_is_main;
    }

    return false;
}

void SparseMatrix::init(uint32_t num_dst,
                        const std::vector<SendSpec>& specs,
                        bool enforce_isolation) noexcept {
    num_dst_ = num_dst;
    dst_offsets_.assign(num_dst + 1, 0);

    uint32_t max_src = layout::kNumSrc;
    for (const auto& s : specs) {
        if (s.dst_idx >= num_dst) {
            continue;
        }
        if (enforce_isolation && !is_route_allowed(s.src_idx, s.dst_idx)) {
            continue;
        }
        if (s.src_idx + 1 > max_src) {
            max_src = s.src_idx + 1;
        }
        dst_offsets_[s.dst_idx + 1]++;
    }
    for (uint32_t d = 0; d < num_dst; ++d) {
        dst_offsets_[d + 1] += dst_offsets_[d];
    }

    const size_t total = dst_offsets_[num_dst];
    src_idx_.assign(total, 0);
    current_gain_.assign(total, 0.0f);
    target_gain_.assign(total, 0.0f);
    ramp_step_.assign(total, 0.0f);
    ramp_remaining_.assign(total, 0);

    sum_enc_.assign(max_src, dsp::SumEncSlot{});
    sum_dec_.assign(num_dst, dsp::SumDecSlot{});
    has_any_sum_enc_ = false;
    has_any_sum_dec_ = false;

    std::vector<uint32_t> write_pos = dst_offsets_;
    for (const auto& s : specs) {
        if (s.dst_idx >= num_dst) {
            continue;
        }
        if (enforce_isolation && !is_route_allowed(s.src_idx, s.dst_idx)) {
            continue;
        }
        const uint32_t idx = write_pos[s.dst_idx]++;
        src_idx_[idx] = s.src_idx;
        current_gain_[idx] = s.gain;
        target_gain_[idx] = s.gain;
    }
}


void SparseMatrix::set_sum_enc_slot(uint32_t src_idx, dsp::SumEncFn fn, void* ctx) noexcept {
    if (src_idx >= sum_enc_.size()) return;
    sum_enc_[src_idx].fn = fn;
    sum_enc_[src_idx].ctx = ctx;
    sum_enc_[src_idx].latency_samples = 0;
    sum_enc_[src_idx].enabled = (fn != nullptr);
    bool any = false;
    for (const auto& s : sum_enc_) {
        if (s.fn != nullptr && s.enabled) { any = true; break; }
    }
    has_any_sum_enc_ = any;
}

void SparseMatrix::set_sum_dec_slot(uint32_t dst_idx, dsp::SumDecFn fn, void* ctx) noexcept {
    if (dst_idx >= sum_dec_.size()) return;
    sum_dec_[dst_idx].fn = fn;
    sum_dec_[dst_idx].ctx = ctx;
    sum_dec_[dst_idx].latency_samples = 0;
    sum_dec_[dst_idx].enabled = (fn != nullptr);
    bool any = false;
    for (const auto& s : sum_dec_) {
        if (s.fn != nullptr && s.enabled) { any = true; break; }
    }
    has_any_sum_dec_ = any;
}

void SparseMatrix::set_send_target(size_t send_idx,
                                   float target_gain,
                                   uint32_t ramp_samples) noexcept {
    if (send_idx >= src_idx_.size()) {
        return;
    }
    if (ramp_samples == 0) {
        current_gain_[send_idx] = target_gain;
        target_gain_[send_idx] = target_gain;
        ramp_step_[send_idx] = 0.0f;
        ramp_remaining_[send_idx] = 0;
        return;
    }
    if (target_gain == target_gain_[send_idx] && ramp_remaining_[send_idx] > 0) {
        return;
    }
    const float cur = current_gain_[send_idx];
    if (target_gain == cur && ramp_remaining_[send_idx] == 0) {
        return;
    }
    target_gain_[send_idx] = target_gain;
    ramp_step_[send_idx] = (target_gain - cur) / static_cast<float>(ramp_samples);
    ramp_remaining_[send_idx] = ramp_samples;
}

uint32_t SparseMatrix::find_send_index(uint32_t src_idx, uint32_t dst_idx) const noexcept {
    if (dst_idx >= num_dst_) {
        return kInvalidIndex;
    }
    const uint32_t begin = dst_offsets_[dst_idx];
    const uint32_t end = dst_offsets_[dst_idx + 1];
    for (uint32_t k = begin; k < end; ++k) {
        if (src_idx_[k] == src_idx) {
            return k;
        }
    }
    return kInvalidIndex;
}

bool SparseMatrix::set_send_target_by_route(uint32_t src_idx, uint32_t dst_idx,
                                            float target_gain, uint32_t ramp_samples) noexcept {
    if (!is_route_allowed(src_idx, dst_idx)) {
        return false;
    }
    const uint32_t idx = find_send_index(src_idx, dst_idx);
    if (idx == kInvalidIndex) {
        return false;
    }
    set_send_target(idx, target_gain, ramp_samples);
    return true;
}

void SparseMatrix::export_target_gains(float* out_buf, size_t max_count) const noexcept {
    const size_t n = (target_gain_.size() < max_count) ? target_gain_.size() : max_count;
    for (size_t i = 0; i < n; ++i) {
        out_buf[i] = target_gain_[i];
    }
}

void SparseMatrix::apply_target_gains(const float* gains, size_t count,
                                      uint32_t ramp_samples) noexcept {
    const size_t n = (count < src_idx_.size()) ? count : src_idx_.size();
    for (size_t i = 0; i < n; ++i) {
        set_send_target(i, gains[i], ramp_samples);
    }
}

void SparseMatrix::pull_range(const float* const* src_ptrs,
                              float* const* dst_ptrs,
                              uint32_t dst_begin,
                              uint32_t dst_end,
                              uint32_t nframes) noexcept {
    if (nframes == 0 || nframes > kMaxBlock) {
        return;
    }
    if (dst_end > num_dst_) {
        dst_end = num_dst_;
    }

    auto mac_f64_fn = HWY_DYNAMIC_POINTER(MacConstKernelF64);
    auto conv_fn = HWY_DYNAMIC_POINTER(ConvertF64ToF32Kernel);

    // Thread-local stack accumulators (100% TSan-safe across Core 2 & Core 3)
    alignas(64) double acc[kMaxBlock];
    alignas(64) float enc_scratch[kMaxBlock];

    for (uint32_t d = dst_begin; d < dst_end; ++d) {
        std::memset(acc, 0, sizeof(double) * nframes);

        const uint32_t begin = dst_offsets_[d];
        const uint32_t end = dst_offsets_[d + 1];
        for (uint32_t k = begin; k < end; ++k) {
            const uint32_t rem = ramp_remaining_[k];
            if (rem == 0) {
                const float g = current_gain_[k];
                if (g == 0.0f) {
                    continue; // Zero-cost skip
                }
                const uint32_t s_idx = src_idx_[k];
                const float* src = src_ptrs[s_idx];
                if (__builtin_expect(has_any_sum_enc_, 0) && s_idx < sum_enc_.size()) {
                    src = sum_enc_[s_idx].invoke(src, enc_scratch, nframes);
                }
                mac_f64_fn(src, acc, static_cast<double>(g), nframes);
            } else {
                const uint32_t s_idx = src_idx_[k];
                const float* src = src_ptrs[s_idx];
                if (__builtin_expect(has_any_sum_enc_, 0) && s_idx < sum_enc_.size()) {
                    src = sum_enc_[s_idx].invoke(src, enc_scratch, nframes);
                }
                float g = current_gain_[k];
                const float step = ramp_step_[k];
                const uint32_t ramp_n = (rem < nframes) ? rem : nframes;
                for (uint32_t i = 0; i < ramp_n; ++i) {
                    g += step;
                    acc[i] += static_cast<double>(src[i]) * static_cast<double>(g);
                }
                const uint32_t left = rem - ramp_n;
                ramp_remaining_[k] = left;
                if (left == 0) {
                    g = target_gain_[k];
                    current_gain_[k] = g;
                    ramp_step_[k] = 0.0f;
                    if (ramp_n < nframes && g != 0.0f) {
                        mac_f64_fn(src + ramp_n, acc + ramp_n, static_cast<double>(g), nframes - ramp_n);
                    }
                } else {
                    current_gain_[k] = g;
                }
            }
        }

        // INS-SUM-02 (per-bus post-summing decode / Console Glue) — zero cost when empty
        if (__builtin_expect(has_any_sum_dec_, 0) && d < sum_dec_.size()) {
            sum_dec_[d].invoke(acc, nframes);
        }

        conv_fn(acc, dst_ptrs[d], nframes);
    }
}

std::vector<SparseMatrix::SendSpec>
SparseMatrix::build_canonical_48x48_routing(size_t* out_logical_sends) {
    using namespace layout;
    // Exact 1,312 canonical logical sends + complete system routing:
    //   1) 48 mono Ch (post) -> 16 mono Aux        = 768 logical sends
    //   2) 48 mono Ch (post) -> 8 stereo FX        = 384 logical sends
    //   3) 16 stereo Grp + 4 stereo FX -> 8 Matrix = 160 logical sends
    //      Total canonical logical sends = 1,312
    //   + 48 mono Ch -> 16 stereo Group assignments
    //   + 48 mono Ch + 16 Group + 8 FX -> Main Mix L/R
    //   + Main Mix L/R -> 8 stereo Matrix (post-fader stage 3)
    //   + Media A/B -> Main Mix L/R (default ON), Aux 1..16 (0.0f), Matrix 1..8 (0.0f)
    //   + TalkBack  -> Aux 1..16 (0.0f), Matrix 1..8 (0.0f)
    std::vector<SendSpec> specs;
    specs.reserve(2600);
    size_t logical = 0;

    // 1) 48 mono Ch -> 16 mono Aux (post-fader default ON)
    for (uint32_t ch = 0; ch < 48; ++ch) {
        for (uint32_t aux = 0; aux < 16; ++aux) {
            specs.push_back({kSrcChPostBase + ch, kDstAuxBase + aux, 0.04f});
            ++logical;
        }
    }

    // 2) 48 mono Ch -> 8 stereo FX
    for (uint32_t ch = 0; ch < 48; ++ch) {
        for (uint32_t fx = 0; fx < 8; ++fx) {
            const uint32_t dst_l = kDstFxBase + fx * 2;
            const float pan = (ch & 1u) ? 0.025f : 0.015f;
            specs.push_back({kSrcChPostBase + ch, dst_l, pan});
            specs.push_back({kSrcChPostBase + ch, dst_l + 1, 0.04f - pan});
            ++logical;
        }
    }

    // 3) 16 stereo Grp + 4 stereo FX -> 8 stereo Matrix
    for (uint32_t g = 0; g < 16; ++g) {
        for (uint32_t m = 0; m < 8; ++m) {
            specs.push_back({kSrcGroupBase + g * 2,     kDstMatrixBase + m * 2,     0.06f});
            specs.push_back({kSrcGroupBase + g * 2 + 1, kDstMatrixBase + m * 2 + 1, 0.06f});
            ++logical;
        }
    }
    for (uint32_t f = 0; f < 4; ++f) {
        for (uint32_t m = 0; m < 8; ++m) {
            specs.push_back({kSrcFxBase + f * 2,     kDstMatrixBase + m * 2,     0.05f});
            specs.push_back({kSrcFxBase + f * 2 + 1, kDstMatrixBase + m * 2 + 1, 0.05f});
            ++logical;
        }
    }

    // Main Mix L/R -> 8 stereo Matrix (Stage 3 post-fader feeds; default 0.0f)
    for (uint32_t m = 0; m < 8; ++m) {
        specs.push_back({kSrcMainL, kDstMatrixBase + m * 2,     0.0f});
        specs.push_back({kSrcMainR, kDstMatrixBase + m * 2 + 1, 0.0f});
    }

    // Structural bus assignments: 48 mono Ch -> 16 stereo Groups (3 ch per group)
    for (uint32_t ch = 0; ch < 48; ++ch) {
        const uint32_t g = ch / 3;
        specs.push_back({kSrcChPostBase + ch, kDstGroupBase + g * 2,     0.08f});
        specs.push_back({kSrcChPostBase + ch, kDstGroupBase + g * 2 + 1, 0.08f});
    }

    // Structural Main Mix: 48 mono Ch + 16 Group returns (0.0f default) + 8 FX returns
    for (uint32_t ch = 0; ch < 48; ++ch) {
        specs.push_back({kSrcChPostBase + ch, kDstMainL, 0.03f});
        specs.push_back({kSrcChPostBase + ch, kDstMainR, 0.03f});
    }
    for (uint32_t g = 0; g < 16; ++g) {
        specs.push_back({kSrcGroupBase + g * 2,     kDstMainL, 0.0f});
        specs.push_back({kSrcGroupBase + g * 2 + 1, kDstMainR, 0.0f});
    }
    for (uint32_t f = 0; f < 8; ++f) {
        specs.push_back({kSrcFxBase + f * 2,     kDstMainL, 0.12f});
        specs.push_back({kSrcFxBase + f * 2 + 1, kDstMainR, 0.12f});
    }

    // Media A & Media B -> Main Mix (assignable/detachable, default 1.0f),
    // Aux 1..16 (mono L+R sum, default 0.0f), Matrix 1..8 (default 0.0f).
    // Strictly ZERO routes to FX 1..8 or Groups.
    specs.push_back({kSrcMediaAL, kDstMainL, 1.0f});
    specs.push_back({kSrcMediaAR, kDstMainR, 1.0f});
    specs.push_back({kSrcMediaBL, kDstMainL, 1.0f});
    specs.push_back({kSrcMediaBR, kDstMainR, 1.0f});
    for (uint32_t aux = 0; aux < 16; ++aux) {
        specs.push_back({kSrcMediaAL, kDstAuxBase + aux, 0.0f});
        specs.push_back({kSrcMediaAR, kDstAuxBase + aux, 0.0f});
        specs.push_back({kSrcMediaBL, kDstAuxBase + aux, 0.0f});
        specs.push_back({kSrcMediaBR, kDstAuxBase + aux, 0.0f});
    }
    for (uint32_t m = 0; m < 8; ++m) {
        specs.push_back({kSrcMediaAL, kDstMatrixBase + m * 2,     0.0f});
        specs.push_back({kSrcMediaAR, kDstMatrixBase + m * 2 + 1, 0.0f});
        specs.push_back({kSrcMediaBL, kDstMatrixBase + m * 2,     0.0f});
        specs.push_back({kSrcMediaBR, kDstMatrixBase + m * 2 + 1, 0.0f});
    }

    // TalkBack A -> Aux 1..16 (pre-fader, default 0.0f) and Matrix 1..8 (default 0.0f).
    // Strictly ZERO routes to Main Mix, Group, or FX.
    for (uint32_t aux = 0; aux < 16; ++aux) {
        specs.push_back({kSrcTalkback, kDstAuxBase + aux, 0.0f});
    }
    for (uint32_t m = 0; m < 8; ++m) {
        specs.push_back({kSrcTalkback, kDstMatrixBase + m * 2,     0.0f});
        specs.push_back({kSrcTalkback, kDstMatrixBase + m * 2 + 1, 0.0f});
    }

    // Dormant ADR-014: TalkBack B -> Aux 1..16 only (default 0.0f; zero routes to Main/Grp/FX/Mtx).
    for (uint32_t aux = 0; aux < 16; ++aux) {
        specs.push_back({kSrcTalkbackB, kDstAuxBase + aux, 0.0f});
    }

    // Dormant ADR-014: FX 1..8 L/R -> Aux 1..16 (default 0.0f, 0% CPU when muted/inactive).
    for (uint32_t f = 0; f < 8; ++f) {
        for (uint32_t aux = 0; aux < 16; ++aux) {
            specs.push_back({kSrcFxBase + f * 2,     kDstAuxBase + aux, 0.0f});
            specs.push_back({kSrcFxBase + f * 2 + 1, kDstAuxBase + aux, 0.0f});
        }
    }

    if (out_logical_sends) {
        *out_logical_sends = logical;
    }
    return specs;
}

} // namespace olms::matrix

#endif // HWY_ONCE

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

#include <algorithm>
#include <cstring>

#undef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "matrix/sparse_matrix.cpp"
#include <hwy/foreach_target.h>
#include <hwy/highway.h>

HWY_BEFORE_NAMESPACE();
namespace olms::matrix::HWY_NAMESPACE {

namespace hn = hwy::HWY_NAMESPACE;

static void MacConstKernel(const float* HWY_RESTRICT src,
                           float* HWY_RESTRICT dst,
                           float gain,
                           uint32_t nframes) {
    const hn::ScalableTag<float> d;
    const auto vg = hn::Set(d, gain);
    const size_t lanes = hn::Lanes(d);
    size_t i = 0;
    for (; i + lanes <= nframes; i += lanes) {
        const auto vs = hn::LoadU(d, src + i);
        const auto vd = hn::LoadU(d, dst + i);
        hn::StoreU(hn::MulAdd(vs, vg, vd), d, dst + i);
    }
    for (; i < nframes; ++i) {
        dst[i] += src[i] * gain;
    }
}

} // namespace olms::matrix::HWY_NAMESPACE
HWY_AFTER_NAMESPACE();

#if HWY_ONCE

namespace olms::matrix {

HWY_EXPORT(MacConstKernel);

void SparseMatrix::init(uint32_t num_dst, const std::vector<SendSpec>& specs) noexcept {
    num_dst_ = num_dst;
    dst_offsets_.assign(num_dst + 1, 0);

    for (const auto& s : specs) {
        if (s.dst_idx < num_dst) {
            dst_offsets_[s.dst_idx + 1]++;
        }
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

    std::vector<uint32_t> write_pos = dst_offsets_;
    for (const auto& s : specs) {
        if (s.dst_idx >= num_dst) {
            continue;
        }
        const uint32_t idx = write_pos[s.dst_idx]++;
        src_idx_[idx] = s.src_idx;
        current_gain_[idx] = s.gain;
        target_gain_[idx] = s.gain;
    }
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
    const float cur = current_gain_[send_idx];
    target_gain_[send_idx] = target_gain;
    ramp_step_[send_idx] = (target_gain - cur) / static_cast<float>(ramp_samples);
    ramp_remaining_[send_idx] = ramp_samples;
}

void SparseMatrix::pull_range(const float* const* src_ptrs,
                              float* const* dst_ptrs,
                              uint32_t dst_begin,
                              uint32_t dst_end,
                              uint32_t nframes) noexcept {
    if (dst_end > num_dst_) {
        dst_end = num_dst_;
    }
    auto mac_fn = HWY_DYNAMIC_POINTER(MacConstKernel);

    for (uint32_t d = dst_begin; d < dst_end; ++d) {
        float* dst = dst_ptrs[d];
        std::memset(dst, 0, sizeof(float) * nframes);

        const uint32_t begin = dst_offsets_[d];
        const uint32_t end = dst_offsets_[d + 1];
        for (uint32_t k = begin; k < end; ++k) {
            const float* src = src_ptrs[src_idx_[k]];
            const uint32_t rem = ramp_remaining_[k];
            if (rem == 0) {
                const float g = current_gain_[k];
                if (g != 0.0f) {
                    mac_fn(src, dst, g, nframes);
                }
            } else {
                float g = current_gain_[k];
                const float step = ramp_step_[k];
                const uint32_t ramp_n = (rem < nframes) ? rem : nframes;
                for (uint32_t i = 0; i < ramp_n; ++i) {
                    g += step;
                    dst[i] += src[i] * g;
                }
                const uint32_t left = rem - ramp_n;
                ramp_remaining_[k] = left;
                if (left == 0) {
                    g = target_gain_[k];
                    current_gain_[k] = g;
                    ramp_step_[k] = 0.0f;
                    if (ramp_n < nframes && g != 0.0f) {
                        mac_fn(src + ramp_n, dst + ramp_n, g, nframes - ramp_n);
                    }
                } else {
                    current_gain_[k] = g;
                }
            }
        }
    }
}

std::vector<SparseMatrix::SendSpec>
SparseMatrix::build_canonical_48x48_routing(size_t* out_logical_sends) {
    // Exact 1,312 logical sends / >= 2,016 float ops per sample:
    //   1) 48 mono Ch -> 16 mono Aux     = 768 logical sends (768 float ops)
    //   2) 48 mono Ch -> 8 stereo FX     = 384 logical sends (768 float ops)
    //   3) 16 stereo Grp + 4 stereo FX   -> 8 stereo Matrix = 160 logical sends (320 float ops)
    //   Total logical sends = 768 + 384 + 160 = 1,312!
    //   Plus structural routing (48 Ch -> 16 stereo Grp + Main Mix L/R = 160+ float ops)
    //   giving >= 2,016 float MACs/sample.
    std::vector<SendSpec> specs;
    specs.reserve(2200);
    size_t logical = 0;

    // 1) 48 mono Ch -> 16 mono Aux (768 logical, 768 float ops)
    for (uint32_t ch = 0; ch < 48; ++ch) {
        for (uint32_t aux = 0; aux < 16; ++aux) {
            specs.push_back({ch, aux, 0.04f});
            ++logical;
        }
    }

    // 2) 48 mono Ch -> 8 stereo FX (384 logical, 768 float ops)
    for (uint32_t ch = 0; ch < 48; ++ch) {
        for (uint32_t fx = 0; fx < 8; ++fx) {
            const uint32_t dst_l = 48 + fx * 2;
            const uint32_t dst_r = dst_l + 1;
            const float pan = (ch & 1u) ? 0.025f : 0.015f;
            specs.push_back({ch, dst_l, pan});
            specs.push_back({ch, dst_r, 0.04f - pan});
            ++logical;
        }
    }

    // 3) 16 stereo Grp + 4 stereo FX -> 8 stereo Matrix (160 logical, 320 float ops)
    for (uint32_t g = 0; g < 16; ++g) {
        for (uint32_t m = 0; m < 8; ++m) {
            specs.push_back({48 + g * 2, 64 + m * 2, 0.06f});
            specs.push_back({48 + g * 2 + 1, 64 + m * 2 + 1, 0.06f});
            ++logical;
        }
    }
    for (uint32_t f = 0; f < 4; ++f) {
        for (uint32_t m = 0; m < 8; ++m) {
            specs.push_back({80 + f * 2, 64 + m * 2, 0.05f});
            specs.push_back({80 + f * 2 + 1, 64 + m * 2 + 1, 0.05f});
            ++logical;
        }
    }

    // Structural bus assignments: 48 mono Ch -> 16 stereo Groups (3 ch per stereo group = 96 float ops)
    for (uint32_t ch = 0; ch < 48; ++ch) {
        const uint32_t g = ch / 3;
        const float l_gain = 0.08f;
        const float r_gain = 0.08f;
        specs.push_back({ch, 16 + g * 2, l_gain});
        specs.push_back({ch, 16 + g * 2 + 1, r_gain});
    }

    // Structural Main Mix: 48 mono Ch (96 float ops) + 8 stereo FX returns (16 float ops)
    for (uint32_t ch = 0; ch < 48; ++ch) {
        specs.push_back({ch, 80, 0.03f});
        specs.push_back({ch, 81, 0.03f});
    }
    for (uint32_t f = 0; f < 8; ++f) {
        specs.push_back({80 + f * 2, 80, 0.12f});
        specs.push_back({80 + f * 2 + 1, 81, 0.12f});
    }

    if (out_logical_sends) {
        *out_logical_sends = logical;
    }
    return specs;
}

} // namespace olms::matrix

#endif // HWY_ONCE

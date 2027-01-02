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

#include "dsp/tpt_svf.hpp"

#include <algorithm>
#include <cmath>

#ifndef OLMS_TPT_SVF_CASCADE_TYPES
#define OLMS_TPT_SVF_CASCADE_TYPES
namespace olms::dsp {

struct alignas(32) Cascade4Data {
    double a1[4];
    double a2[4];
    double a3[4];
    double m0[4];
    double m1[4];
    double m2[4];
    double s1[4];
    double s2[4];
};

struct alignas(32) Cascade8Data {
    double a1[8];
    double a2[8];
    double a3[8];
    double m0[8];
    double m1[8];
    double m2[8];
    double s1[8];
    double s2[8];
};

} // namespace olms::dsp
#endif // OLMS_TPT_SVF_CASCADE_TYPES

#undef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "dsp/tpt_svf.cpp"
#include <hwy/foreach_target.h>
#include <hwy/highway.h>

HWY_BEFORE_NAMESPACE();
namespace olms::dsp::HWY_NAMESPACE {

namespace hn = hwy::HWY_NAMESPACE;

template <typename Data>
HWY_INLINE double ScalarStep(Data* HWY_RESTRICT st, uint32_t j, double v0) noexcept {
    const double s1 = st->s1[j];
    const double s2 = st->s2[j];
    const double v3 = v0 - s2;
    const double v1 = st->a1[j] * s1 + st->a2[j] * v3;
    const double v2 = s2 + st->a2[j] * s1 + st->a3[j] * v3;
    st->s1[j] = 2.0 * v1 - s1;
    st->s2[j] = 2.0 * v2 - s2;
    return st->m0[j] * v0 + st->m1[j] * v1 + st->m2[j] * v2;
}

template <typename Data, uint32_t N>
HWY_INLINE void FlushCascadeDenormals(Data* HWY_RESTRICT st) noexcept {
    constexpr double kFlush = 1e-25;
    for (uint32_t j = 0; j < N; ++j) {
        if (st->s1[j] < kFlush && st->s1[j] > -kFlush) st->s1[j] = 0.0;
        if (st->s2[j] < kFlush && st->s2[j] > -kFlush) st->s2[j] = 0.0;
    }
}

static void ProcessCascade4F64(float* HWY_RESTRICT buf,
                               uint32_t nframes,
                               Cascade4Data* HWY_RESTRICT st) {
#if HWY_HAVE_FLOAT64 && (HWY_TARGET <= HWY_AVX2)
    if (nframes >= 4) {
        const hn::CappedTag<double, 4> d;
        const auto lane0_mask = hn::FirstN(d, 1);
        const auto vtwo = hn::Set(d, 2.0);

        // Prologue: fill diagonal pipeline for t = 0, 1, 2
        double pipe[3];
        for (int i = 0; i < 3; ++i) {
            double v = static_cast<double>(buf[i]);
            for (int j = 0; j <= 2 - i; ++j) {
                v = ScalarStep(st, static_cast<uint32_t>(j), v);
            }
            pipe[2 - i] = v;
        }

        const auto a1 = hn::Load(d, st->a1);
        const auto a2 = hn::Load(d, st->a2);
        const auto a3 = hn::Load(d, st->a3);
        const auto m0 = hn::Load(d, st->m0);
        const auto m1 = hn::Load(d, st->m1);
        const auto m2 = hn::Load(d, st->m2);
        auto s1 = hn::Load(d, st->s1);
        auto s2 = hn::Load(d, st->s2);

        const double init_v0[4] = {
            static_cast<double>(buf[3]), pipe[0], pipe[1], pipe[2]
        };
        auto v0 = hn::LoadU(d, init_v0);

        hn::Vec<decltype(d)> y{};
        for (uint32_t t = 3; t < nframes; ++t) {
            const auto v3 = hn::Sub(v0, s2);
            const auto v1 = hn::MulAdd(a2, v3, hn::Mul(a1, s1));
            const auto v2 = hn::MulAdd(a3, v3, hn::MulAdd(a2, s1, s2));
            s1 = hn::MulSub(vtwo, v1, s1);
            s2 = hn::MulSub(vtwo, v2, s2);
            y = hn::MulAdd(m2, v2, hn::MulAdd(m1, v1, hn::Mul(m0, v0)));

            buf[t - 3] = static_cast<float>(hn::ExtractLane(y, 3));
            if (t + 1 < nframes) {
                const double next_x = static_cast<double>(buf[t + 1]);
                v0 = hn::IfThenElse(lane0_mask, hn::Set(d, next_x), hn::SlideUpLanes(d, y, 1));
            }
        }

        hn::Store(s1, d, st->s1);
        hn::Store(s2, d, st->s2);

        double tail[3];
        double y_out[4];
        hn::StoreU(y, d, y_out);
        tail[0] = y_out[0]; // y0[n-1]
        tail[1] = y_out[1]; // y1[n-2]
        tail[2] = y_out[2]; // y2[n-3]

        // Epilogue: drain final 3 output samples
        for (int k = 0; k < 3; ++k) {
            double v = tail[2 - k];
            for (int j = 3 - k; j < 4; ++j) {
                v = ScalarStep(st, static_cast<uint32_t>(j), v);
            }
            buf[nframes - 3 + static_cast<uint32_t>(k)] = static_cast<float>(v);
        }

        FlushCascadeDenormals<Cascade4Data, 4>(st);
        return;
    }
#endif
    for (uint32_t i = 0; i < nframes; ++i) {
        double v = static_cast<double>(buf[i]);
        v = ScalarStep(st, 0, v);
        v = ScalarStep(st, 1, v);
        v = ScalarStep(st, 2, v);
        v = ScalarStep(st, 3, v);
        buf[i] = static_cast<float>(v);
    }
    FlushCascadeDenormals<Cascade4Data, 4>(st);
}

static void ProcessCascade8F64(float* HWY_RESTRICT buf,
                               uint32_t nframes,
                               Cascade8Data* HWY_RESTRICT st) {
#if HWY_HAVE_FLOAT64 && (HWY_TARGET <= HWY_AVX2)
    if (nframes >= 8) {
        const hn::CappedTag<double, 4> d;
        const auto lane0_mask = hn::FirstN(d, 1);
        const auto vtwo = hn::Set(d, 2.0);

        // Prologue: fill 7-deep diagonal pipeline for t = 0..6
        double pipe[7];
        for (int i = 0; i < 7; ++i) {
            double v = static_cast<double>(buf[i]);
            for (int j = 0; j <= 6 - i; ++j) {
                v = ScalarStep(st, static_cast<uint32_t>(j), v);
            }
            pipe[6 - i] = v;
        }

        const auto a1A = hn::Load(d, st->a1 + 0);
        const auto a2A = hn::Load(d, st->a2 + 0);
        const auto a3A = hn::Load(d, st->a3 + 0);
        const auto m0A = hn::Load(d, st->m0 + 0);
        const auto m1A = hn::Load(d, st->m1 + 0);
        const auto m2A = hn::Load(d, st->m2 + 0);
        auto s1A = hn::Load(d, st->s1 + 0);
        auto s2A = hn::Load(d, st->s2 + 0);

        const auto a1B = hn::Load(d, st->a1 + 4);
        const auto a2B = hn::Load(d, st->a2 + 4);
        const auto a3B = hn::Load(d, st->a3 + 4);
        const auto m0B = hn::Load(d, st->m0 + 4);
        const auto m1B = hn::Load(d, st->m1 + 4);
        const auto m2B = hn::Load(d, st->m2 + 4);
        auto s1B = hn::Load(d, st->s1 + 4);
        auto s2B = hn::Load(d, st->s2 + 4);

        const double init_v0A[4] = {
            static_cast<double>(buf[7]), pipe[0], pipe[1], pipe[2]
        };
        const double init_v0B[4] = {
            pipe[3], pipe[4], pipe[5], pipe[6]
        };
        auto v0A = hn::LoadU(d, init_v0A);
        auto v0B = hn::LoadU(d, init_v0B);

        hn::Vec<decltype(d)> yA{};
        hn::Vec<decltype(d)> yB{};
        // Interleaved dual-vector A (bands 0..3) and B (bands 4..7) saturate both FMA ports
        for (uint32_t t = 7; t < nframes; ++t) {
            const auto v3A = hn::Sub(v0A, s2A);
            const auto v3B = hn::Sub(v0B, s2B);

            const auto v1A = hn::MulAdd(a2A, v3A, hn::Mul(a1A, s1A));
            const auto v1B = hn::MulAdd(a2B, v3B, hn::Mul(a1B, s1B));

            const auto v2A = hn::MulAdd(a3A, v3A, hn::MulAdd(a2A, s1A, s2A));
            const auto v2B = hn::MulAdd(a3B, v3B, hn::MulAdd(a2B, s1B, s2B));

            s1A = hn::MulSub(vtwo, v1A, s1A);
            s1B = hn::MulSub(vtwo, v1B, s1B);

            s2A = hn::MulSub(vtwo, v2A, s2A);
            s2B = hn::MulSub(vtwo, v2B, s2B);

            yA = hn::MulAdd(m2A, v2A, hn::MulAdd(m1A, v1A, hn::Mul(m0A, v0A)));
            yB = hn::MulAdd(m2B, v2B, hn::MulAdd(m1B, v1B, hn::Mul(m0B, v0B)));

            buf[t - 7] = static_cast<float>(hn::ExtractLane(yB, 3));
            if (t + 1 < nframes) {
                const double mid = hn::ExtractLane(yA, 3);
                const double next_x = static_cast<double>(buf[t + 1]);
                v0B = hn::IfThenElse(lane0_mask, hn::Set(d, mid), hn::SlideUpLanes(d, yB, 1));
                v0A = hn::IfThenElse(lane0_mask, hn::Set(d, next_x), hn::SlideUpLanes(d, yA, 1));
            }
        }

        hn::Store(s1A, d, st->s1 + 0);
        hn::Store(s2A, d, st->s2 + 0);
        hn::Store(s1B, d, st->s1 + 4);
        hn::Store(s2B, d, st->s2 + 4);

        double outA[4], outB[4];
        hn::StoreU(yA, d, outA);
        hn::StoreU(yB, d, outB);
        const double tail[7] = {
            outA[0], outA[1], outA[2], outA[3], outB[0], outB[1], outB[2]
        };

        // Epilogue: drain final 7 output samples
        for (int k = 0; k < 7; ++k) {
            double v = tail[6 - k];
            for (int j = 7 - k; j < 8; ++j) {
                v = ScalarStep(st, static_cast<uint32_t>(j), v);
            }
            buf[nframes - 7 + static_cast<uint32_t>(k)] = static_cast<float>(v);
        }

        FlushCascadeDenormals<Cascade8Data, 8>(st);
        return;
    }
#endif
    for (uint32_t i = 0; i < nframes; ++i) {
        double v = static_cast<double>(buf[i]);
        for (uint32_t j = 0; j < 8; ++j) {
            v = ScalarStep(st, j, v);
        }
        buf[i] = static_cast<float>(v);
    }
    FlushCascadeDenormals<Cascade8Data, 8>(st);
}

} // namespace olms::dsp::HWY_NAMESPACE
HWY_AFTER_NAMESPACE();

#if HWY_ONCE

namespace olms::dsp {

HWY_EXPORT(ProcessCascade4F64);
HWY_EXPORT(ProcessCascade8F64);

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kButterQ12 = 0.7071067811865476;
constexpr double kButterQ24_0 = 0.541196100146197;
constexpr double kButterQ24_1 = 1.3065629648763766;
constexpr double kDenormFlush = 1e-25;

inline double clamp_d(double v, double lo, double hi) noexcept {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline void run_steady_cascade(TptSvfSection* sections, uint32_t count, float* buf, uint32_t nframes) noexcept {
    uint32_t active_idx[8];
    uint32_t active_n = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (!sections[i].is_unity_steady()) {
            active_idx[active_n++] = i;
        }
    }
    if (active_n == 0) {
        return;
    }

    if (active_n <= 4) {
        Cascade4Data st{};
        for (uint32_t j = 0; j < active_n; ++j) {
            sections[active_idx[j]].export_steady(
                st.a1[j], st.a2[j], st.a3[j],
                st.m0[j], st.m1[j], st.m2[j],
                st.s1[j], st.s2[j]);
        }
        for (uint32_t j = active_n; j < 4; ++j) {
            st.a1[j] = 1.0; st.a2[j] = 0.0; st.a3[j] = 0.0;
            st.m0[j] = 1.0; st.m1[j] = 0.0; st.m2[j] = 0.0;
            st.s1[j] = 0.0; st.s2[j] = 0.0;
        }
        HWY_DYNAMIC_DISPATCH(ProcessCascade4F64)(buf, nframes, &st);
        for (uint32_t j = 0; j < active_n; ++j) {
            sections[active_idx[j]].import_state(st.s1[j], st.s2[j]);
        }
        return;
    }

    Cascade8Data st{};
    for (uint32_t j = 0; j < active_n; ++j) {
        sections[active_idx[j]].export_steady(
            st.a1[j], st.a2[j], st.a3[j],
            st.m0[j], st.m1[j], st.m2[j],
            st.s1[j], st.s2[j]);
    }
    for (uint32_t j = active_n; j < 8; ++j) {
        st.a1[j] = 1.0; st.a2[j] = 0.0; st.a3[j] = 0.0;
        st.m0[j] = 1.0; st.m1[j] = 0.0; st.m2[j] = 0.0;
        st.s1[j] = 0.0; st.s2[j] = 0.0;
    }
    HWY_DYNAMIC_DISPATCH(ProcessCascade8F64)(buf, nframes, &st);
    for (uint32_t j = 0; j < active_n; ++j) {
        sections[active_idx[j]].import_state(st.s1[j], st.s2[j]);
    }
}

} // namespace

TptSvfSection::Coeffs TptSvfSection::compute_coeffs(double sample_rate,
                                                    SvfMode mode,
                                                    double freq_hz,
                                                    double q,
                                                    double gain_db) noexcept {
    Coeffs c{};
    if (mode == SvfMode::Bypass) {
        c.g = 0.0;
        c.k = 1.0 / kButterQ12;
        c.m0 = 1.0;
        c.m1 = 0.0;
        c.m2 = 0.0;
        return c;
    }

    const double sr = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    const double f = clamp_d(freq_hz, 10.0, 0.49 * sr);
    const double q_c = clamp_d(q, 0.1, 20.0);
    const double g_db = clamp_d(gain_db, -24.0, 24.0);
    const double g0 = std::tan(kPi * f / sr);

    switch (mode) {
        case SvfMode::LowPass:
            c.g = g0;
            c.k = 1.0 / q_c;
            c.m0 = 0.0;
            c.m1 = 0.0;
            c.m2 = 1.0;
            break;
        case SvfMode::HighPass:
            c.g = g0;
            c.k = 1.0 / q_c;
            c.m0 = 1.0;
            c.m1 = -c.k;
            c.m2 = -1.0;
            break;
        case SvfMode::Notch:
            c.g = g0;
            c.k = 1.0 / q_c;
            c.m0 = 1.0;
            c.m1 = -c.k;
            c.m2 = 0.0;
            break;
        case SvfMode::Allpass:
            c.g = g0;
            c.k = 1.0 / q_c;
            c.m0 = 1.0;
            c.m1 = -2.0 * c.k;
            c.m2 = 0.0;
            break;
        case SvfMode::BandPass:
            c.g = g0;
            c.k = 1.0 / q_c;
            c.m0 = 0.0;
            c.m1 = c.k; // constant 0 dB peak gain at center frequency
            c.m2 = 0.0;
            break;
        case SvfMode::Bell: {
            const double A = std::pow(10.0, g_db / 40.0);
            c.g = g0;
            c.k = 1.0 / (q_c * A);
            c.m0 = 1.0;
            c.m1 = c.k * (A * A - 1.0);
            c.m2 = 0.0;
            break;
        }
        case SvfMode::LowShelf: {
            const double A = std::pow(10.0, g_db / 40.0);
            c.g = g0 / std::sqrt(A);
            c.k = 1.0 / q_c;
            c.m0 = 1.0;
            c.m1 = c.k * (A - 1.0);
            c.m2 = A * A - 1.0;
            break;
        }
        case SvfMode::HighShelf: {
            const double A = std::pow(10.0, g_db / 40.0);
            c.g = g0 * std::sqrt(A);
            c.k = 1.0 / q_c;
            c.m0 = A * A;
            c.m1 = c.k * (1.0 - A) * A;
            c.m2 = 1.0 - A * A;
            break;
        }
        case SvfMode::Bypass:
            break;
    }
    return c;
}

void TptSvfSection::update_cached_a() noexcept {
    a1_ = 1.0 / (1.0 + g_ * (g_ + k_));
    a2_ = g_ * a1_;
    a3_ = g_ * a2_;
}

void TptSvfSection::flush_denormals() noexcept {
    if (std::fabs(ic1eq_) < kDenormFlush) ic1eq_ = 0.0;
    if (std::fabs(ic2eq_) < kDenormFlush) ic2eq_ = 0.0;
}

void TptSvfSection::init(double sample_rate) noexcept {
    sample_rate_ = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    ic1eq_ = 0.0;
    ic2eq_ = 0.0;
    g_ = g_tgt_ = 0.0;
    k_ = k_tgt_ = 1.0 / kButterQ12;
    m0_ = m0_tgt_ = 1.0;
    m1_ = m1_tgt_ = 0.0;
    m2_ = m2_tgt_ = 0.0;
    g_step_ = k_step_ = m0_step_ = m1_step_ = m2_step_ = 0.0;
    smooth_rem_ = 0;
    bypassed_ = true;
    target_bypassed_ = true;
    update_cached_a();
}

void TptSvfSection::reset() noexcept {
    ic1eq_ = 0.0;
    ic2eq_ = 0.0;
}

void TptSvfSection::set_params(SvfMode mode,
                               double freq_hz,
                               double q,
                               double gain_db,
                               uint32_t smooth_samples) noexcept {
    const bool new_bypass = (mode == SvfMode::Bypass);
    const Coeffs c = compute_coeffs(sample_rate_, mode, freq_hz, q, gain_db);

    if (new_bypass && bypassed_ && smooth_rem_ == 0) {
        return;
    }

    if (new_bypass) {
        target_bypassed_ = true;
        g_tgt_ = g_;
        k_tgt_ = k_;
        m0_tgt_ = 1.0;
        m1_tgt_ = 0.0;
        m2_tgt_ = 0.0;
    } else if (bypassed_ && smooth_rem_ == 0) {
        ic1eq_ = 0.0;
        ic2eq_ = 0.0;
        g_ = g_tgt_ = c.g;
        k_ = k_tgt_ = c.k;
        m0_ = 1.0;
        m1_ = 0.0;
        m2_ = 0.0;
        m0_tgt_ = c.m0;
        m1_tgt_ = c.m1;
        m2_tgt_ = c.m2;
        bypassed_ = false;
        target_bypassed_ = false;
        update_cached_a();
    } else {
        target_bypassed_ = false;
        g_tgt_ = c.g;
        k_tgt_ = c.k;
        m0_tgt_ = c.m0;
        m1_tgt_ = c.m1;
        m2_tgt_ = c.m2;
    }

    if (smooth_samples == 0) {
        g_ = g_tgt_;
        k_ = k_tgt_;
        m0_ = m0_tgt_;
        m1_ = m1_tgt_;
        m2_ = m2_tgt_;
        g_step_ = k_step_ = m0_step_ = m1_step_ = m2_step_ = 0.0;
        smooth_rem_ = 0;
        bypassed_ = target_bypassed_;
        if (bypassed_) {
            ic1eq_ = 0.0;
            ic2eq_ = 0.0;
        }
        update_cached_a();
        return;
    }

    if (g_tgt_ == g_ && k_tgt_ == k_ &&
        m0_tgt_ == m0_ && m1_tgt_ == m1_ && m2_tgt_ == m2_ &&
        smooth_rem_ == 0) {
        bypassed_ = target_bypassed_;
        return;
    }

    const double inv_n = 1.0 / static_cast<double>(smooth_samples);
    g_step_  = (g_tgt_  - g_)  * inv_n;
    k_step_  = (k_tgt_  - k_)  * inv_n;
    m0_step_ = (m0_tgt_ - m0_) * inv_n;
    m1_step_ = (m1_tgt_ - m1_) * inv_n;
    m2_step_ = (m2_tgt_ - m2_) * inv_n;
    smooth_rem_ = smooth_samples;
}

void TptSvfSection::process_double(double* buf, uint32_t nframes) noexcept {
    if (smooth_rem_ == 0) {
        if (bypassed_ || (m0_ == 1.0 && m1_ == 0.0 && m2_ == 0.0)) {
            return;
        }
        const double a1 = a1_;
        const double a2 = a2_;
        const double a3 = a3_;
        const double m0 = m0_;
        const double m1 = m1_;
        const double m2 = m2_;
        double s1 = ic1eq_;
        double s2 = ic2eq_;
        for (uint32_t i = 0; i < nframes; ++i) {
            const double v0 = buf[i];
            const double v3 = v0 - s2;
            const double v1 = a1 * s1 + a2 * v3;
            const double v2 = s2 + a2 * s1 + a3 * v3;
            s1 = 2.0 * v1 - s1;
            s2 = 2.0 * v2 - s2;
            buf[i] = m0 * v0 + m1 * v1 + m2 * v2;
        }
        ic1eq_ = s1;
        ic2eq_ = s2;
        flush_denormals();
        return;
    }

    double g = g_;
    double k = k_;
    double m0 = m0_;
    double m1 = m1_;
    double m2 = m2_;
    double s1 = ic1eq_;
    double s2 = ic2eq_;
    uint32_t rem = smooth_rem_;

    for (uint32_t i = 0; i < nframes; ++i) {
        if (rem > 0) {
            g  += g_step_;
            k  += k_step_;
            m0 += m0_step_;
            m1 += m1_step_;
            m2 += m2_step_;
            --rem;
            if (rem == 0) {
                g  = g_tgt_;
                k  = k_tgt_;
                m0 = m0_tgt_;
                m1 = m1_tgt_;
                m2 = m2_tgt_;
            }
        }
        const double a1 = 1.0 / (1.0 + g * (g + k));
        const double a2 = g * a1;
        const double a3 = g * a2;
        const double v0 = buf[i];
        const double v3 = v0 - s2;
        const double v1 = a1 * s1 + a2 * v3;
        const double v2 = s2 + a2 * s1 + a3 * v3;
        s1 = 2.0 * v1 - s1;
        s2 = 2.0 * v2 - s2;
        buf[i] = m0 * v0 + m1 * v1 + m2 * v2;
    }

    g_ = g;
    k_ = k;
    m0_ = m0;
    m1_ = m1;
    m2_ = m2;
    ic1eq_ = s1;
    ic2eq_ = s2;
    smooth_rem_ = rem;
    if (rem == 0) {
        g_step_ = k_step_ = m0_step_ = m1_step_ = m2_step_ = 0.0;
        bypassed_ = target_bypassed_;
        if (bypassed_) {
            ic1eq_ = 0.0;
            ic2eq_ = 0.0;
        }
    }
    update_cached_a();
    flush_denormals();
}

void TptSvfSection::process_float(float* buf, uint32_t nframes) noexcept {
    if (is_unity_steady()) {
        return;
    }
    double tmp[256];
    uint32_t off = 0;
    while (off < nframes) {
        const uint32_t chunk = (nframes - off < 256u) ? (nframes - off) : 256u;
        for (uint32_t i = 0; i < chunk; ++i) tmp[i] = static_cast<double>(buf[off + i]);
        process_double(tmp, chunk);
        for (uint32_t i = 0; i < chunk; ++i) buf[off + i] = static_cast<float>(tmp[i]);
        off += chunk;
    }
}

void TptSvfHpfLpf::init(double sample_rate) noexcept {
    sample_rate_ = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    hpf_[0].init(sample_rate_);
    hpf_[1].init(sample_rate_);
    lpf_[0].init(sample_rate_);
    lpf_[1].init(sample_rate_);
}

void TptSvfHpfLpf::reset() noexcept {
    hpf_[0].reset();
    hpf_[1].reset();
    lpf_[0].reset();
    lpf_[1].reset();
}

void TptSvfHpfLpf::set_hpf(bool enabled,
                           float freq_hz,
                           uint8_t slope,
                           uint32_t smooth_samples) noexcept {
    const double f = clamp_d(static_cast<double>(freq_hz), 20.0, 500.0);
    if (!enabled) {
        hpf_[0].set_params(SvfMode::Bypass, f, kButterQ12, 0.0, smooth_samples);
        hpf_[1].set_params(SvfMode::Bypass, f, kButterQ12, 0.0, smooth_samples);
        return;
    }
    if (slope >= 2) {
        hpf_[0].set_params(SvfMode::HighPass, f, kButterQ24_0, 0.0, smooth_samples);
        hpf_[1].set_params(SvfMode::HighPass, f, kButterQ24_1, 0.0, smooth_samples);
    } else {
        hpf_[0].set_params(SvfMode::HighPass, f, kButterQ12, 0.0, smooth_samples);
        hpf_[1].set_params(SvfMode::Bypass, f, kButterQ12, 0.0, smooth_samples);
    }
}

void TptSvfHpfLpf::set_lpf(bool enabled,
                           float freq_hz,
                           uint8_t slope,
                           uint32_t smooth_samples) noexcept {
    const double f = clamp_d(static_cast<double>(freq_hz), 2000.0, std::min(20000.0, 0.49 * sample_rate_));
    if (!enabled) {
        lpf_[0].set_params(SvfMode::Bypass, f, kButterQ12, 0.0, smooth_samples);
        lpf_[1].set_params(SvfMode::Bypass, f, kButterQ12, 0.0, smooth_samples);
        return;
    }
    if (slope >= 2) {
        lpf_[0].set_params(SvfMode::LowPass, f, kButterQ24_0, 0.0, smooth_samples);
        lpf_[1].set_params(SvfMode::LowPass, f, kButterQ24_1, 0.0, smooth_samples);
    } else {
        lpf_[0].set_params(SvfMode::LowPass, f, kButterQ12, 0.0, smooth_samples);
        lpf_[1].set_params(SvfMode::Bypass, f, kButterQ12, 0.0, smooth_samples);
    }
}

void TptSvfHpfLpf::process_in_place(float* buf, uint32_t nframes) noexcept {
    if (nframes == 0 || nframes > kMaxBlock) return;
    if (hpf_[0].is_smoothing() || hpf_[1].is_smoothing() ||
        lpf_[0].is_smoothing() || lpf_[1].is_smoothing()) {
        alignas(64) double work[kMaxBlock];
        for (uint32_t i = 0; i < nframes; ++i) work[i] = static_cast<double>(buf[i]);
        hpf_[0].process_double(work, nframes);
        hpf_[1].process_double(work, nframes);
        lpf_[0].process_double(work, nframes);
        lpf_[1].process_double(work, nframes);
        for (uint32_t i = 0; i < nframes; ++i) buf[i] = static_cast<float>(work[i]);
        return;
    }

    TptSvfSection* all[4] = { &hpf_[0], &hpf_[1], &lpf_[0], &lpf_[1] };
    uint32_t active_idx[4];
    uint32_t active_n = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        if (!all[i]->is_unity_steady()) active_idx[active_n++] = i;
    }
    if (active_n == 0) return;

    Cascade4Data st{};
    for (uint32_t j = 0; j < active_n; ++j) {
        all[active_idx[j]]->export_steady(
            st.a1[j], st.a2[j], st.a3[j],
            st.m0[j], st.m1[j], st.m2[j],
            st.s1[j], st.s2[j]);
    }
    for (uint32_t j = active_n; j < 4; ++j) {
        st.a1[j] = 1.0; st.a2[j] = 0.0; st.a3[j] = 0.0;
        st.m0[j] = 1.0; st.m1[j] = 0.0; st.m2[j] = 0.0;
        st.s1[j] = 0.0; st.s2[j] = 0.0;
    }
    HWY_DYNAMIC_DISPATCH(ProcessCascade4F64)(buf, nframes, &st);
    for (uint32_t j = 0; j < active_n; ++j) {
        all[active_idx[j]]->import_state(st.s1[j], st.s2[j]);
    }
}

void TptSvfEq8::init(double sample_rate) noexcept {
    for (uint32_t b = 0; b < kNumBands; ++b) {
        bands_[b].init(sample_rate);
    }
}

void TptSvfEq8::reset() noexcept {
    for (uint32_t b = 0; b < kNumBands; ++b) {
        bands_[b].reset();
    }
}

void TptSvfEq8::set_band(uint32_t band,
                         const EqBandParams& params,
                         uint32_t smooth_samples) noexcept {
    if (band >= kNumBands) return;
    const SvfMode mode = params.enabled ? params.mode : SvfMode::Bypass;
    bands_[band].set_params(mode,
                            static_cast<double>(params.freq),
                            static_cast<double>(params.q),
                            static_cast<double>(params.gain_db),
                            smooth_samples);
}

void TptSvfEq8::process_in_place(float* buf, uint32_t nframes) noexcept {
    if (nframes == 0 || nframes > kMaxBlock) return;
    bool any_smoothing = false;
    bool any_active = false;
    for (uint32_t b = 0; b < kNumBands; ++b) {
        if (bands_[b].is_smoothing()) {
            any_smoothing = true;
            any_active = true;
            break;
        }
        if (!bands_[b].is_unity_steady()) {
            any_active = true;
        }
    }
    if (!any_active) return;

    if (any_smoothing) {
        alignas(64) double work[kMaxBlock];
        for (uint32_t i = 0; i < nframes; ++i) work[i] = static_cast<double>(buf[i]);
        for (uint32_t b = 0; b < kNumBands; ++b) {
            bands_[b].process_double(work, nframes);
        }
        for (uint32_t i = 0; i < nframes; ++i) buf[i] = static_cast<float>(work[i]);
        return;
    }

    run_steady_cascade(bands_, kNumBands, buf, nframes);
}

} // namespace olms::dsp

#endif // HWY_ONCE

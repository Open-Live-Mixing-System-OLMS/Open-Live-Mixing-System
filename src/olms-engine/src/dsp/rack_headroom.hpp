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

#ifndef OLMS_ENGINE_DSP_RACK_HEADROOM_HPP
#define OLMS_ENGINE_DSP_RACK_HEADROOM_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace olms::dsp {

constexpr double kSpeedOfSoundMPerMs = 0.340; // 340 m/s -> 0.340 m/ms

constexpr bool is_supported_rack_sr(uint32_t sr) noexcept {
    return sr == 44100u || sr == 48000u || sr == 88200u || sr == 96000u;
}

constexpr double block_budget_us(uint32_t sr, uint32_t bs) noexcept {
    if (sr == 0u || bs == 0u) return 0.0;
    return (static_cast<double>(bs) * 1000000.0) / static_cast<double>(sr);
}

constexpr double samples_to_ms(uint32_t samples, uint32_t sr) noexcept {
    if (sr == 0u) return 0.0;
    return (static_cast<double>(samples) * 1000.0) / static_cast<double>(sr);
}

constexpr double ms_to_air_meters(double ms) noexcept {
    return ms * kSpeedOfSoundMPerMs;
}

struct HeadroomMetrics {
    double budget_us{0.0};
    double p99_cb_us{0.0};
    double max_cb_us{0.0};
    double peak_pct{0.0};
    double effective_ceiling_pct{70.0};
    double safe_headroom_pct{100.0};
    const char* zone{"GREEN"};
    uint32_t est_light_strips{0};
    uint32_t est_stereo_reverbs{0};
};

// Off-RT calculation (Core 0) of peak-based DSP headroom calibrated against
// active SR/buffer deadline, 60-80% safety ceiling, and thermal throttling.
inline HeadroomMetrics compute_headroom_metrics(uint32_t sr,
                                                uint32_t bs,
                                                double p99_cb_us,
                                                double max_cb_us,
                                                double cpu_ceiling_pct,
                                                bool thermal_throttle) noexcept {
    HeadroomMetrics m{};
    m.budget_us = block_budget_us(sr, bs);
    m.p99_cb_us = (p99_cb_us > 0.0) ? p99_cb_us : 0.0;
    m.max_cb_us = (max_cb_us > m.p99_cb_us) ? max_cb_us : m.p99_cb_us;

    const double clamped_ceil = std::clamp(cpu_ceiling_pct, 60.0, 80.0);
    m.effective_ceiling_pct = thermal_throttle ? std::max(40.0, clamped_ceil - 20.0) : clamped_ceil;

    if (m.budget_us > 0.0) {
        m.peak_pct = (m.p99_cb_us / m.budget_us) * 100.0;
        const double raw_hr = 100.0 * (1.0 - (m.peak_pct / m.effective_ceiling_pct));
        m.safe_headroom_pct = std::clamp(raw_hr, 0.0, 100.0);

        const double remaining_us = std::max(0.0, m.budget_us * (m.effective_ceiling_pct / 100.0) - m.p99_cb_us);
        // Heuristic capacity guides scaled to active SR/block: ~30 us/light strip, ~95 us/stereo reverb @ 48k/64
        const double scale = (sr > 0u) ? (static_cast<double>(sr) / 48000.0) : 1.0;
        m.est_light_strips = static_cast<uint32_t>(remaining_us / (30.0 * scale));
        m.est_stereo_reverbs = static_cast<uint32_t>(remaining_us / (95.0 * scale));
    }

    if (m.safe_headroom_pct < 10.0 || m.peak_pct >= m.effective_ceiling_pct) {
        m.zone = "RED";
    } else if (thermal_throttle || m.safe_headroom_pct < 30.0) {
        m.zone = "YELLOW";
    } else {
        m.zone = "GREEN";
    }
    return m;
}

template <size_t N>
inline double compute_p99_us_ns(const uint64_t (&samples_ns)[N], size_t count) noexcept {
    const size_t n = (count < N) ? count : N;
    if (n == 0) return 0.0;
    uint64_t tmp[N]{};
    for (size_t i = 0; i < n; ++i) tmp[i] = samples_ns[i];
    std::sort(tmp, tmp + n);
    size_t idx = (n * 99) / 100;
    if (idx >= n) idx = n - 1;
    return static_cast<double>(tmp[idx]) / 1000.0;
}

} // namespace olms::dsp

#endif // OLMS_ENGINE_DSP_RACK_HEADROOM_HPP

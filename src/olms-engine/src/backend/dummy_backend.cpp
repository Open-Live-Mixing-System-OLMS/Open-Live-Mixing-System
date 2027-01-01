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

#include "backend/dummy_backend.hpp"
#include "graph/mixer_engine.hpp"
#include "rt/rt_utils.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace olms::backend {

DummyBackend::DummyBackend(uint32_t sample_rate, uint32_t block_size, uint64_t num_blocks) noexcept
    : sample_rate_(sample_rate), block_size_(block_size), num_blocks_(num_blocks) {}

bool DummyBackend::run(graph::MixerEngine& engine,
                       const std::atomic<bool>& stop_flag,
                       BackendStats& out_stats) noexcept {
    constexpr uint32_t kCh = graph::MixerEngine::kNumChannels;
    constexpr float kTwoPi = 6.28318530717958647692f;

    std::vector<std::vector<float>> inputs(kCh, std::vector<float>(block_size_, 0.0f));
    std::vector<const float*> in_ptrs(kCh, nullptr);
    std::vector<float> out_l(block_size_, 0.0f);
    std::vector<float> out_r(block_size_, 0.0f);
    for (uint32_t ch = 0; ch < kCh; ++ch) {
        in_ptrs[ch] = inputs[ch].data();
    }

    // Warm-up (populate caches & branch predictors)
    for (uint32_t b = 0; b < 64; ++b) {
        engine.process_block(in_ptrs.data(), out_l.data(), out_r.data(), block_size_);
    }

    std::vector<double> times_us;
    times_us.reserve(static_cast<size_t>(num_blocks_));

    double sum_us = 0.0;
    double min_us = 1e12;
    double max_us = 0.0;
    uint64_t done = 0;

    for (uint64_t b = 0; b < num_blocks_; ++b) {
        if (stop_flag.load(std::memory_order_relaxed)) {
            break;
        }
        // Feed non-trivial harmonic audio across all 48 channels to prevent zero-skipping shortcuts
        for (uint32_t ch = 0; ch < kCh; ++ch) {
            const float freq = 110.0f + static_cast<float>(ch) * 37.5f;
            const float inc = kTwoPi * freq / static_cast<float>(sample_rate_);
            const float base_ph = static_cast<float>(b * block_size_) * inc;
            for (uint32_t i = 0; i < block_size_; ++i) {
                inputs[ch][i] = 0.15f * std::sin(base_ph + static_cast<float>(i) * inc);
            }
        }

        const uint64_t t0 = rt::monotonic_ns();
        engine.process_block(in_ptrs.data(), out_l.data(), out_r.data(), block_size_);
        const uint64_t t1 = rt::monotonic_ns();

        const double dt_us = static_cast<double>(t1 - t0) / 1000.0;
        times_us.push_back(dt_us);
        sum_us += dt_us;
        if (dt_us < min_us) min_us = dt_us;
        if (dt_us > max_us) max_us = dt_us;
        ++done;
    }

    out_stats.blocks_processed = done;
    out_stats.xruns = 0;
    out_stats.min_us = (done > 0) ? min_us : 0.0;
    out_stats.avg_us = (done > 0) ? (sum_us / static_cast<double>(done)) : 0.0;
    out_stats.max_us = max_us;
    if (!times_us.empty()) {
        std::sort(times_us.begin(), times_us.end());
        const size_t p99_idx = (times_us.size() * 99) / 100;
        out_stats.p99_us = times_us[std::min(p99_idx, times_us.size() - 1)];
    }
    const double budget_us = static_cast<double>(block_size_) * 1000000.0 / static_cast<double>(sample_rate_);
    out_stats.jack_cpu_load_avg = (budget_us > 0.0) ? (100.0 * out_stats.avg_us / budget_us) : 0.0;
    out_stats.jack_cpu_load_max = (budget_us > 0.0) ? (100.0 * out_stats.max_us / budget_us) : 0.0;
    out_stats.rss_mb = rt::read_rss_mb();
    return true;
}

} // namespace olms::backend

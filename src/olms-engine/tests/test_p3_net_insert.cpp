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

// Unit + RTSan test for P3-01 NetInsertGuard (5 ms crossfade dry/standby fallback).

#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

#include "dsp/net_insert_guard.hpp"

#if defined(__has_feature)
#if __has_feature(realtime_sanitizer)
#define OLMS_NONBLOCKING [[clang::nonblocking]]
#else
#define OLMS_NONBLOCKING
#endif
#else
#define OLMS_NONBLOCKING
#endif

namespace {

void run_rt_block(olms::dsp::NetInsertGuard& g,
                                   const float* dl, const float* dr,
                                   const float* pl, const float* pr,
                                   const float* sl, const float* sr,
                                   float* ol, float* or_,
                                   uint32_t n) noexcept OLMS_NONBLOCKING {
    g.process(dl, dr, pl, pr, sl, sr, ol, or_, n);
}

int g_fails = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_fails;
    } else {
        std::fprintf(stdout, "PASS: %s\n", msg);
    }
}

} // namespace

int main() {
    constexpr uint32_t kSR = 48000;
    constexpr uint32_t kBS = 64;
    constexpr uint32_t kRamp = 240; // 5.0 ms @ 48 kHz
    constexpr uint32_t kStable = 16;

    float dry_l[kBS], dry_r[kBS];
    float pri_l[kBS], pri_r[kBS];
    float stb_l[kBS], stb_r[kBS];
    float out_l[kBS], out_r[kBS];

    for (uint32_t i = 0; i < kBS; ++i) {
        dry_l[i] = 0.25f;
        dry_r[i] = -0.25f;
        pri_l[i] = 1.0f;
        pri_r[i] = -1.0f;
        stb_l[i] = 0.6f;
        stb_r[i] = -0.6f;
    }

    olms::dsp::NetInsertGuard g;
    g.configure(kSR, 5, kStable);
    g.enabled.store(true, std::memory_order_relaxed);
    g.primary_connected.store(true, std::memory_order_relaxed);
    g.primary_healthy.store(true, std::memory_order_relaxed);

    // 1. Wait kStable blocks to transition from Dry -> PrimaryWet
    for (uint32_t b = 0; b < kStable; ++b) {
        run_rt_block(g, dry_l, dry_r, pri_l, pri_r, stb_l, stb_r, out_l, out_r, kBS);
    }
    check(g.active_route.load() == static_cast<uint8_t>(olms::dsp::NetInsertRoute::PrimaryWet),
          "entered PrimaryWet after stable blocks");

    // Finish 240-sample fade (4 blocks = 256 samples)
    for (uint32_t b = 0; b < 4; ++b) {
        run_rt_block(g, dry_l, dry_r, pri_l, pri_r, stb_l, stb_r, out_l, out_r, kBS);
    }
    float max_err = 0.0f;
    for (uint32_t i = 0; i < kBS; ++i) {
        max_err = std::fmax(max_err, std::fabs(out_l[i] - pri_l[i]));
        max_err = std::fmax(max_err, std::fabs(out_r[i] - pri_r[i]));
    }
    check(max_err < 1e-6f, "steady-state PrimaryWet bit-exact");

    // 2. Sudden primary loss (< 1 ms detect -> smooth 5.0 ms ramp to LocalDry)
    g.primary_healthy.store(false, std::memory_order_relaxed);
    std::vector<float> trace;
    for (uint32_t b = 0; b < 6; ++b) {
        run_rt_block(g, dry_l, dry_r, pri_l, pri_r, stb_l, stb_r, out_l, out_r, kBS);
        for (uint32_t i = 0; i < kBS; ++i) trace.push_back(out_l[i]);
    }
    check(g.active_route.load() == static_cast<uint8_t>(olms::dsp::NetInsertRoute::Dry),
          "switched to Dry on exact loss block");
    float max_step = 0.0f;
    for (size_t i = 1; i < trace.size(); ++i) {
        max_step = std::fmax(max_step, std::fabs(trace[i] - trace[i - 1]));
    }
    const float expected_step = std::fabs(1.0f - 0.25f) / static_cast<float>(kRamp);
    check(max_step <= expected_step * 1.15f, "5 ms crossfade step strictly bounded (zero click)");
    check(std::fabs(trace.back() - 0.25f) < 1e-6f, "settled exactly at Dry");
    check(g.fallback_events.load() == 1, "fallback event counter incremented");

    // 3. Rejoin hysteresis: 1-block blip MUST be ignored
    g.primary_healthy.store(true, std::memory_order_relaxed);
    run_rt_block(g, dry_l, dry_r, pri_l, pri_r, stb_l, stb_r, out_l, out_r, kBS);
    check(g.active_route.load() == static_cast<uint8_t>(olms::dsp::NetInsertRoute::Dry),
          "ignores 1-block transient blip");
    g.primary_healthy.store(false, std::memory_order_relaxed);
    run_rt_block(g, dry_l, dry_r, pri_l, pri_r, stb_l, stb_r, out_l, out_r, kBS);

    // Full stable rejoin back to PrimaryWet
    g.primary_healthy.store(true, std::memory_order_relaxed);
    for (uint32_t b = 0; b < kStable + 5; ++b) {
        run_rt_block(g, dry_l, dry_r, pri_l, pri_r, stb_l, stb_r, out_l, out_r, kBS);
    }
    check(g.active_route.load() == static_cast<uint8_t>(olms::dsp::NetInsertRoute::PrimaryWet),
          "rejoined PrimaryWet after hysteresis");
    check(std::fabs(out_l[kBS - 1] - 1.0f) < 1e-6f, "settled back at PrimaryWet");

    // 4. NaN injection on primary + healthy Standby -> immediate switchover to StandbyWet (finite!)
    g.standby_connected.store(true, std::memory_order_relaxed);
    g.standby_healthy.store(true, std::memory_order_relaxed);
    float nan_l[kBS], nan_r[kBS];
    for (uint32_t i = 0; i < kBS; ++i) {
        nan_l[i] = std::numeric_limits<float>::quiet_NaN();
        nan_r[i] = 0.0f;
    }
    bool all_finite = true;
    for (uint32_t b = 0; b < 5; ++b) {
        run_rt_block(g, dry_l, dry_r, nan_l, nan_r, stb_l, stb_r, out_l, out_r, kBS);
        for (uint32_t i = 0; i < kBS; ++i) {
            if (!std::isfinite(out_l[i]) || !std::isfinite(out_r[i])) all_finite = false;
        }
    }
    check(all_finite, "NaN on primary never leaks into output");
    check(g.active_route.load() == static_cast<uint8_t>(olms::dsp::NetInsertRoute::StandbyWet),
          "switched to StandbyWet on NaN primary");
    check(std::fabs(out_l[kBS - 1] - 0.6f) < 1e-6f, "settled cleanly at StandbyWet");

    // 5. nullptr primary with healthy standby absent -> Dry
    g.standby_healthy.store(false, std::memory_order_relaxed);
    for (uint32_t b = 0; b < 5; ++b) {
        run_rt_block(g, dry_l, dry_r, nullptr, nullptr, nullptr, nullptr, out_l, out_r, kBS);
    }
    check(g.active_route.load() == static_cast<uint8_t>(olms::dsp::NetInsertRoute::Dry),
          "nullptr primary/standby safely falls back to Dry");
    check(std::fabs(out_l[kBS - 1] - 0.25f) < 1e-6f, "settled at Dry on nullptr");

    if (g_fails == 0) {
        std::fprintf(stdout, "ALL test_p3_net_insert CHECKS PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_p3_net_insert FAILED (%d errors)\n", g_fails);
    return 1;
}

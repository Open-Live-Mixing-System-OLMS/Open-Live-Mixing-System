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

// Unit & RTSan verification for P3-01 Block 4C:
//  - MixerEngine::reconfigure_sample_rate() across 44.1 / 48 / 88.2 / 96 kHz
//  - Peak DSP Headroom calculation scaled to SR/buffer ceiling & thermal derating

#include <cmath>
#include <cstdint>
#include <cstdio>

#include "dsp/rack_headroom.hpp"
#include "dsp/rack_slot_io.hpp"
#include "graph/mixer_engine.hpp"

namespace {

int g_fails = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_fails;
    } else {
        std::printf("PASS: %s\n", msg);
    }
}

bool approx(double a, double b, double eps = 0.5) {
    return std::fabs(a - b) <= eps;
}

} // namespace

int main() {
    using namespace olms;

    // 1. Supported SR helper
    check(dsp::is_supported_rack_sr(44100), "44100 Hz supported");
    check(dsp::is_supported_rack_sr(48000), "48000 Hz supported");
    check(dsp::is_supported_rack_sr(88200), "88200 Hz supported");
    check(dsp::is_supported_rack_sr(96000), "96000 Hz supported");
    check(!dsp::is_supported_rack_sr(32000), "32000 Hz rejected");
    check(!dsp::is_supported_rack_sr(192000), "192000 Hz rejected");

    // 2. MixerEngine::reconfigure_sample_rate (44.1 / 48 / 88.2 / 96 kHz + SHOW lock)
    graph::EngineConfig cfg{};
    cfg.sample_rate = 48000;
    cfg.max_block = 64;
    graph::MixerEngine eng;
    check(eng.init(cfg), "MixerEngine init @ 48 kHz");
    eng.set_mode(control::EngineMode::CONFIG);

    check(eng.reconfigure_sample_rate(44100) == control::ErrorCode::Ok && eng.sample_rate() == 44100,
          "reconfigure 44100 Hz OK in CONFIG");
    check(eng.reconfigure_sample_rate(88200) == control::ErrorCode::Ok && eng.sample_rate() == 88200,
          "reconfigure 88200 Hz OK in CONFIG");
    check(eng.reconfigure_sample_rate(96000) == control::ErrorCode::Ok && eng.sample_rate() == 96000,
          "reconfigure 96000 Hz OK in CONFIG");
    check(eng.reconfigure_sample_rate(48000) == control::ErrorCode::Ok && eng.sample_rate() == 48000,
          "reconfigure 48000 Hz OK in CONFIG");
    check(eng.reconfigure_sample_rate(32000) == control::ErrorCode::InvalidArgument,
          "reconfigure 32000 Hz InvalidArgument");
    check(eng.reconfigure_sample_rate(192000) == control::ErrorCode::InvalidArgument,
          "reconfigure 192000 Hz InvalidArgument");

    eng.set_mode(control::EngineMode::SHOW);
    check(eng.reconfigure_sample_rate(96000) == control::ErrorCode::LockedInShowMode,
          "reconfigure locked in SHOW mode");

    // 3. Headroom budgets across 44.1 / 48 / 88.2 / 96 kHz @ 64 & 32 frames
    check(approx(dsp::block_budget_us(44100, 64), 1451.25), "44.1k/64 budget ~1451 us");
    check(approx(dsp::block_budget_us(48000, 64), 1333.33), "48k/64 budget ~1333 us");
    check(approx(dsp::block_budget_us(88200, 64), 725.62), "88.2k/64 budget ~726 us");
    check(approx(dsp::block_budget_us(96000, 64), 666.67), "96k/64 budget ~667 us");
    check(approx(dsp::block_budget_us(96000, 32), 333.33), "96k/32 budget ~333 us");

    const auto h48 = dsp::compute_headroom_metrics(48000, 64, 300.0, 350.0, 70.0, false);
    const auto h96 = dsp::compute_headroom_metrics(96000, 64, 300.0, 350.0, 70.0, false);
    check(approx(h48.peak_pct, 22.5, 0.2) && h48.zone[0] == 'G', "48k headroom GREEN @ 300 us");
    check(approx(h96.peak_pct, 45.0, 0.2) && h96.peak_pct > h48.peak_pct * 1.9,
          "96k doubles peak_pct vs 48k");
    check(h96.safe_headroom_pct < h48.safe_headroom_pct, "96k reduces safe headroom");

    // Thermal throttling derates effective ceiling by 20% and blocks GREEN zone
    const auto h_th = dsp::compute_headroom_metrics(48000, 64, 300.0, 350.0, 70.0, true);
    check(approx(h_th.effective_ceiling_pct, 50.0, 0.1), "thermal throttle derates 70% -> 50%");
    check(h_th.safe_headroom_pct < h48.safe_headroom_pct, "thermal throttle lowers safe headroom");
    check(h_th.zone[0] != 'G', "thermal throttle blocks GREEN zone");

    // Overload -> RED
    const auto h_red = dsp::compute_headroom_metrics(96000, 64, 500.0, 520.0, 70.0, false);
    check(h_red.zone[0] == 'R', "overload hits RED zone");

    // p99 helper
    uint64_t hist[100]{};
    for (size_t i = 0; i < 100; ++i) hist[i] = (i + 1) * 1000ULL;
    hist[99] = 500000ULL;
    check(approx(dsp::compute_p99_us_ns(hist, 100), 500.0, 0.1), "p99_us computes 99th percentile");


    // 4. ADR-016 SlotIoDsp trim, clamping, polarity inversion, ramp & Linked-Group PDC
    {
        dsp::SlotIoDsp io;
        io.prepare(48000);
        float l[256], r[256];
        for (int i = 0; i < 256; ++i) { l[i] = 0.5f; r[i] = -0.25f; }
        io.process_input(l, r, 256);
        io.process_output_and_pdc(l, r, 256);
        check(approx(l[255], 0.5, 1e-4) && approx(r[255], -0.25, 1e-4), "SlotIoDsp 0 dB unity transparent");

        io.set_in_trim_db(40.0f);
        io.set_out_trim_db(-40.0f);
        check(approx(io.in_trim_db(), 24.0, 1e-3) && approx(io.out_trim_db(), -24.0, 1e-3),
              "SlotIoDsp clamps trim to [-24, +24] dB");

        io.set_in_trim_db(6.0206f);
        io.set_out_trim_db(-6.0206f);
        io.prepare(48000);
        for (int i = 0; i < 256; ++i) { l[i] = 0.25f; r[i] = 0.25f; }
        io.process_input(l, r, 256);
        check(approx(l[0], 0.5, 0.01), "SlotIoDsp +6 dB input trim doubles amplitude");
        io.process_output_and_pdc(l, r, 256);
        check(approx(l[0], 0.25, 0.01), "SlotIoDsp -6 dB output trim restores unity");

        // Polarity flip smooth ramp (no instant discontinuity)
        io.set_in_trim_db(0.0f);
        io.set_out_trim_db(0.0f);
        io.prepare(48000);
        io.set_polarity_invert(true);
        for (int i = 0; i < 256; ++i) { l[i] = 1.0f; r[i] = 1.0f; }
        io.process_output_and_pdc(l, r, 256);
        check(l[0] > 0.9f && l[255] < -0.99f, "SlotIoDsp polarity flip ramps smoothly +1 -> -1");

        // Linked-Group PDC exact 128-sample delay alignment
        io.set_polarity_invert(false);
        io.prepare(48000);
        io.set_pdc_delay_samples(128);
        for (int i = 0; i < 256; ++i) { l[i] = (i == 10) ? 1.0f : 0.0f; r[i] = l[i]; }
        io.process_output_and_pdc(l, r, 256);
        check(approx(l[10], 0.0, 1e-6) && approx(l[138], 1.0, 1e-6) && approx(r[138], 1.0, 1e-6),
              "SlotIoDsp PDC aligns impulse by exact 128 samples");

        const uint32_t lats[4] = {128, 32, 0, 200};
        const uint8_t gids[4] = {1, 1, 0, 2};
        uint32_t delays[4]{};
        dsp::compute_linked_group_pdc(lats, gids, 4, delays);
        check(delays[0] == 0 && delays[1] == 96 && delays[2] == 0 && delays[3] == 0,
              "compute_linked_group_pdc computes exact group offsets");
    }

    std::printf("test_p3_plugin_rack: %s (%d failures)\n", g_fails == 0 ? "PASS" : "FAIL", g_fails);
    return g_fails == 0 ? 0 : 1;
}

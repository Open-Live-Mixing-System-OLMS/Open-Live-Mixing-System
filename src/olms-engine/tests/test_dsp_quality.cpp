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

#include "graph/mixer_engine.hpp"
#include "rt/rt_utils.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include <sndfile.h>
#include <lsp-plug.in/dsp/dsp.h>

int main(int argc, char** argv) {
    lsp::dsp::init();
    bool full_10min = true;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--short") == 0) {
            full_10min = false;
        }
    }

    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBlock = 64;

    // -----------------------------------------------------------------------
    // 1. Zero-latency impulse test on ChannelStrip
    // -----------------------------------------------------------------------
    olms::dsp::ChannelStrip strip;
    if (!strip.init(static_cast<double>(kSr))) {
        std::fprintf(stderr, "FAIL: ChannelStrip::init failed or non-zero latency\n");
        return 1;
    }
    if (strip.latency_samples() != 0) {
        std::fprintf(stderr, "FAIL: ChannelStrip latency=%zu != 0\n", strip.latency_samples());
        return 1;
    }
    float imp_in[kBlock]{};
    float imp_out[kBlock]{};
    imp_in[0] = 0.8f;
    strip.process(imp_in, imp_out, kBlock);
    uint32_t peak_idx = 0;
    float peak_val = 0.0f;
    for (uint32_t i = 0; i < kBlock; ++i) {
        const float a = std::fabs(imp_out[i]);
        if (a > peak_val) {
            peak_val = a;
            peak_idx = i;
        }
    }
    if (std::fabs(imp_out[0]) <= 1e-3f || peak_idx > 1 || peak_val <= 0.0f) {
        std::fprintf(stderr, "FAIL: default impulse out[0]=%f peak_idx=%u peak_val=%f\n",
                     imp_out[0], peak_idx, peak_val);
        return 1;
    }
    // Second check with gate wide open and band-7 LPF bypassed: exact peak_idx == 0
    olms::dsp::ChannelStrip strip_open;
    if (!strip_open.init(static_cast<double>(kSr))) {
        std::fprintf(stderr, "FAIL: strip_open init failed\n");
        return 1;
    }
    strip_open.set_gate(-120.0f, -126.0f, 0.0f, 0.1f, 0.0f, 10.0f);
    strip_open.set_hpf_lpf({80.0f, 2, false, 18000.0f, 1, false}, 0);
    strip_open.set_eq_band(7, {olms::dsp::SvfMode::Bypass, 1, 18000.0f, 0.0f, 0.707f, false}, 0);
    float open_out[kBlock]{};
    strip_open.process(imp_in, open_out, kBlock);
    strip_open.destroy();
    uint32_t open_peak_idx = 0;
    float open_peak_val = 0.0f;
    for (uint32_t i = 0; i < kBlock; ++i) {
        const float a = std::fabs(open_out[i]);
        if (a > open_peak_val) { open_peak_val = a; open_peak_idx = i; }
    }
    if (open_peak_idx != 0 || open_peak_val <= 0.5f) {
        std::fprintf(stderr, "FAIL: open-gate impulse peak_idx=%u peak_val=%f (expected peak_idx=0, >0.5)\n",
                     open_peak_idx, open_peak_val);
        return 1;
    }
    std::fprintf(stdout, "[PASS] Zero-latency impulse check: default out[0]=%.4f peak_idx=%u, open-gate peak_idx=%u peak=%.4f\n",
                 imp_out[0], peak_idx, open_peak_idx, open_peak_val);

    // -----------------------------------------------------------------------
    // 2. Anti-click first-derivative check across 256-sample SparseMatrix ramp
    // -----------------------------------------------------------------------
    olms::matrix::SparseMatrix mat;
    mat.init(1, {{0, 0, 0.0f}});
    mat.set_send_target(0, 1.0f, 256);

    float src_dc[kBlock];
    for (uint32_t i = 0; i < kBlock; ++i) src_dc[i] = 1.0f;
    float dst_buf[kBlock]{};
    const float* sp[1] = {src_dc};
    float* dp[1] = {dst_buf};

    float prev = 0.0f;
    float max_deriv = 0.0f;
    for (uint32_t b = 0; b < 6; ++b) {
        mat.pull_range(sp, dp, 0, 1, kBlock);
        for (uint32_t i = 0; i < kBlock; ++i) {
            const float d = std::fabs(dst_buf[i] - prev);
            if (d > max_deriv) max_deriv = d;
            prev = dst_buf[i];
        }
    }
    const float expected_step = 1.0f / 256.0f;
    if (max_deriv > expected_step * 1.5f || std::fabs(prev - 1.0f) > 1e-4f) {
        std::fprintf(stderr, "FAIL: anti-click max_deriv=%f (expected <= %f) final=%f\n",
                     max_deriv, expected_step * 1.5f, prev);
        return 1;
    }
    std::fprintf(stdout, "[PASS] Anti-click ramp check: max_deriv=%.6f final=%.5f\n", max_deriv, prev);

    // -----------------------------------------------------------------------
    // 3. Denormal / NaN / Inf stability soak (450,000 blocks = 10 min @ 48 kHz)
    // -----------------------------------------------------------------------
    olms::rt::enable_ftz_daz();
    olms::fx::StereoFxRack rack;
    if (!rack.init(static_cast<double>(kSr))) {
        std::fprintf(stderr, "FAIL: StereoFxRack::init failed\n");
        return 1;
    }

    const uint32_t soak_blocks = full_10min ? 450000u : 5000u;
    float fx_in_l[kBlock]{};
    float fx_in_r[kBlock]{};
    float fx_out_l[kBlock]{};
    float fx_out_r[kBlock]{};
    float strip_out[kBlock]{};

    double head_us = 0.0;
    double tail_us = 0.0;
    const uint32_t window = full_10min ? 2000u : 500u;
    uint64_t bad_samples = 0;

    for (uint32_t b = 0; b < soak_blocks; ++b) {
        if (b == 0) {
            fx_in_l[0] = 0.7f;
            fx_in_r[0] = -0.7f;
        } else if (b < 200) {
            for (uint32_t i = 0; i < kBlock; ++i) {
                fx_in_l[i] = 1e-30f; // subnormal stress
                fx_in_r[i] = -1e-30f;
            }
        } else if (b == soak_blocks / 2) {
            fx_in_l[0] = 0.5f;
            fx_in_r[0] = 0.5f;
        } else {
            std::memset(fx_in_l, 0, sizeof(fx_in_l));
            std::memset(fx_in_r, 0, sizeof(fx_in_r));
        }

        const bool measure = (b < window) || (b >= soak_blocks - window);
        const uint64_t t0 = measure ? olms::rt::monotonic_ns() : 0;

        strip.process(fx_in_l, strip_out, kBlock);
        for (uint32_t s = 0; s < olms::fx::StereoFxRack::kNumSlots; ++s) {
            rack.process_slot(s, fx_in_l, fx_in_r, fx_out_l, fx_out_r, kBlock);
            for (uint32_t i = 0; i < kBlock; ++i) {
                if (!std::isfinite(fx_out_l[i]) || !std::isfinite(fx_out_r[i])) {
                    ++bad_samples;
                }
            }
        }
        for (uint32_t i = 0; i < kBlock; ++i) {
            if (!std::isfinite(strip_out[i])) {
                ++bad_samples;
            }
        }

        if (measure) {
            const double us = static_cast<double>(olms::rt::monotonic_ns() - t0) / 1000.0;
            if (b < window) head_us += us;
            else tail_us += us;
        }
    }
    head_us /= static_cast<double>(window);
    tail_us /= static_cast<double>(window);

    if (bad_samples != 0) {
        std::fprintf(stderr, "FAIL: NaN/Inf detected: %llu samples\n",
                     static_cast<unsigned long long>(bad_samples));
        return 1;
    }
    if (tail_us > head_us * 2.5 + 10.0) {
        std::fprintf(stderr, "FAIL: denormal slowdown suspected head=%.2f us tail=%.2f us\n", head_us, tail_us);
        return 1;
    }
    std::fprintf(stdout, "[PASS] Denormal/NaN soak (%u blocks): 0 NaN/Inf, head=%.2f us, tail=%.2f us\n",
                 soak_blocks, head_us, tail_us);

    strip.destroy();

    // -----------------------------------------------------------------------
    // 4. RF64 48ch recording & libsndfile interop check
    // -----------------------------------------------------------------------
    const char* rf64_path = "/tmp/olms-test-48ch.rf64";
    olms::recorder::Rf64Recorder rec;
    if (!rec.init(kSr) || !rec.start(rf64_path, 0)) {
        std::fprintf(stderr, "FAIL: RF64 recorder start failed\n");
        return 1;
    }
    constexpr uint32_t kRecBlocks = 500;
    std::vector<std::vector<float>> ch_data(48, std::vector<float>(kBlock, 0.0f));
    const float* ch_ptrs[48]{};
    for (uint32_t c = 0; c < 48; ++c) {
        ch_ptrs[c] = ch_data[c].data();
        for (uint32_t i = 0; i < kBlock; ++i) {
            ch_data[c][i] = 0.01f * static_cast<float>(c + 1);
        }
    }
    for (uint32_t b = 0; b < kRecBlocks; ++b) {
        rec.try_push_block(ch_ptrs, kBlock);
    }
    rec.stop();

    if (rec.dropped_blocks() != 0) {
        std::fprintf(stderr, "FAIL: RF64 dropped_blocks=%llu\n",
                     static_cast<unsigned long long>(rec.dropped_blocks()));
        return 1;
    }

    SF_INFO info{};
    SNDFILE* sf = sf_open(rf64_path, SFM_READ, &info);
    if (!sf) {
        std::fprintf(stderr, "FAIL: libsndfile could not open %s: %s\n", rf64_path, sf_strerror(nullptr));
        return 1;
    }
    const sf_count_t expected_frames = static_cast<sf_count_t>(kRecBlocks) * kBlock;
    const bool rf64_ok = (info.channels == 48) && (info.samplerate == static_cast<int>(kSr)) &&
                         (info.frames == expected_frames);
    float verify_frame[48]{};
    const sf_count_t got = sf_readf_float(sf, verify_frame, 1);
    sf_close(sf);
    std::remove(rf64_path);

    if (!rf64_ok || got != 1 || std::fabs(verify_frame[0] - 0.01f) > 1e-5f ||
        std::fabs(verify_frame[47] - 0.48f) > 1e-5f) {
        std::fprintf(stderr, "FAIL: RF64 verify ch=%d sr=%d frames=%lld (exp %lld) s0=%.4f s47=%.4f\n",
                     info.channels, info.samplerate,
                     static_cast<long long>(info.frames), static_cast<long long>(expected_frames),
                     verify_frame[0], verify_frame[47]);
        return 1;
    }
    std::fprintf(stdout, "[PASS] RF64 libsndfile interop: 48ch %d Hz %lld frames, dropped=0\n",
                 info.samplerate, static_cast<long long>(info.frames));
    return 0;
}

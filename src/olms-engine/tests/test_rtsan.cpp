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
#include <vector>

namespace {

// Clang 20+ RealtimeSanitizer automatically enters/exits RT context on [[clang::nonblocking]]
// and intercepts any unsafe call (malloc/free/mutex/syscall/IO) inside the entire call graph,
// including third-party DSP static libraries (LSP, Freeverb3, Highway, Signalsmith, SPSC, SeqLock).
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wfunction-effects"
#endif
void run_one_rt_block(olms::graph::MixerEngine& engine,
                      const float* const* inputs,
                      float* out_l,
                      float* out_r,
                      uint32_t nframes) noexcept OLMS_NONBLOCKING {
    engine.process_block(inputs, out_l, out_r, nframes);
}
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

} // namespace

int main() {
    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBlock = 64;
    constexpr uint32_t kCh = olms::graph::MixerEngine::kNumChannels;
    constexpr uint32_t kBlocks = 1000;

    olms::graph::EngineConfig cfg;
    cfg.sample_rate = kSr;
    cfg.max_block = kBlock;
    cfg.dual_core = false; // single-thread so RTSan observes 100% of DSP inside realtime window

    olms::graph::MixerEngine engine;
    if (!engine.init(cfg)) {
        std::fprintf(stderr, "FAIL: MixerEngine::init failed\n");
        return 1;
    }

    // Start RF64 recorder so SPSC try_push_block is also audited under RTSan
    if (!engine.start_recording("/tmp/olms-rtsan-test.rf64")) {
        std::fprintf(stderr, "FAIL: start_recording failed\n");
        return 1;
    }

    std::vector<std::vector<float>> inputs(kCh, std::vector<float>(kBlock, 0.0f));
    std::vector<const float*> in_ptrs(kCh, nullptr);
    std::vector<float> out_l(kBlock, 0.0f);
    std::vector<float> out_r(kBlock, 0.0f);
    for (uint32_t ch = 0; ch < kCh; ++ch) {
        in_ptrs[ch] = inputs[ch].data();
        for (uint32_t i = 0; i < kBlock; ++i) {
            inputs[ch][i] = 0.1f * std::sin(0.05f * static_cast<float>(ch + 1) * static_cast<float>(i));
        }
    }

    // Arm several send ramps so ramping branch runs inside RTSan window
    for (size_t s = 0; s < 16 && s < engine.matrix_send_count(); ++s) {
        engine.matrix().set_send_target(s, 0.12f, 256);
    }

    for (uint32_t b = 0; b < kBlocks; ++b) {
        if (b == 500) {
            for (size_t s = 0; s < 8 && s < engine.matrix_send_count(); ++s) {
                engine.matrix().set_send_target(s, 0.02f, 128);
            }
        }
        run_one_rt_block(engine, in_ptrs.data(), out_l.data(), out_r.data(), kBlock);
    }

    engine.stop_recording();
    std::remove("/tmp/olms-rtsan-test.rf64");

    std::fprintf(stdout,
                 "[PASS] test_rtsan: %u blocks audited (48 strips + %zu logical sends / %zu entries + 8 FX + RF64 SPSC + SeqLock), dropped=%llu\n",
                 kBlocks,
                 engine.logical_send_count(),
                 engine.matrix_send_count(),
                 static_cast<unsigned long long>(engine.recorder_dropped_blocks()));
    return 0;
}

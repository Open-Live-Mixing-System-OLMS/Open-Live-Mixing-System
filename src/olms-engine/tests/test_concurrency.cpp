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

#include <atomic>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

int main() {
    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBlock = 64;
    constexpr uint32_t kCh = olms::graph::MixerEngine::kNumChannels;
    constexpr uint32_t kBlocks = 5000;

    olms::graph::EngineConfig cfg;
    cfg.sample_rate = kSr;
    cfg.max_block = kBlock;
    cfg.dual_core = true;
    cfg.worker_core = -1;     // portable unprivileged TSan/ASan test
    cfg.worker_fifo_prio = 0; // portable unprivileged TSan/ASan test
    cfg.io_core = -1;

    olms::graph::MixerEngine engine;
    if (!engine.init(cfg)) {
        std::fprintf(stderr, "FAIL: MixerEngine::init failed\n");
        return 1;
    }
    if (!engine.start_workers()) {
        std::fprintf(stderr, "FAIL: start_workers failed\n");
        return 1;
    }
    const char* rec_path = "/tmp/olms-concurrency-test.rf64";
    if (!engine.start_recording(rec_path)) {
        std::fprintf(stderr, "FAIL: start_recording failed\n");
        return 1;
    }

    // Concurrent SeqLock reader thread (simulates off-RT UI/control hub polling)
    std::atomic<bool> reader_stop{false};
    std::atomic<uint64_t> reads_ok{0};
    std::thread reader([&]() {
        olms::graph::MeterSnapshot snap{};
        while (!reader_stop.load(std::memory_order_acquire)) {
            if (engine.try_read_meters(snap)) {
                reads_ok.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });

    std::vector<std::vector<float>> inputs(kCh, std::vector<float>(kBlock, 0.0f));
    std::vector<const float*> in_ptrs(kCh, nullptr);
    std::vector<float> out_l(kBlock, 0.0f);
    std::vector<float> out_r(kBlock, 0.0f);
    for (uint32_t ch = 0; ch < kCh; ++ch) {
        in_ptrs[ch] = inputs[ch].data();
        for (uint32_t i = 0; i < kBlock; ++i) {
            inputs[ch][i] = 0.08f * std::sin(0.03f * static_cast<float>(ch + 1) * static_cast<float>(i));
        }
    }

    for (uint32_t b = 0; b < kBlocks; ++b) {
        engine.process_block(in_ptrs.data(), out_l.data(), out_r.data(), kBlock);
    }

    reader_stop.store(true, std::memory_order_release);
    reader.join();
    engine.stop_recording();
    engine.stop_workers();
    std::remove(rec_path);

    if (engine.recorder_dropped_blocks() != 0) {
        std::fprintf(stderr, "FAIL: dropped_blocks=%llu\n",
                     static_cast<unsigned long long>(engine.recorder_dropped_blocks()));
        return 1;
    }
    std::fprintf(stdout,
                 "[PASS] test_concurrency: %u blocks dual-core FutexWorker + RF64 + SeqLock (%llu reads, dropped=0)\n",
                 kBlocks, static_cast<unsigned long long>(reads_ok.load()));
    return 0;
}

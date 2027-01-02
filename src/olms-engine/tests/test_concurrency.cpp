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
#include <algorithm>
#include <cmath>
#include <unistd.h>
#include <cstdio>
#include <thread>
#include <vector>

int main() {
    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBlock = 64;
    constexpr uint32_t kCh = olms::graph::MixerEngine::kNumChannels;
    constexpr uint32_t kBlocks = 5000;

    // Create a short RF64 file for concurrent VSC player stress
    const char* vsc_path = "/tmp/olms-concurrency-vsc.rf64";
    {
        olms::recorder::Rf64Recorder seed;
        seed.init(kSr);
        seed.start(vsc_path, -1);
        std::vector<std::vector<float>> tmp(kCh, std::vector<float>(kBlock, 0.04f));
        const float* ptrs[kCh]{};
        for (uint32_t c = 0; c < kCh; ++c) ptrs[c] = tmp[c].data();
        for (int i = 0; i < 400; ++i) seed.try_push_block(ptrs, kBlock);
        seed.stop();
    }

    olms::graph::EngineConfig cfg;
    cfg.sample_rate = kSr;
    cfg.max_block = kBlock;
    cfg.dual_core = true;
    cfg.worker_core = -1;
    cfg.worker_fifo_prio = 0;
    cfg.io_core = -1;
    cfg.buses_active_default = true;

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
    if (!engine.open_vsc(vsc_path, true)) {
        std::fprintf(stderr, "FAIL: open_vsc failed\n");
        return 1;
    }
    engine.play_vsc();

    // Concurrent SeqLock reader thread
    std::atomic<bool> stop_threads{false};
    std::atomic<uint64_t> reads_ok{0};
    std::thread reader([&]() {
        olms::graph::MeterSnapshot snap{};
        while (!stop_threads.load(std::memory_order_acquire)) {
            if (engine.try_read_meters(snap)) {
                reads_ok.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });

    // Concurrent off-RT COMMIT_SCENE writer thread (single producer per SceneStaging contract)
    // Exercises StripOrder swaps on Core 2 (ch 0, 1) and Core 3 (ch 24), HPF sweeps, and PanLaw.
    std::atomic<uint64_t> commits_ok{0};
    std::thread ctrl_writer([&]() {
        uint32_t step = 0;
        while (!stop_threads.load(std::memory_order_acquire)) {
            auto& sc = engine.stage_scene();
            const bool toggle = (step & 1u) != 0;
            const auto order = static_cast<olms::control::StripOrder>(step % 6);
            const auto law = static_cast<olms::control::PanLaw>(step % 3);
            const float hpf_f = 30.0f + 27.0f * static_cast<float>(step % 11);

            sc.vca[0].gain = toggle ? 0.5f : 1.0f;
            sc.active_mute_groups = toggle ? 0x0001u : 0x0000u;
            sc.ch_stereo_link = toggle ? 0x00000001u : 0x00000000u;
            sc.ch[0].vca_mask = 0x0001u;
            sc.ch[2].mg_mask = 0x0001u;
            sc.ch[4].vsc_playback = toggle;
            sc.ch[0].order = order;
            sc.ch[1].order = order;
            sc.ch[24].order = order;
            sc.ch[0].hpf_lpf.hpf_freq = hpf_f;
            sc.ch[24].hpf_lpf.hpf_freq = hpf_f;
            sc.global_pan_law = law;
            sc.ramp_samples = 240;
            engine.commit_scene(true);
            commits_ok.fetch_add(1, std::memory_order_relaxed);
            ++step;
            ::usleep(500);
        }
    });

    std::vector<std::vector<float>> inputs(kCh, std::vector<float>(kBlock, 0.0f));
    std::vector<float> ma_l(kBlock, 0.02f), ma_r(kBlock, 0.02f);
    std::vector<float> mb_l(kBlock, 0.01f), mb_r(kBlock, 0.01f);
    std::vector<float> tb(kBlock, 0.03f);
    std::vector<float> master_l(kBlock, 0.0f), master_r(kBlock, 0.0f);
    std::vector<float> mon_l(kBlock, 0.0f), mon_r(kBlock, 0.0f);
    std::vector<std::vector<float>> aux_out(16, std::vector<float>(kBlock, 0.0f));
    std::vector<std::vector<float>> mtx_out(16, std::vector<float>(kBlock, 0.0f));

    olms::backend::ProcessBuffers bufs{};
    for (uint32_t ch = 0; ch < kCh; ++ch) {
        bufs.ch_in[ch] = inputs[ch].data();
        for (uint32_t i = 0; i < kBlock; ++i) {
            inputs[ch][i] = 0.08f * std::sin(0.03f * static_cast<float>(ch + 1) * static_cast<float>(i));
        }
    }
    bufs.media_a_in[0] = ma_l.data();
    bufs.media_a_in[1] = ma_r.data();
    bufs.media_b_in[0] = mb_l.data();
    bufs.media_b_in[1] = mb_r.data();
    bufs.talkback_in = tb.data();
    bufs.master_out[0] = master_l.data();
    bufs.master_out[1] = master_r.data();
    bufs.monitor_out[0] = mon_l.data();
    bufs.monitor_out[1] = mon_r.data();
    for (uint32_t a = 0; a < 16; ++a) bufs.aux_out[a] = aux_out[a].data();
    for (uint32_t m = 0; m < 16; ++m) bufs.matrix_out[m] = mtx_out[m].data();

    for (uint32_t b = 0; b < kBlocks; ++b) {
        engine.process_block(bufs, kBlock);
    }

    stop_threads.store(true, std::memory_order_release);
    ctrl_writer.join();
    reader.join();
    engine.close_vsc();
    engine.stop_recording();
    engine.stop_workers();
    std::remove(rec_path);
    std::remove(vsc_path);

    if (engine.recorder_dropped_blocks() != 0) {
        std::fprintf(stderr, "FAIL: dropped_blocks=%llu\n",
                     static_cast<unsigned long long>(engine.recorder_dropped_blocks()));
        return 1;
    }
    std::fprintf(stdout,
                 "[PASS] test_concurrency: %u blocks dual-core + StripOrder/HPF/PanLaw + RF64 rec/play + SeqLock (%llu reads) + COMMIT_SCENE (%llu commits), dropped=0\n",
                 kBlocks,
                 static_cast<unsigned long long>(reads_ok.load()),
                 static_cast<unsigned long long>(commits_ok.load()));
    return 0;
}

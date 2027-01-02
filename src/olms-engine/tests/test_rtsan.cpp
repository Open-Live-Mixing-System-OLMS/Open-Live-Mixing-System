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

namespace {

void mock_mono_gain(void*, float* buf, uint32_t nframes) noexcept {
    for (uint32_t i = 0; i < nframes; ++i) buf[i] *= 0.99f;
}

void mock_stereo_gain(void*, float* l, float* r, uint32_t nframes) noexcept {
    for (uint32_t i = 0; i < nframes; ++i) {
        l[i] *= 0.99f;
        r[i] *= 0.99f;
    }
}

void mock_sum_enc(void*, const float* in, float* out, uint32_t nframes) noexcept {
    for (uint32_t i = 0; i < nframes; ++i) out[i] = std::sin(in[i] * 0.5f);
}

void mock_sum_dec(void*, double* bus_acc, uint32_t nframes) noexcept {
    for (uint32_t i = 0; i < nframes; ++i) {
        double x = bus_acc[i];
        if (x > 0.999) x = 0.999;
        else if (x < -0.999) x = -0.999;
        bus_acc[i] = 2.0 * std::asin(x);
    }
}

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wfunction-effects"
#endif
void run_one_rt_block(olms::graph::MixerEngine& engine,
                      const olms::backend::ProcessBuffers& bufs,
                      uint32_t nframes) noexcept OLMS_NONBLOCKING {
    engine.process_block(bufs, nframes);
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

    // Seed a short RF64 file for VSC player auditing under RTSan
    const char* vsc_path = "/tmp/olms-rtsan-vsc.rf64";
    {
        olms::recorder::Rf64Recorder seed;
        seed.init(kSr);
        seed.start(vsc_path, 0);
        std::vector<std::vector<float>> tmp(kCh, std::vector<float>(kBlock, 0.05f));
        const float* ptrs[kCh]{};
        for (uint32_t c = 0; c < kCh; ++c) ptrs[c] = tmp[c].data();
        for (int i = 0; i < 120; ++i) seed.try_push_block(ptrs, kBlock);
        seed.stop();
    }

    olms::graph::EngineConfig cfg;
    cfg.sample_rate = kSr;
    cfg.max_block = kBlock;
    cfg.dual_core = false; // single-thread so RTSan observes 100% of DSP inside realtime window
    cfg.buses_active_default = true;

    olms::graph::MixerEngine engine;
    if (!engine.init(cfg)) {
        std::fprintf(stderr, "FAIL: MixerEngine::init failed\n");
        return 1;
    }

    // Attach mock zero-latency hooks on INS-CH-01..06, INS-SUM-01/02, INS-MAIN-01/02, INS-MST-01/02
    using ID = olms::dsp::InsertPointId;
    engine.attach_mono_insert(ID::CH_01, 0, mock_mono_gain, nullptr, 0);
    engine.attach_mono_insert(ID::CH_02, 0, mock_mono_gain, nullptr, 0);
    engine.attach_mono_insert(ID::CH_03, 0, mock_mono_gain, nullptr, 0);
    engine.attach_mono_insert(ID::CH_04, 0, mock_mono_gain, nullptr, 0);
    engine.attach_mono_insert(ID::CH_05, 0, mock_mono_gain, nullptr, 0);
    engine.attach_mono_insert(ID::CH_06, 0, mock_mono_gain, nullptr, 0);
    engine.attach_sum_enc(olms::matrix::layout::kSrcChPostBase + 0, mock_sum_enc, nullptr, 0);
    engine.attach_sum_dec(olms::matrix::layout::kDstMainL, mock_sum_dec, nullptr, 0);
    engine.attach_stereo_insert(ID::MAIN_01, 0, mock_stereo_gain, nullptr, 0);
    engine.attach_stereo_insert(ID::MAIN_02, 0, mock_stereo_gain, nullptr, 0);
    engine.attach_stereo_insert(ID::MST_01, 0, mock_stereo_gain, nullptr, 0);
    engine.attach_stereo_insert(ID::MST_02, 0, mock_stereo_gain, nullptr, 0);

    // Enable Media A/B EQ, stereo link, VCA, MG, TalkBack, and Solo so every RT branch executes
    {
        engine.media_a_strip().set_eq_bypass(false);
        engine.media_b_strip().set_eq_bypass(false);
        auto& sc = engine.stage_scene();
        sc.ch_stereo_link = 0x00000003u; // pairs 0-1 and 2-3
        sc.aux_stereo_link = 0x01u;
        sc.vca[0].gain = 0.7f;
        sc.ch[0].vca_mask = 0x01u;
        sc.ch[4].mg_mask = 0x01u;
        sc.talkback.mute = false;
        sc.talkback.fader_gain = 0.5f;
        sc.ch[5].solo_pfl = true;
        sc.ramp_samples = 240;
        engine.commit_scene(true);
    }

    const char* rec_path = "/tmp/olms-rtsan-test.rf64";
    if (!engine.start_recording(rec_path)) {
        std::fprintf(stderr, "FAIL: start_recording failed\n");
        return 1;
    }
    if (!engine.open_vsc(vsc_path, true)) {
        std::fprintf(stderr, "FAIL: open_vsc failed\n");
        return 1;
    }
    engine.play_vsc();
    engine.set_vsc_channel(0, true);

    std::vector<std::vector<float>> inputs(kCh, std::vector<float>(kBlock, 0.0f));
    std::vector<float> ma_l(kBlock, 0.05f), ma_r(kBlock, -0.05f);
    std::vector<float> mb_l(kBlock, 0.03f), mb_r(kBlock, 0.03f);
    std::vector<float> tb(kBlock, 0.08f);
    std::vector<float> master_l(kBlock, 0.0f), master_r(kBlock, 0.0f);
    std::vector<float> mon_l(kBlock, 0.0f), mon_r(kBlock, 0.0f);
    std::vector<std::vector<float>> aux_out(16, std::vector<float>(kBlock, 0.0f));
    std::vector<std::vector<float>> mtx_out(16, std::vector<float>(kBlock, 0.0f));

    olms::backend::ProcessBuffers bufs{};
    for (uint32_t ch = 0; ch < kCh; ++ch) {
        bufs.ch_in[ch] = inputs[ch].data();
        for (uint32_t i = 0; i < kBlock; ++i) {
            inputs[ch][i] = 0.1f * std::sin(0.05f * static_cast<float>(ch + 1) * static_cast<float>(i));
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
        // Cycle all 6 StripOrder permutations, sweep TPT SVF HPF 30->300 Hz, and switch PanLaw
        if (b > 0 && (b % 100) == 0) {
            auto& sc = engine.stage_scene();
            const uint8_t perm = static_cast<uint8_t>((b / 100) % 6);
            sc.ch[0].order = static_cast<olms::control::StripOrder>(perm);
            sc.ch[5].order = static_cast<olms::control::StripOrder>(perm);
            sc.ch[5].hpf_lpf.hpf_freq = 30.0f + 27.0f * static_cast<float>((b / 100) % 11);
            sc.global_pan_law = static_cast<olms::control::PanLaw>((b / 100) % 3);
            engine.commit_scene(false);
        }
        if (b == 300) {
            auto& sc = engine.stage_scene();
            sc.active_mute_groups = 0x0001u;
            sc.ch[5].solo_pfl = false;
            sc.ch[6].solo_afl = true;
            sc.vca[0].gain = 0.4f;
            engine.commit_scene(true);
        }
        if (b == 700) {
            engine.set_vsc_all(false);
            engine.request_graceful_mute();
        }
        run_one_rt_block(engine, bufs, kBlock);
    }

    engine.close_vsc();
    engine.stop_recording();
    std::remove(rec_path);
    std::remove(vsc_path);

    std::fprintf(stdout,
                 "[PASS] test_rtsan: %u blocks audited (Gate 2.5 graph + 6-perm orders + TPT SVF f64 sweep + PanLaw + f64 summing + mock INS-* hooks + VSC + RF64 + graceful mute), dropped=%llu\n",
                 kBlocks,
                 static_cast<unsigned long long>(engine.recorder_dropped_blocks()));
    return 0;
}

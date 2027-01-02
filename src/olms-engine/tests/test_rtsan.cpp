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

#include "control/shm_meter_bridge.hpp"
#include "graph/mixer_engine.hpp"
#include "plugins/clap_host.hpp"
#include "rt/rt_utils.hpp"
#include "sandbox/sandbox_host.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

std::string dirname_of(const char* path) {
    if (!path) return ".";
    std::string s(path);
    const size_t pos = s.find_last_of('/');
    if (pos == std::string::npos) return ".";
    return (pos == 0) ? "/" : s.substr(0, pos);
}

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

int main(int, char** argv) {
    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBlock = 64;
    constexpr uint32_t kCh = olms::graph::MixerEngine::kNumChannels;
    constexpr uint32_t kBlocks = 1000;

    const std::string bin_dir = dirname_of(argv[0]);
    const std::string gain_clap = bin_dir + "/olms_test_gain.clap";
    const std::string sandbox_bin = bin_dir + "/olms-plugin-sandbox";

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
    cfg.initial_mode = olms::control::EngineMode::CONFIG;

    olms::graph::MixerEngine engine;
    if (!engine.init(cfg)) {
        std::fprintf(stderr, "FAIL: MixerEngine::init failed\n");
        return 1;
    }

    // Gate 3: POSIX SHM SeqLock metering bridge active in RT path
    olms::control::ShmMeterBridge shm_meters;
    if (!shm_meters.open_writer("/olms-rtsan-meters", kSr)) {
        std::fprintf(stderr, "FAIL: ShmMeterBridge::open_writer failed\n");
        return 1;
    }
    engine.set_shm_meter_bridge(&shm_meters);

    // Gate 3: In-process zero-latency CLAP host
    olms::plugins::ClapHost clap_inproc;
    if (!clap_inproc.load(gain_clap, 0, kSr, kBlock, olms::plugins::ChannelWidth::Mono)) {
        std::fprintf(stderr, "FAIL: ClapHost::load(%s) failed\n", gain_clap.c_str());
        return 1;
    }
    clap_inproc.set_param(0, 0.9f);

    // Gate 3: Out-of-process sandbox (+1-block double-buffered mode, zero wait on RT)
    olms::sandbox::SandboxHost sandbox_1blk;
    {
        olms::sandbox::SandboxConfig scfg{};
        scfg.sandbox_bin = sandbox_bin;
        scfg.format = olms::plugins::PluginFormat::CLAP;
        scfg.path_or_uri = gain_clap;
        scfg.width = olms::plugins::ChannelWidth::Stereo;
        scfg.mode = olms::sandbox::SandboxMode::OneBlockDoubleBuf;
        scfg.sample_rate = kSr;
        scfg.max_block = kBlock;
        if (!sandbox_1blk.start(scfg)) {
            std::fprintf(stderr, "FAIL: SandboxHost(+1blk)::start failed\n");
            return 1;
        }
        sandbox_1blk.set_param(0, 0.85f);
    }

    // Attach Gate 2.5 + Gate 3 inserts
    using ID = olms::dsp::InsertPointId;
    engine.attach_mono_insert(ID::CH_01, 0, mock_mono_gain, nullptr, 0);
    engine.attach_mono_insert(ID::CH_02, 0, mock_mono_gain, nullptr, 0);
    engine.attach_mono_insert(ID::CH_03, 0, mock_mono_gain, nullptr, 0);
    engine.attach_mono_insert(ID::CH_04, 0, mock_mono_gain, nullptr, 0);
    engine.attach_mono_insert(ID::CH_05, 0, &olms::plugins::ClapHost::rt_mono_thunk, &clap_inproc, 0);
    engine.attach_mono_insert(ID::CH_06, 0, mock_mono_gain, nullptr, 0);
    engine.attach_sum_enc(olms::matrix::layout::kSrcChPostBase + 0, mock_sum_enc, nullptr, 0);
    engine.attach_sum_dec(olms::matrix::layout::kDstMainL, mock_sum_dec, nullptr, 0);
    engine.attach_stereo_insert(ID::GRP_01, 0, &olms::sandbox::SandboxHost::rt_stereo_thunk, &sandbox_1blk, kBlock);
    engine.attach_stereo_insert(ID::MAIN_01, 0, mock_stereo_gain, nullptr, 0);
    engine.attach_stereo_insert(ID::MAIN_02, 0, mock_stereo_gain, nullptr, 0);
    engine.attach_stereo_insert(ID::MST_01, 0, mock_stereo_gain, nullptr, 0);
    engine.attach_stereo_insert(ID::MST_02, 0, mock_stereo_gain, nullptr, 0);

    {
        engine.media_a_strip().set_eq_bypass(false);
        engine.media_b_strip().set_eq_bypass(false);
        auto& sc = engine.stage_scene();
        sc.ch_stereo_link = 0x00000003u;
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
        if (b > 0 && (b % 100) == 0) {
            auto& sc = engine.stage_scene();
            const uint8_t perm = static_cast<uint8_t>((b / 100) % 6);
            sc.ch[0].order = static_cast<olms::control::StripOrder>(perm);
            sc.ch[5].order = static_cast<olms::control::StripOrder>(perm);
            sc.ch[5].hpf_lpf.hpf_freq = 30.0f + 27.0f * static_cast<float>((b / 100) % 11);
            sc.global_pan_law = static_cast<olms::control::PanLaw>((b / 100) % 3);
            engine.commit_scene(false);
        }
        if (b == 150) {
            auto& sc = engine.stage_scene();
            sc.ch[0].gate_sc.filter_mode = olms::control::ScFilterMode::Bpf;
            sc.ch[0].gate_sc.freq_hz = 1200.0f;
            sc.ch[0].gate_sc.q = 2.0f;
            sc.ch[0].gate_sc.duck = true;
            sc.ch[0].gate_sc.listen = true;
            sc.ch[0].gate_sc.source = olms::control::kScSrcChBase + 29;
            sc.ch[0].gate_sc.tap = olms::control::ScTapMode::PreDsp;
            sc.ch[1].comp_sc.filter_mode = olms::control::ScFilterMode::Hpf;
            sc.ch[1].comp_sc.freq_hz = 250.0f;
            sc.ch[1].comp_sc.range_db = -9.0f;
            sc.ch[1].comp_sc.source = olms::control::kScSrcChBase + 2;
            sc.ch[1].comp_sc.tap = olms::control::ScTapMode::PostDsp;
            sc.global_bpm = 128.0f;
            sc.fx_tempo[3].tempo_sync = true;
            sc.fx_tempo[3].subdiv = olms::control::FxSubdivision::DottedEighth;
            engine.commit_scene(false);
        }
        if (b == 250) {
            auto& sc = engine.stage_scene();
            sc.ch[0].gate_sc.source = olms::control::kScSrcChBase + 30;
            sc.global_bpm = 152.0f;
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

    engine.detach_insert(ID::CH_05, 0);
    engine.detach_insert(ID::GRP_01, 0);
    sandbox_1blk.stop();
    clap_inproc.unload();
    engine.set_shm_meter_bridge(nullptr);
    shm_meters.close();
    engine.close_vsc();
    engine.stop_recording();
    std::remove(rec_path);
    std::remove(vsc_path);

    std::fprintf(stdout,
                 "[PASS] test_rtsan: %u blocks audited (Gate 2.5 + CLAP in-proc + Sandbox +1blk + SHM SeqLock + VSC + RF64), dropped=%llu\n",
                 kBlocks,
                 static_cast<unsigned long long>(engine.recorder_dropped_blocks()));
    return 0;
}

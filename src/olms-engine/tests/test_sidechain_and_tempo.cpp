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

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "control/console_state.hpp"
#include "dsp/channel_strip.hpp"
#include "fx/stereo_fx_rack.hpp"
#include "graph/mixer_engine.hpp"
#include <lsp-plug.in/dsp/dsp.h>

using namespace olms::control;
using namespace olms::dsp;
using namespace olms::fx;
using namespace olms::graph;

namespace {

constexpr uint32_t kSR = 48000;
constexpr uint32_t kBlock = 64;
constexpr float kTwoPi = 6.28318530717958647692f;

int g_fails = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_fails;
    } else {
        std::printf("PASS: %s\n", msg);
    }
}

float rms_of(const float* buf, uint32_t n) {
    double s = 0.0;
    for (uint32_t i = 0; i < n; ++i) s += static_cast<double>(buf[i]) * static_cast<double>(buf[i]);
    return static_cast<float>(std::sqrt(s / static_cast<double>(n)));
}

void gen_sine(float* buf, uint32_t n, float freq, float amp, double& phase) {
    const double inc = kTwoPi * static_cast<double>(freq) / static_cast<double>(kSR);
    for (uint32_t i = 0; i < n; ++i) {
        buf[i] = amp * static_cast<float>(std::sin(phase));
        phase += inc;
    }
}

// 1. Internal SC filter (HPF/LPF/BPF) selectivity + strictly 0-sample main audio latency
void test_internal_sc_filter_and_zero_latency() {
    ChannelStrip st;
    check(st.init(kSR), "init channel strip");
    st.set_hpf_lpf({80.0f, 1, false, 18000.0f, 1, false}, 0);
    st.set_gate(-20.0f, -24.0f, -36.0f, 0.5f, 10.0f, 20.0f);
    // Flat EQ for pure measurement
    for (uint32_t b = 0; b < 8; ++b) {
        st.set_eq_band(b, {SvfMode::Bypass, 1, 1000.0f, 0.0f, 1.0f, false}, 0);
    }
    GateSidechainConfig gsc{};
    gsc.filter_mode = ScFilterMode::Hpf;
    gsc.freq_hz = 1000.0f;
    gsc.q = 0.707f;
    st.set_gate_sidechain(gsc, 0);

    float in[kBlock]{}, pre[kBlock]{}, post[kBlock]{};
    double ph_lo = 0.0;
    for (int blk = 0; blk < 30; ++blk) {
        gen_sine(in, kBlock, 100.0f, 0.4f, ph_lo);
        st.process_pre_post(in, pre, post, kBlock);
    }
    const float low_rms = rms_of(post, kBlock);

    double ph_hi = 0.0;
    for (int blk = 0; blk < 30; ++blk) {
        gen_sine(in, kBlock, 4000.0f, 0.4f, ph_hi);
        st.process_pre_post(in, pre, post, kBlock);
    }
    const float high_rms = rms_of(post, kBlock);
    check(high_rms > low_rms * 5.0f, "HPF SC rejects 100 Hz and opens on 4 kHz");

    // BPF selectivity
    gsc.filter_mode = ScFilterMode::Bpf;
    gsc.freq_hz = 1000.0f;
    gsc.q = 3.0f;
    st.set_gate_sidechain(gsc, 0);
    for (int blk = 0; blk < 40; ++blk) {
        gen_sine(in, kBlock, 100.0f, 0.4f, ph_lo);
        st.process_pre_post(in, pre, post, kBlock);
    }
    const float bpf_off_rms = rms_of(post, kBlock);
    double ph_mid = 0.0;
    for (int blk = 0; blk < 30; ++blk) {
        gen_sine(in, kBlock, 1000.0f, 0.4f, ph_mid);
        st.process_pre_post(in, pre, post, kBlock);
    }
    const float bpf_on_rms = rms_of(post, kBlock);
    check(bpf_on_rms > bpf_off_rms * 5.0f, "BPF SC opens at center frequency and rejects out-of-band");

    // Zero-sample main audio latency check with active LPF SC filter
    gsc.filter_mode = ScFilterMode::Lpf;
    gsc.freq_hz = 4000.0f;
    st.set_gate(-80.0f, -86.0f, -24.0f, 0.5f, 10.0f, 20.0f);
    st.set_gate_sidechain(gsc, 0);
    std::memset(in, 0, sizeof(in));
    in[0] = 0.8f;
    st.process_pre_post(in, pre, post, kBlock);
    check(std::fabs(post[0]) > 0.3f && std::fabs(post[1]) < 0.01f,
          "Active SC filter keeps main audio latency strictly 0 samples");
    st.destroy();
}

// 2. Gate ducking + Compressor range_db cap
void test_ducking_and_comp_range() {
    ChannelStrip st;
    check(st.init(kSR), "init ducking/range strip");
    st.set_hpf_lpf({80.0f, 1, false, 18000.0f, 1, false}, 0);
    for (uint32_t b = 0; b < 8; ++b) {
        st.set_eq_band(b, {SvfMode::Bypass, 1, 1000.0f, 0.0f, 1.0f, false}, 0);
    }
    st.set_gate(-24.0f, -28.0f, -18.0f, 0.5f, 10.0f, 20.0f);
    st.set_comp(0.0f, 0.0f, 1.0f, 1.0f, 50.0f, 0.0f); // neutral comp

    GateSidechainConfig gsc{};
    gsc.duck = true;
    gsc.source = kScSrcChBase + 1;
    st.set_gate_sidechain(gsc, 0);

    float in[kBlock]{}, ext[kBlock]{}, pre[kBlock]{}, post[kBlock]{};
    double ph = 0.0, ph_ext = 0.0;
    ChannelStrip::SidechainInputs si{};
    si.gate_cur = ext;

    // Silent key -> ducking passes signal at unity (~1.0)
    for (int blk = 0; blk < 30; ++blk) {
        gen_sine(in, kBlock, 440.0f, 0.5f, ph);
        std::memset(ext, 0, sizeof(ext));
        st.process_pre_post(in, pre, post, kBlock, nullptr, nullptr, false, &si);
    }
    const float rms_unducked = rms_of(post, kBlock);

    // Loud key -> ducking attenuates close to -18 dB (~0.126x)
    for (int blk = 0; blk < 30; ++blk) {
        gen_sine(in, kBlock, 440.0f, 0.5f, ph);
        gen_sine(ext, kBlock, 1000.0f, 0.8f, ph_ext);
        st.process_pre_post(in, pre, post, kBlock, nullptr, nullptr, false, &si);
    }
    const float rms_ducked = rms_of(post, kBlock);
    const float duck_ratio = rms_ducked / rms_unducked;
    check(duck_ratio < 0.25f && duck_ratio > 0.08f, "Gate ducking attenuates ~18 dB on loud external key");

    // Disable gate, test Compressor range_db cap at -6 dB
    st.set_gate(-90.0f, -96.0f, 0.0f, 1.0f, 0.0f, 10.0f);
    gsc.duck = false;
    gsc.source = 0;
    st.set_gate_sidechain(gsc, 0);
    st.set_comp(-40.0f, 0.0f, 20.0f, 0.5f, 50.0f, 0.0f);

    CompSidechainConfig csc{};
    csc.range_db = -6.0f;
    st.set_comp_sidechain(csc, 0);
    for (int blk = 0; blk < 30; ++blk) {
        gen_sine(in, kBlock, 440.0f, 0.8f, ph);
        st.process_pre_post(in, pre, post, kBlock);
    }
    const float gr_capped = st.comp_gr();
    check(gr_capped >= 0.495f && gr_capped <= 0.55f, "Compressor range_db=-6 caps GR near 0.50 (-6 dB)");
    st.destroy();
}

// 3. Full MixerEngine: cross-core Pre-DSP, Post-DSP/Bus, anti-feedback, 5 ms xfade, Key Listen isolation, stereo link
void test_mixer_sidechain_routing_and_listen() {
    auto eng = std::make_unique<MixerEngine>();
    EngineConfig cfg{};
    cfg.sample_rate = kSR;
    cfg.max_block = kBlock;
    cfg.dual_core = true;
    cfg.worker_core = 3;
    cfg.worker_fifo_prio = 0; // non-RT unit test friendly
    cfg.buses_active_default = true;
    cfg.initial_mode = EngineMode::SHOW;
    check(eng->init(cfg), "init MixerEngine");

    auto& sc = eng->stage_scene();
    sc.ramp_samples = 240; // 5 ms
    for (uint32_t c = 0; c < 48; ++c) {
        sc.ch[c].hpf_lpf.hpf_enabled = false;
        sc.ch[c].dsp.gate.open_db = -90.0f;
        sc.ch[c].dsp.gate.close_db = -96.0f;
        sc.ch[c].dsp.gate.reduction_db = 0.0f;
        sc.ch[c].dsp.comp.thresh_db = 0.0f;
        sc.ch[c].dsp.comp.ratio = 1.0f;
    }
    // Ch 1 (idx 0) gated by external Pre-DSP Ch 30 (idx 29 -> cross-core Core 3 -> Core 2!)
    sc.ch[0].dsp.gate.open_db = -20.0f;
    sc.ch[0].dsp.gate.close_db = -24.0f;
    sc.ch[0].dsp.gate.reduction_db = -36.0f;
    sc.ch[0].dsp.gate.attack_ms = 0.5f;
    sc.ch[0].dsp.gate.release_ms = 10.0f;
    sc.ch[0].gate_sc.source = kScSrcChBase + 29;
    sc.ch[0].gate_sc.tap = ScTapMode::PreDsp;
    sc.ch[0].gate_sc.listen = true;

    // Mutual Post-DSP Key-In Ch 2 <-> Ch 3 (anti-feedback check)
    sc.ch[1].comp_sc.source = kScSrcChBase + 2;
    sc.ch[1].comp_sc.tap = ScTapMode::PostDsp;
    sc.ch[1].dsp.comp.thresh_db = -24.0f;
    sc.ch[1].dsp.comp.ratio = 6.0f;
    sc.ch[2].comp_sc.source = kScSrcChBase + 1;
    sc.ch[2].comp_sc.tap = ScTapMode::PostDsp;
    sc.ch[2].dsp.comp.thresh_db = -24.0f;
    sc.ch[2].dsp.comp.ratio = 6.0f;

    // Ch 4 (idx 3) keyed by Media A Post-DSP
    sc.ch[3].gate_sc.source = kScSrcMediaA;
    sc.ch[3].gate_sc.tap = ScTapMode::PostDsp;

    // Mute Ch 30 fader so Ch 30 never leaks into Main Mix — only into Ch 1 Key-In & Key Listen!
    sc.ch[29].mute = true;
    eng->commit_scene(false);

    float ch_in[48][kBlock]{};
    float media_a[2][kBlock]{};
    float mst_l[kBlock]{}, mst_r[kBlock]{}, mon_l[kBlock]{}, mon_r[kBlock]{}, mon_b_l[kBlock]{}, mon_b_r[kBlock]{};
    float aux_out[16][kBlock]{};
    olms::backend::ProcessBuffers bufs{};
    for (uint32_t c = 0; c < 48; ++c) bufs.ch_in[c] = ch_in[c];
    bufs.media_a_in[0] = media_a[0];
    bufs.media_a_in[1] = media_a[1];
    bufs.master_out[0] = mst_l;
    bufs.master_out[1] = mst_r;
    bufs.monitor_out[0] = mon_l;
    bufs.monitor_out[1] = mon_r;
    bufs.monitor_b_out[0] = mon_b_l;
    bufs.monitor_b_out[1] = mon_b_r;
    for (uint32_t a = 0; a < 16; ++a) bufs.aux_out[a] = aux_out[a];

    // First run with ALL channel faders muted and settle mute ramp (zero reverb tail)
    {
        auto& s0 = eng->stage_scene();
        for (uint32_t c = 0; c < 48; ++c) s0.ch[c].mute = true;
        s0.media_a.mute = true;
        eng->commit_scene(false);
    }
    for (int blk = 0; blk < 10; ++blk) eng->process_block(bufs, kBlock);
    double ph1 = 0.0, ph30 = 0.0, ph_ma = 0.0;
    for (int blk = 0; blk < 30; ++blk) {
        gen_sine(ch_in[29], kBlock, 1200.0f, 0.6f, ph30);
        eng->process_block(bufs, kBlock);
    }
    check(rms_of(mon_l, kBlock) > 0.1f, "Key Listen signal appears on Monitor A bus");
    check(rms_of(mst_l, kBlock) < 1e-6f && rms_of(mst_r, kBlock) < 1e-6f,
          "Key Listen strictly isolated from Master output (zero leak)");
    check(rms_of(aux_out[0], kBlock) < 1e-6f,
          "Key Listen strictly isolated from Aux output (zero leak)");
    check(rms_of(mon_l, kBlock) > 0.1f,
          "Key Listen remains audible on Monitor A when channel muted");

    // Unmute Ch 2/3 & Media A to exercise mutual Post-DSP Key-In (anti-feedback)
    {
        auto& s1 = eng->stage_scene();
        s1.ch[1].mute = false;
        s1.ch[2].mute = false;
        s1.media_a.mute = false;
        eng->commit_scene(false);
    }
    for (int blk = 0; blk < 20; ++blk) {
        gen_sine(ch_in[29], kBlock, 1200.0f, 0.6f, ph30);
        gen_sine(ch_in[1], kBlock, 300.0f, 0.5f, ph_ma);
        gen_sine(ch_in[2], kBlock, 600.0f, 0.5f, ph_ma);
        gen_sine(media_a[0], kBlock, 500.0f, 0.4f, ph_ma);
        gen_sine(media_a[1], kBlock, 500.0f, 0.4f, ph_ma);
        eng->process_block(bufs, kBlock);
    }
    // Mutual Post-DSP Key-In stayed finite and bounded
    check(std::isfinite(eng->strip(1).comp_gr()) && std::isfinite(eng->strip(2).comp_gr()),
          "Mutual Post-DSP Key-In stays finite (zero feedback loop)");

    // Live SHOW mode Key-In source switch (Ch 30 -> Ch 31) stays click-free (5 ms xfade)
    {
        auto& s2 = eng->stage_scene();
        s2.ch[0].gate_sc.source = kScSrcChBase + 30;
        s2.ch[0].gate_sc.listen = true;
        eng->commit_scene(false);
    }
    float prev_s = mon_l[kBlock - 1];
    float max_delta = 0.0f;
    for (int blk = 0; blk < 10; ++blk) {
        gen_sine(ch_in[29], kBlock, 1000.0f, 0.5f, ph30);
        gen_sine(ch_in[30], kBlock, 1000.0f, 0.0f, ph1);
        eng->process_block(bufs, kBlock);
        for (uint32_t i = 0; i < kBlock; ++i) {
            const float d = std::fabs(mon_l[i] - prev_s);
            if (d > max_delta) max_delta = d;
            prev_s = mon_l[i];
        }
    }
    check(max_delta < 0.15f, "SHOW mode Key-In source switch crossfades smoothly (no click)");

    // DualEngineer Monitor B Key Listen isolation
    {
        auto& s3 = eng->stage_scene();
        s3.console_mode = ConsoleMode::DualEngineer;
        s3.monitor_b_active = true;
        s3.ch[4].mon_split_enabled = true;
        s3.ch[4].mon.gate_sc.source = kScSrcChBase + 29;
        s3.ch[4].mon.gate_sc.listen = true;
        s3.ch[0].gate_sc.listen = false;
        eng->commit_scene(false);
    }
    for (int blk = 0; blk < 20; ++blk) {
        gen_sine(ch_in[29], kBlock, 1200.0f, 0.6f, ph30);
        eng->process_block(bufs, kBlock);
    }
    check(rms_of(mon_b_l, kBlock) > 0.05f, "MON split Key Listen routes to Monitor B in DualEngineer mode");
}

// 4. StereoFxRack tempo-synced delay (40..200 BPM, all 5 subdivisions) + click-free jump
void test_delay_tempo_sync_and_crossfade() {
    StereoFxRack rack;
    check(rack.init(kSR), "init StereoFxRack");

    auto expected_ms = [](float bpm, FxSubdivision sd) -> float {
        return (60000.0f / bpm) * fx_subdiv_multiplier(sd);
    };

    const FxSubdivision sds[5] = {
        FxSubdivision::Quarter,
        FxSubdivision::DottedEighth,
        FxSubdivision::Eighth,
        FxSubdivision::Sixteenth,
        FxSubdivision::QuarterTriplet,
    };
    const float bpms[3] = {40.0f, 120.0f, 200.0f};
    bool all_ok = true;
    for (float bpm : bpms) {
        for (auto sd : sds) {
            const float target = expected_ms(bpm, sd);
            rack.set_delay_params(target, target, 0.35f, true);
            if (std::fabs(rack.delay_ms_l() - target) > 0.1f) all_ok = false;
        }
    }
    check(all_ok, "Delay supports 40..200 BPM across all 5 subdivisions (up to 1500 ms)");

    // Feed audio at 90 BPM quarter (666.7 ms), then jump live to 150 BPM quarter (400 ms)
    rack.set_delay_params(666.667f, 666.667f, 0.5f, true);
    float in_l[kBlock]{}, in_r[kBlock]{}, out_l[kBlock]{}, out_r[kBlock]{};
    double ph = 0.0;
    for (int blk = 0; blk < 600; ++blk) {
        gen_sine(in_l, kBlock, 440.0f, 0.5f, ph);
        std::memcpy(in_r, in_l, sizeof(in_l));
        rack.process_slot(3, in_l, in_r, out_l, out_r, kBlock);
    }
    rack.set_delay_params(400.0f, 400.0f, 0.5f, false);
    float prev = out_l[kBlock - 1];
    float max_step = 0.0f;
    for (int blk = 0; blk < 40; ++blk) {
        gen_sine(in_l, kBlock, 440.0f, 0.5f, ph);
        std::memcpy(in_r, in_l, sizeof(in_l));
        rack.process_slot(3, in_l, in_r, out_l, out_r, kBlock);
        for (uint32_t i = 0; i < kBlock; ++i) {
            const float d = std::fabs(out_l[i] - prev);
            if (d > max_step) max_step = d;
            prev = out_l[i];
        }
    }
    check(max_step < 0.25f && std::isfinite(max_step),
          "Live Delay BPM jump (90->150 BPM) crossfades without hard click");
}

} // namespace

int main() {
    lsp::dsp::init();
    test_internal_sc_filter_and_zero_latency();
    test_ducking_and_comp_range();
    test_mixer_sidechain_routing_and_listen();
    test_delay_tempo_sync_and_crossfade();
    if (g_fails > 0) {
        std::fprintf(stderr, "TOTAL FAILURES: %d\n", g_fails);
        return 1;
    }
    std::printf("ALL BLOCK 3 ENGINE TESTS PASSED\n");
    return 0;
}

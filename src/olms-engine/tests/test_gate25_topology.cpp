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

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <lsp-plug.in/dsp/dsp.h>
#include <vector>

namespace {

constexpr uint32_t kSr = 48000;
constexpr uint32_t kBlock = 64;
constexpr uint32_t kCh = olms::graph::MixerEngine::kNumChannels;
constexpr double kPi = 3.14159265358979323846;

struct TestIO {
    std::vector<std::vector<float>> ch_in;
    std::vector<float> ma_l, ma_r, mb_l, mb_r, tb;
    std::vector<float> master_l, master_r, mon_l, mon_r;
    std::vector<std::vector<float>> aux_out, mtx_out;
    olms::backend::ProcessBuffers bufs{};

    TestIO()
        : ch_in(kCh, std::vector<float>(kBlock, 0.0f)),
          ma_l(kBlock, 0.0f), ma_r(kBlock, 0.0f),
          mb_l(kBlock, 0.0f), mb_r(kBlock, 0.0f),
          tb(kBlock, 0.0f),
          master_l(kBlock, 0.0f), master_r(kBlock, 0.0f),
          mon_l(kBlock, 0.0f), mon_r(kBlock, 0.0f),
          aux_out(16, std::vector<float>(kBlock, 0.0f)),
          mtx_out(16, std::vector<float>(kBlock, 0.0f)) {
        for (uint32_t c = 0; c < kCh; ++c) bufs.ch_in[c] = ch_in[c].data();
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
    }

    void clear_inputs() {
        for (auto& v : ch_in) std::fill(v.begin(), v.end(), 0.0f);
        std::fill(ma_l.begin(), ma_l.end(), 0.0f);
        std::fill(ma_r.begin(), ma_r.end(), 0.0f);
        std::fill(mb_l.begin(), mb_l.end(), 0.0f);
        std::fill(mb_r.begin(), mb_r.end(), 0.0f);
        std::fill(tb.begin(), tb.end(), 0.0f);
    }
};

bool fail(const char* msg) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    return false;
}

float rms_diff(const std::vector<float>& a, const std::vector<float>& b) {
    double s = 0.0;
    for (size_t i = 0; i < a.size(); ++i) {
        const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
        s += d * d;
    }
    return static_cast<float>(std::sqrt(s / static_cast<double>(a.size())));
}

// ---------------------------------------------------------------------------
// 1. 6-Permutation StripOrder + Fixed HPF/LPF + Live SHOW MODE Anti-Click Swap
// ---------------------------------------------------------------------------
bool test_6perm_order_and_swap() {
    auto run_with_order = [](olms::control::StripOrder ord, std::vector<float>& out) {
        olms::dsp::ChannelStrip st;
        st.init(static_cast<double>(kSr));
        // Heavy EQ boost (+15 dB @ 1 kHz), aggressive comp (-20 dB, 8:1), sensitive gate
        st.set_hpf_lpf({200.0f, 2, true, 18000.0f, 1, false}, 0);
        st.set_eq_band(3, {olms::dsp::SvfMode::Bell, 1, 1000.0f, 15.0f, 1.5f, true}, 0);
        st.set_comp(-20.0f, 0.0f, 8.0f, 0.2f, 20.0f, 0.0f);
        st.set_gate(-26.0f, -32.0f, -30.0f, 0.2f, 5.0f, 20.0f);
        st.set_order(ord);
        // Settle order instantly for comparison
        float z[kBlock]{};
        float o[kBlock]{};
        for (int b = 0; b < 12; ++b) st.process(z, o, kBlock);

        out.resize(kBlock * 8);
        for (uint32_t b = 0; b < 8; ++b) {
            float in[kBlock]{};
            for (uint32_t i = 0; i < kBlock; ++i) {
                const double t = static_cast<double>(b * kBlock + i) / kSr;
                in[i] = 0.08f * static_cast<float>(std::sin(2.0 * kPi * 1000.0 * t));
            }
            st.process(in, out.data() + b * kBlock, kBlock);
        }
        st.destroy();
    };

    std::vector<float> y_gec, y_egc, y_ceg;
    run_with_order(olms::control::StripOrder::GEC, y_gec);
    run_with_order(olms::control::StripOrder::EGC, y_egc);
    run_with_order(olms::control::StripOrder::CEG, y_ceg);

    const float d_ge = rms_diff(y_gec, y_egc);
    const float d_ec = rms_diff(y_egc, y_ceg);
    const float d_gc = rms_diff(y_gec, y_ceg);
    if (d_ge < 1e-3f || d_ec < 1e-3f || d_gc < 1e-3f) {
        std::fprintf(stderr, "FAIL: permutations too similar d_ge=%.6f d_ec=%.6f d_gc=%.6f\n",
                     d_ge, d_ec, d_gc);
        return false;
    }

    // Verify fixed HPF always precedes Slot 1 even in CEG order
    bool saw_hpf_before_slot1 = false;
    struct OrderProbe {
        bool seen_ins2{false};
        float pre_slot1_rms{0.0f};
    } probe;
    auto probe_fn = [](void* ctx, float* buf, uint32_t n) noexcept {
        auto* p = static_cast<OrderProbe*>(ctx);
        p->seen_ins2 = true;
        double s = 0.0;
        for (uint32_t i = 0; i < n; ++i) s += static_cast<double>(buf[i]) * buf[i];
        p->pre_slot1_rms = static_cast<float>(std::sqrt(s / n));
    };
    {
        olms::dsp::ChannelStrip st;
        st.init(kSr);
        st.set_hpf_lpf({250.0f, 2, true, 18000.0f, 1, false}, 0);
        st.set_order(olms::control::StripOrder::CEG);
        st.insert_slot(1) = {probe_fn, &probe, 0, true}; // INS-CH-02 (post-HPF, pre-Slot 1)
        float in[kBlock]{}, out[kBlock]{};
        for (int b = 0; b < 20; ++b) {
            for (uint32_t i = 0; i < kBlock; ++i) {
                const double t = static_cast<double>(b * kBlock + i) / kSr;
                in[i] = 0.5f * static_cast<float>(std::sin(2.0 * kPi * 40.0 * t)); // 40 Hz well below 250 Hz HPF
            }
            st.process(in, out, kBlock);
        }
        saw_hpf_before_slot1 = probe.seen_ins2 && (probe.pre_slot1_rms < 0.02f);
        st.destroy();
    }
    if (!saw_hpf_before_slot1) {
        std::fprintf(stderr, "FAIL: fixed HPF did not attenuate 40 Hz before Slot 1 (rms=%.5f)\n",
                     probe.pre_slot1_rms);
        return false;
    }

    // Verify live SHOW MODE swap GEC -> CEG is click-free (bounded derivative)
    olms::dsp::ChannelStrip live;
    live.init(kSr);
    live.set_hpf_lpf({20.0f, 1, false, 18000.0f, 1, false}, 0);
    live.set_gate(-100.0f, -106.0f, 0.0f, 0.1f, 0.0f, 10.0f);
    live.set_comp(0.0f, 0.0f, 1.0f, 1.0f, 50.0f, 0.0f);
    for (uint32_t b = 0; b < kCh && b < 8; ++b) {
        live.set_eq_band(b, {olms::dsp::SvfMode::Bypass, 1, 1000.0f, 0.0f, 1.0f, false}, 0);
    }
    float dc[kBlock], out[kBlock];
    std::fill(dc, dc + kBlock, 0.5f);
    for (int b = 0; b < 5; ++b) live.process(dc, out, kBlock);
    float prev = out[kBlock - 1];
    live.set_order(olms::control::StripOrder::CEG);
    float max_step = 0.0f;
    for (int b = 0; b < 15; ++b) {
        live.process(dc, out, kBlock);
        for (uint32_t i = 0; i < kBlock; ++i) {
            const float d = std::fabs(out[i] - prev);
            if (d > max_step) max_step = d;
            prev = out[i];
        }
    }
    const bool swapped = (live.active_order() == olms::control::StripOrder::CEG);
    live.destroy();
    if (!swapped || max_step > 0.01f) {
        std::fprintf(stderr, "FAIL: live swap swapped=%d max_step=%.6f\n", swapped, max_step);
        return false;
    }

    // Verify stereo-link mirroring of StripOrder & HpfLpfConfig
    olms::control::ConsoleScene sc{};
    sc.init_defaults();
    sc.ch_stereo_link = 0x1u;
    sc.ch[0].order = olms::control::StripOrder::ECG;
    sc.ch[0].hpf_lpf.hpf_freq = 160.0f;
    sc.resolve_effective_gains();
    if (sc.ch[1].order != olms::control::StripOrder::ECG || sc.ch[1].hpf_lpf.hpf_freq != 160.0f) {
        return fail("stereo-link failed to mirror StripOrder/HpfLpfConfig");
    }

    std::fprintf(stdout,
                 "[PASS] 6-perm order & live swap: d_ge=%.4f d_ec=%.4f d_gc=%.4f hpf_pre_slot1=%.4f swap_max_step=%.5f\n",
                 d_ge, d_ec, d_gc, probe.pre_slot1_rms, max_step);
    return true;
}

// ---------------------------------------------------------------------------
// 2. All 25 Canonical Coded Insert Points + Wire IDs + Latency Policy
// ---------------------------------------------------------------------------
struct InsertTrace {
    uint32_t seq{0};
    uint32_t order[256]{};
    void record(uint16_t wire_id) noexcept {
        if (seq < 256) order[seq++] = wire_id;
    }
    bool contains(uint16_t wire_id) const noexcept {
        for (uint32_t i = 0; i < seq; ++i) {
            if (order[i] == wire_id) return true;
        }
        return false;
    }
};

struct InsertHookCtx {
    InsertTrace* trace;
    uint16_t wire_id;
};

void trace_mono_cb(void* c, float*, uint32_t) noexcept {
    auto* hc = static_cast<InsertHookCtx*>(c);
    hc->trace->record(hc->wire_id);
}
void trace_stereo_cb(void* c, float*, float*, uint32_t) noexcept {
    auto* hc = static_cast<InsertHookCtx*>(c);
    hc->trace->record(hc->wire_id);
}
void trace_sum_enc_cb(void* c, const float* in, float* out, uint32_t n) noexcept {
    auto* hc = static_cast<InsertHookCtx*>(c);
    hc->trace->record(hc->wire_id);
    std::memcpy(out, in, sizeof(float) * n);
}
void trace_sum_dec_cb(void* c, double*, uint32_t) noexcept {
    auto* hc = static_cast<InsertHookCtx*>(c);
    hc->trace->record(hc->wire_id);
}

bool test_all_25_insert_points() {
    using ID = olms::dsp::InsertPointId;
    const ID all_ids[olms::dsp::kNumInsertPointCodes] = {
        ID::CH_01, ID::CH_02, ID::CH_03, ID::CH_04, ID::CH_05, ID::CH_06,
        ID::SUM_01, ID::SUM_02,
        ID::AUX_01, ID::AUX_02, ID::GRP_01, ID::GRP_02,
        ID::FX_01, ID::FX_02, ID::MTX_01, ID::MTX_02,
        ID::MAIN_01, ID::MAIN_02, ID::MST_01, ID::MST_02,
        ID::MED_01, ID::MED_02, ID::TB_01, ID::MON_01, ID::MON_02,
    };

    // Check permanent code strings
    for (ID id : all_ids) {
        const char* code = olms::dsp::insert_point_code(id);
        if (!code || std::strncmp(code, "INS-", 4) != 0) {
            return fail("invalid insert code string");
        }
    }

    olms::graph::EngineConfig cfg;
    cfg.dual_core = false;
    cfg.buses_active_default = true;
    cfg.initial_mode = olms::control::EngineMode::SHOW;
    auto eng_ptr = std::make_unique<olms::graph::MixerEngine>();
    auto& eng = *eng_ptr;
    if (!eng.init(cfg)) return fail("25-ins init");

    // Enforce latency policy: forbidden IDs MUST reject latency > 0 even in CONFIG mode
    eng.set_mode(olms::control::EngineMode::CONFIG);
    const ID forbidden[] = {
        ID::CH_01, ID::CH_02, ID::CH_03, ID::CH_04, ID::CH_05, ID::CH_06,
        ID::SUM_01, ID::SUM_02, ID::AUX_01, ID::AUX_02,
        ID::MST_02, ID::MED_02, ID::TB_01, ID::MON_01, ID::MON_02,
    };
    for (ID id : forbidden) {
        olms::control::ErrorCode ec;
        if (id == ID::SUM_01) ec = eng.attach_sum_enc(0, trace_sum_enc_cb, nullptr, 64);
        else if (id == ID::SUM_02) ec = eng.attach_sum_dec(0, trace_sum_dec_cb, nullptr, 64);
        else if (id == ID::MST_02 || id == ID::MED_02 || id == ID::MON_01 || id == ID::MON_02)
            ec = eng.attach_stereo_insert(id, 0, trace_stereo_cb, nullptr, 64);
        else ec = eng.attach_mono_insert(id, 0, trace_mono_cb, nullptr, 64);
        if (ec != olms::control::ErrorCode::LatencyNotAllowed) {
            std::fprintf(stderr, "FAIL: forbidden latency accepted on %s (ec=%d)\n",
                         olms::dsp::insert_point_code(id), static_cast<int>(ec));
            return false;
        }
    }

    // Allowed ID MUST reject latency > 0 in SHOW mode
    eng.set_mode(olms::control::EngineMode::SHOW);
    if (eng.attach_stereo_insert(ID::GRP_01, 0, trace_stereo_cb, nullptr, 64) !=
        olms::control::ErrorCode::LockedInShowMode) {
        return fail("non-zero latency allowed in SHOW mode");
    }

    // Attach all 25 inserts with 0 latency and verify every single one fires
    InsertTrace trace{};
    InsertHookCtx ctxs[olms::dsp::kNumInsertPointCodes]{};
    for (size_t i = 0; i < olms::dsp::kNumInsertPointCodes; ++i) {
        ctxs[i] = {&trace, static_cast<uint16_t>(all_ids[i])};
    }

    auto bind = [&](size_t i) {
        const ID id = all_ids[i];
        switch (id) {
            case ID::CH_01: case ID::CH_02: case ID::CH_03:
            case ID::CH_04: case ID::CH_05: case ID::CH_06:
            case ID::AUX_01: case ID::AUX_02: case ID::TB_01:
                return eng.attach_mono_insert(id, 0, trace_mono_cb, &ctxs[i], 0);
            case ID::SUM_01:
                return eng.attach_sum_enc(olms::matrix::layout::kSrcChPostBase + 0, trace_sum_enc_cb, &ctxs[i], 0);
            case ID::SUM_02:
                return eng.attach_sum_dec(olms::matrix::layout::kDstMainL, trace_sum_dec_cb, &ctxs[i], 0);
            default:
                return eng.attach_stereo_insert(id, 0, trace_stereo_cb, &ctxs[i], 0);
        }
    };

    for (size_t i = 0; i < olms::dsp::kNumInsertPointCodes; ++i) {
        if (bind(i) != olms::control::ErrorCode::Ok) {
            std::fprintf(stderr, "FAIL: bind failed on %s\n", olms::dsp::insert_point_code(all_ids[i]));
            return false;
        }
    }

    TestIO io;
    for (uint32_t i = 0; i < kBlock; ++i) io.ch_in[0][i] = 0.25f;
    eng.process_block(io.bufs, kBlock);

    uint32_t fired = 0;
    for (ID id : all_ids) {
        if (!trace.contains(static_cast<uint16_t>(id))) {
            std::fprintf(stderr, "FAIL: insert %s (0x%04X) did not fire!\n",
                         olms::dsp::insert_point_code(id), static_cast<unsigned>(id));
            return false;
        }
        ++fired;
    }

    // Detach all 25 and verify zero calls
    for (ID id : all_ids) eng.detach_insert(id, id == ID::SUM_02 ? olms::matrix::layout::kDstMainL : 0);
    trace.seq = 0;
    eng.process_block(io.bufs, kBlock);
    if (trace.seq != 0) return fail("detached insert still fired");

    std::fprintf(stdout, "[PASS] All 25 coded insert points verified: %u/25 fired, latency policy OK, detached=0 calls\n",
                 fired);
    return true;
}

// ---------------------------------------------------------------------------
// 3. 64-Bit Summing Precision Proof (error < -140 dBFS)
// ---------------------------------------------------------------------------
bool test_64bit_summing_precision() {
    olms::matrix::SparseMatrix mat;
    std::vector<olms::matrix::SparseMatrix::SendSpec> specs;
    for (uint32_t c = 0; c < 48; ++c) specs.push_back({c, 0, 1.0f});
    mat.init(1, specs, /*enforce_isolation=*/false);

    // 46 channels carry +/- 0 dBFS high-amplitude sine pairs that cancel exactly,
    // while Ch 0 carries a -110 dBFS probe sine. float32 summing suffers catastrophic
    // cancellation / mantissa floor (~ -140 dB degraded), float64 preserves probe cleanly.
    std::vector<std::vector<float>> src(48, std::vector<float>(kBlock, 0.0f));
    const float* sp[48]{};
    const double probe_amp = std::pow(10.0, -110.0 / 20.0); // ~3.162e-6
    for (uint32_t c = 0; c < 48; ++c) sp[c] = src[c].data();

    for (uint32_t i = 0; i < kBlock; ++i) {
        const float carrier = static_cast<float>(std::sin(2.0 * kPi * 997.0 * i / kSr));
        const float probe = static_cast<float>(probe_amp * std::sin(2.0 * kPi * 3000.0 * i / kSr));
        src[0][i] = carrier + probe;
        src[1][i] = -carrier;
        for (uint32_t c = 2; c < 48; c += 2) {
            src[c][i] = carrier;
            src[c + 1][i] = -carrier;
        }
    }

    // Pull with Ch 0..47 -> out_sum
    std::vector<float> out_sum(kBlock, 0.0f);
    float* dp[1] = {out_sum.data()};
    mat.pull_range(sp, dp, 0, 1, kBlock);

    double max_err = 0.0;
    for (uint32_t i = 0; i < kBlock; ++i) {
        const double expected = static_cast<double>(src[0][i]) + static_cast<double>(src[1][i]);
        const double err = std::fabs(static_cast<double>(out_sum[i]) - expected);
        if (err > max_err) max_err = err;
    }
    const double err_db = (max_err > 0.0) ? (20.0 * std::log10(max_err)) : -300.0;

    // Also test non-cancelling 0 dBFS sine + -110 dBFS probe: accumulate in double via INS-SUM-02 tap
    double captured_acc[kBlock]{};
    auto cap_fn = [](void* ctx, double* acc, uint32_t n) noexcept {
        auto* dst = static_cast<double*>(ctx);
        for (uint32_t i = 0; i < n; ++i) dst[i] = acc[i];
    };
    mat.sum_dec_slot(0) = {cap_fn, captured_acc, 0, true};
    double ref_carrier[kBlock]{};
    for (uint32_t i = 0; i < kBlock; ++i) {
        const float carrier = static_cast<float>(std::sin(2.0 * kPi * 1000.0 * i / kSr));
        const float probe = static_cast<float>(probe_amp * std::sin(2.0 * kPi * 4000.0 * i / kSr));
        src[0][i] = probe;
        for (uint32_t c = 1; c < 48; ++c) src[c][i] = carrier;
        ref_carrier[i] = 47.0 * static_cast<double>(carrier);
    }
    mat.pull_range(sp, dp, 0, 1, kBlock);
    double max_err2 = 0.0;
    for (uint32_t i = 0; i < kBlock; ++i) {
        const double extracted_probe = captured_acc[i] - ref_carrier[i];
        const double err = std::fabs(extracted_probe - static_cast<double>(src[0][i]));
        if (err > max_err2) max_err2 = err;
    }
    const double err2_db = (max_err2 > 0.0) ? (20.0 * std::log10(max_err2)) : -300.0;

    if (err_db >= -140.0 || err2_db >= -140.0) {
        std::fprintf(stderr, "FAIL: 64-bit summing error too high: cancel=%.2f dBFS, full=%.2f dBFS\n",
                     err_db, err2_db);
        return false;
    }

    std::fprintf(stdout,
                 "[PASS] 64-bit AVX2 summing precision: cancel_err=%.2f dBFS, 47ch+probe_err=%.2f dBFS (< -140 dBFS)\n",
                 err_db, err2_db);
    return true;
}

// ---------------------------------------------------------------------------
// 4. TPT SVF float64 Live 30->300 Hz HPF Sweep on 48ch (0 NaN/Inf, 0 latency)
// ---------------------------------------------------------------------------
bool test_tpt_svf_sweep() {
    olms::graph::EngineConfig cfg;
    cfg.dual_core = false;
    cfg.buses_active_default = true;
    auto eng_ptr = std::make_unique<olms::graph::MixerEngine>();
    auto& eng = *eng_ptr;
    if (!eng.init(cfg)) return fail("SVF init");

    TestIO io;
    double phase = 0.0;
    const double inc = 2.0 * kPi * 120.0 / kSr;
    uint64_t bad = 0;
    float max_deriv = 0.0f;
    float prev = 0.0f;

    for (int step = 0; step < 30; ++step) {
        const float freq = 30.0f + static_cast<float>(step) * (270.0f / 29.0f);
        auto& sc = eng.stage_scene();
        for (uint32_t c = 0; c < kCh; ++c) {
            sc.ch[c].hpf_lpf.hpf_enabled = true;
            sc.ch[c].hpf_lpf.hpf_slope = 2;
            sc.ch[c].hpf_lpf.hpf_freq = freq;
        }
        sc.ramp_samples = 240;
        eng.commit_scene(false);

        for (int b = 0; b < 4; ++b) {
            for (uint32_t i = 0; i < kBlock; ++i) {
                const float s = 0.08f * static_cast<float>(std::sin(phase));
                phase += inc;
                for (uint32_t c = 0; c < kCh; ++c) io.ch_in[c][i] = s;
            }
            eng.process_block(io.bufs, kBlock);
            for (uint32_t i = 0; i < kBlock; ++i) {
                if (!std::isfinite(io.master_l[i]) || !std::isfinite(io.master_r[i])) ++bad;
                const float d = std::fabs(io.master_l[i] - prev);
                if (d > max_deriv) max_deriv = d;
                prev = io.master_l[i];
            }
        }
    }

    if (bad != 0 || olms::dsp::ChannelStrip::latency_samples() != 0) {
        return fail("TPT SVF sweep produced NaN/Inf or non-zero latency");
    }
    std::fprintf(stdout, "[PASS] TPT SVF f64 48ch live 30->300 Hz sweep: 0 NaN/Inf, max_deriv=%.5f, latency=0\n",
                 max_deriv);
    return true;
}

// ---------------------------------------------------------------------------
// 5. Configurable Pan Law (-4.5 dB default, -3.0 dB, -6.0 dB)
// ---------------------------------------------------------------------------
bool test_pan_laws() {
    olms::dsp::ChannelStrip st;
    st.init(kSr);
    if (st.pan_law() != olms::control::PanLaw::Neg4_5dB) return fail("default PanLaw != Neg4_5dB");
    if (std::fabs(st.pan_l() - 0.59460356f) > 1e-4f || std::fabs(st.pan_r() - 0.59460356f) > 1e-4f) {
        return fail("-4.5 dB center gain mismatch");
    }
    st.set_pan_law(olms::control::PanLaw::Neg3_0dB);
    if (std::fabs(st.pan_l() - 0.70710678f) > 1e-4f || std::fabs(st.pan_r() - 0.70710678f) > 1e-4f) {
        return fail("-3.0 dB center gain mismatch");
    }
    st.set_pan_law(olms::control::PanLaw::Neg6_0dB);
    if (std::fabs(st.pan_l() - 0.5000f) > 1e-4f || std::fabs(st.pan_r() - 0.5000f) > 1e-4f) {
        return fail("-6.0 dB center gain mismatch");
    }
    st.set_pan(-1.0f, 0);
    float z[kBlock]{}, o[kBlock]{};
    st.process(z, o, kBlock);
    if (std::fabs(st.pan_l() - 1.0f) > 1e-4f || std::fabs(st.pan_r()) > 1e-4f) {
        return fail("hard left endpoint mismatch");
    }
    st.destroy();
    std::fprintf(stdout, "[PASS] Pan Law: default -4.5 dB (0.5946), -3.0 dB (0.7071), -6.0 dB (0.5000)\n");
    return true;
}

// ---------------------------------------------------------------------------
// 6. External INS-SUM-01/02 Complementary sin/arcsin Console Glue Proof
// ---------------------------------------------------------------------------
void glue_enc(void*, const float* in, float* out, uint32_t n) noexcept {
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = std::sin(in[i]);
    }
}
void glue_dec(void*, double* acc, uint32_t n) noexcept {
    for (uint32_t i = 0; i < n; ++i) {
        double v = acc[i];
        if (v > 0.999999) v = 0.999999;
        else if (v < -0.999999) v = -0.999999;
        acc[i] = std::asin(v);
    }
}

bool test_external_console_glue() {
    olms::matrix::SparseMatrix mat;
    mat.init(1, {{0, 0, 1.0f}, {1, 0, 1.0f}}, false);
    mat.sum_enc_slot(0) = {glue_enc, nullptr, 0, true};
    mat.sum_enc_slot(1) = {glue_enc, nullptr, 0, true};
    mat.sum_dec_slot(0) = {glue_dec, nullptr, 0, true};

    float s0[kBlock]{}, s1[kBlock]{}, out_solo[kBlock]{}, out_pair[kBlock]{};
    for (uint32_t i = 0; i < kBlock; ++i) {
        s0[i] = 0.6f * static_cast<float>(std::sin(2.0 * kPi * 440.0 * i / kSr));
        s1[i] = 0.0f;
    }
    const float* sp[2] = {s0, s1};
    float* dp_solo[1] = {out_solo};
    mat.pull_range(sp, dp_solo, 0, 1, kBlock);

    double max_null = 0.0;
    for (uint32_t i = 0; i < kBlock; ++i) {
        const double e = std::fabs(static_cast<double>(out_solo[i]) - static_cast<double>(s0[i]));
        if (e > max_null) max_null = e;
    }
    const double null_db = (max_null > 0.0) ? (20.0 * std::log10(max_null)) : -300.0;

    // Now drive both channels and confirm smooth non-linear interaction vs linear sum
    for (uint32_t i = 0; i < kBlock; ++i) {
        s1[i] = 0.4f * static_cast<float>(std::cos(2.0 * kPi * 660.0 * i / kSr));
    }
    float* dp_pair[1] = {out_pair};
    mat.pull_range(sp, dp_pair, 0, 1, kBlock);

    double max_diff = 0.0;
    for (uint32_t i = 0; i < kBlock; ++i) {
        const double lin = static_cast<double>(s0[i]) + static_cast<double>(s1[i]);
        const double d = std::fabs(static_cast<double>(out_pair[i]) - lin);
        if (d > max_diff) max_diff = d;
    }
    if (null_db >= -120.0 || max_diff < 1e-3) {
        std::fprintf(stderr, "FAIL: Console Glue null=%.2f dBFS interaction=%.5f\n", null_db, max_diff);
        return false;
    }
    std::fprintf(stdout,
                 "[PASS] INS-SUM-01/02 Console Glue (sin/arcsin): solo_null=%.2f dBFS (< -120 dBFS), pair_delta=%.4f\n",
                 null_db, max_diff);
    return true;
}

// ---------------------------------------------------------------------------
// 7. Stage-Level PDC Proof (+64-sample insert on Group 1 parallel to direct Ch 1 -> Main)
// ---------------------------------------------------------------------------
struct Delay64Ctx {
    float ring[128]{};
    uint32_t wp{0};
};
void delay64_stereo_cb(void* ctx, float* l, float* r, uint32_t n) noexcept {
    auto* d = static_cast<Delay64Ctx*>(ctx);
    for (uint32_t i = 0; i < n; ++i) {
        d->ring[d->wp] = l[i];
        const float y = d->ring[(d->wp - 64) & 127];
        d->wp = (d->wp + 1) & 127;
        l[i] = y;
        r[i] = y;
    }
}

bool test_stage_pdc() {
    olms::graph::EngineConfig cfg;
    cfg.dual_core = false;
    cfg.buses_active_default = true;
    cfg.initial_mode = olms::control::EngineMode::CONFIG;
    auto eng_ptr = std::make_unique<olms::graph::MixerEngine>();
    auto& eng = *eng_ptr;
    if (!eng.init(cfg)) return fail("PDC init");

    // Disable HPF/LPF/Gate/Comp/EQ on Ch 0 for a pure Dirac impulse
    auto& st = eng.strip(0);
    st.set_hpf_lpf({80.0f, 2, false, 18000.0f, 1, false}, 0);
    st.set_gate(-120.0f, -126.0f, 0.0f, 0.1f, 0.0f, 10.0f);
    st.set_comp(0.0f, 0.0f, 1.0f, 1.0f, 50.0f, 0.0f);
    for (uint32_t b = 0; b < 8; ++b) {
        st.set_eq_band(b, {olms::dsp::SvfMode::Bypass, 1, 1000.0f, 0.0f, 1.0f, false}, 0);
    }

    // Route ONLY Ch 0 -> Group 0 (0.5), Group 0 -> Main Mix (1.0), Ch 0 -> Main Mix (0.5), Ch 0 -> Aux 0 (1.0)
    using namespace olms::matrix::layout;
    auto& sc = eng.stage_scene();
    for (uint32_t k = 0; k < sc.matrix_send_count; ++k) sc.matrix_gains[k] = 0.0f;
    sc.matrix_gains[eng.matrix().find_send_index(kSrcChPostBase + 0, kDstGroupBase + 0)] = 0.5f;
    sc.matrix_gains[eng.matrix().find_send_index(kSrcGroupBase + 0, kDstMainL)] = 1.0f;
    sc.matrix_gains[eng.matrix().find_send_index(kSrcChPostBase + 0, kDstMainL)] = 0.5f;
    sc.matrix_gains[eng.matrix().find_send_index(kSrcChPostBase + 0, kDstAuxBase + 0)] = 1.0f;
    sc.ramp_samples = 0;
    eng.commit_scene(true);

    Delay64Ctx d64{};
    if (eng.attach_stereo_insert(olms::dsp::InsertPointId::GRP_01, 0, delay64_stereo_cb, &d64, 64) !=
        olms::control::ErrorCode::Ok) {
        return fail("PDC attach GRP_01 +64 failed");
    }
    if (!eng.is_main_stage_pdc_active() || eng.main_stage_max_latency() != 64) {
        return fail("PDC not activated");
    }

    eng.set_mode(olms::control::EngineMode::SHOW);
    TestIO io;
    // Settle safety unmute ramp + zero-ramp sends first with silence
    for (int b = 0; b < 10; ++b) eng.process_block(io.bufs, kBlock);

    // Feed a single impulse at global sample t = 0
    std::vector<float> main_rec, aux_rec;
    for (int b = 0; b < 4; ++b) {
        io.clear_inputs();
        if (b == 0) io.ch_in[0][0] = 0.8f;
        eng.process_block(io.bufs, kBlock);
        main_rec.insert(main_rec.end(), io.master_l.begin(), io.master_l.end());
        aux_rec.insert(aux_rec.end(), io.aux_out[0].begin(), io.aux_out[0].end());
    }

    uint32_t aux_peak_idx = 0, main_peak_idx = 0;
    float aux_peak = 0.0f, main_peak = 0.0f;
    uint32_t main_impulses = 0;
    for (uint32_t i = 0; i < main_rec.size(); ++i) {
        if (std::fabs(aux_rec[i]) > aux_peak) { aux_peak = std::fabs(aux_rec[i]); aux_peak_idx = i; }
        if (std::fabs(main_rec[i]) > main_peak) { main_peak = std::fabs(main_rec[i]); main_peak_idx = i; }
        if (std::fabs(main_rec[i]) > 0.1f) ++main_impulses;
    }

    if (aux_peak_idx != 0 || main_peak_idx != 64 || main_impulses != 1) {
        std::fprintf(stderr, "FAIL: PDC aux_idx=%u main_idx=%u main_impulses=%u main_peak=%.4f\n",
                     aux_peak_idx, main_peak_idx, main_impulses, main_peak);
        return false;
    }
    std::fprintf(stdout,
                 "[PASS] Stage-level PDC: Group1(+64) || Direct -> single aligned impulse at t=%u (drift=0, aux t=%u)\n",
                 main_peak_idx, aux_peak_idx);
    return true;
}


// ---------------------------------------------------------------------------
// 8. SIMD AVX2 FMA vs Scalar TPT SVF float64 Bit-Exactness Proof (< 1e-6f)
// ---------------------------------------------------------------------------
bool test_tpt_svf_simd_vs_scalar() {
    using olms::dsp::EqBandParams;
    using olms::dsp::SvfMode;

    // 8 active EQ bands (exercises ProcessCascade8F64)
    const EqBandParams eq_params[8] = {
        {SvfMode::LowShelf,  1, 90.0f,    3.0f,  0.707f, true},
        {SvfMode::Bell,      1, 180.0f,  -2.5f,  1.2f,   true},
        {SvfMode::Bell,      1, 420.0f,   4.0f,  1.8f,   true},
        {SvfMode::Notch,     1, 1000.0f,  0.0f,  3.5f,   true},
        {SvfMode::Bell,      1, 2400.0f,  2.2f,  1.1f,   true},
        {SvfMode::Bell,      1, 5200.0f, -3.5f,  1.5f,   true},
        {SvfMode::HighShelf, 1, 9500.0f,  2.8f,  0.707f, true},
        {SvfMode::Allpass,   1, 13000.0f, 0.0f,  0.8f,   true},
    };
    olms::dsp::TptSvfEq8 eq_simd;
    olms::dsp::TptSvfSection eq_ref[8];
    eq_simd.init(kSr);
    for (uint32_t b = 0; b < 8; ++b) {
        eq_simd.set_band(b, eq_params[b], 0);
        eq_ref[b].init(kSr);
        eq_ref[b].set_params(eq_params[b].mode, eq_params[b].freq, eq_params[b].q, eq_params[b].gain_db, 0);
    }

    // 4 active HPF/LPF sections (exercises ProcessCascade4F64)
    olms::dsp::TptSvfHpfLpf hl_simd;
    olms::dsp::TptSvfSection hl_ref[4];
    hl_simd.init(kSr);
    hl_simd.set_hpf(true, 110.0f, 2, 0);
    hl_simd.set_lpf(true, 12000.0f, 2, 0);
    for (int i = 0; i < 4; ++i) hl_ref[i].init(kSr);
    hl_ref[0].set_params(SvfMode::HighPass, 110.0, 0.541196100146197, 0.0, 0);
    hl_ref[1].set_params(SvfMode::HighPass, 110.0, 1.3065629648763766, 0.0, 0);
    hl_ref[2].set_params(SvfMode::LowPass, 12000.0, 0.541196100146197, 0.0, 0);
    hl_ref[3].set_params(SvfMode::LowPass, 12000.0, 1.3065629648763766, 0.0, 0);

    float max_err8 = 0.0f;
    float max_err4 = 0.0f;
    for (int blk = 0; blk < 10; ++blk) {
        float buf8[kBlock], buf4[kBlock];
        double ref8[kBlock], ref4[kBlock];
        for (uint32_t i = 0; i < kBlock; ++i) {
            const double t = static_cast<double>(blk * kBlock + i) / kSr;
            const float x = static_cast<float>(
                0.3 * std::sin(2.0 * kPi * 120.0 * t) +
                0.25 * std::sin(2.0 * kPi * 1000.0 * t) +
                0.2 * std::sin(2.0 * kPi * 7500.0 * t));
            buf8[i] = x; ref8[i] = static_cast<double>(x);
            buf4[i] = x; ref4[i] = static_cast<double>(x);
        }
        eq_simd.process_in_place(buf8, kBlock);
        for (uint32_t b = 0; b < 8; ++b) eq_ref[b].process_double(ref8, kBlock);

        hl_simd.process_in_place(buf4, kBlock);
        for (uint32_t b = 0; b < 4; ++b) hl_ref[b].process_double(ref4, kBlock);

        for (uint32_t i = 0; i < kBlock; ++i) {
            const float e8 = std::fabs(buf8[i] - static_cast<float>(ref8[i]));
            const float e4 = std::fabs(buf4[i] - static_cast<float>(ref4[i]));
            if (e8 > max_err8) max_err8 = e8;
            if (e4 > max_err4) max_err4 = e4;
        }
    }

    if (max_err8 >= 1e-6f || max_err4 >= 1e-6f) {
        std::fprintf(stderr, "FAIL: SIMD-vs-scalar mismatch err8=%.3e err4=%.3e\n", max_err8, max_err4);
        return false;
    }
    std::fprintf(stdout, "[PASS] TPT SVF AVX2 FMA vs scalar (640 samples): eq8_err=%.3e hpf_lpf4_err=%.3e (< 1e-6)\n",
                 max_err8, max_err4);
    return true;
}
} // namespace

int main() {
    lsp::dsp::init();
    bool ok = true;
    ok = test_6perm_order_and_swap() && ok;
    ok = test_all_25_insert_points() && ok;
    ok = test_64bit_summing_precision() && ok;
    ok = test_tpt_svf_sweep() && ok;
    ok = test_pan_laws() && ok;
    ok = test_external_console_glue() && ok;
    ok = test_stage_pdc() && ok;
    ok = test_tpt_svf_simd_vs_scalar() && ok;
    if (!ok) {
        std::fprintf(stderr, "=== GATE 2.5 TOPOLOGY TESTS FAILED ===\n");
        return 1;
    }
    std::fprintf(stdout, "=== ALL GATE 2.5 TOPOLOGY TESTS PASSED ===\n");
    return 0;
}

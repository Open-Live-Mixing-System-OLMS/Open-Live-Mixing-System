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

#include "control/insert_manager.hpp"
#include "graph/mixer_engine.hpp"
#include "plugins/clap_host.hpp"
#include "plugins/lv2_host.hpp"

#include <cmath>
#include <cstdio>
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

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::fprintf(stderr, "[FAIL] %s (line %d)\n", msg, __LINE__);  \
            return 1;                                                      \
        }                                                                  \
    } while (0)

} // namespace

int main(int, char** argv) {
    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBlock = 64;
    const std::string bin_dir = dirname_of(argv[0]);
    const std::string gain_clap = bin_dir + "/olms_test_gain.clap";

    // 1. In-process CLAP load, gain, polarity, latency==0, state save/restore
    {
        olms::plugins::ClapHost clap;
        CHECK(clap.load(gain_clap, 0, kSr, kBlock, olms::plugins::ChannelWidth::Stereo), "CLAP load failed");
        CHECK(clap.latency_samples() == 0, "CLAP expected 0 latency");
        CHECK(clap.params().size() == 2, "CLAP expected 2 params");

        clap.set_param(0, 0.5f); // gain 0.5
        clap.set_param(1, 1.0f); // invert
        float l[kBlock]{}, r[kBlock]{};
        for (uint32_t i = 0; i < kBlock; ++i) {
            l[i] = 0.4f;
            r[i] = -0.2f;
        }
        CHECK(clap.process_stereo(l, r, kBlock) == 0, "CLAP produced NaN/Inf");
        CHECK(std::fabs(l[kBlock - 1] - (-0.2f)) < 1e-5f, "CLAP stereo L mismatch");
        CHECK(std::fabs(r[kBlock - 1] - 0.1f) < 1e-5f, "CLAP stereo R mismatch");

        std::vector<uint8_t> state;
        CHECK(clap.save_state(state) && !state.empty(), "CLAP save_state failed");

        clap.set_param(0, 2.0f);
        clap.set_param(1, 0.0f);
        clap.process_stereo(l, r, kBlock);
        CHECK(clap.load_state(state.data(), state.size()), "CLAP load_state failed");

        for (uint32_t i = 0; i < kBlock; ++i) { l[i] = 0.4f; r[i] = 0.4f; }
        clap.process_stereo(l, r, kBlock);
        CHECK(std::fabs(l[kBlock - 1] - (-0.2f)) < 1e-5f, "CLAP state restore mismatch");
        clap.unload();
        std::fprintf(stdout, "[PASS] CLAP in-process (gain/polarity/state/0-lat): %s\n", gain_clap.c_str());
    }

    // 2a. Real system LV2 mono (urn:zamaudio:ZamComp) from /usr/lib/lv2
    {
        olms::plugins::Lv2Host lv2;
        CHECK(lv2.load("urn:zamaudio:ZamComp", kSr, kBlock, olms::plugins::ChannelWidth::Mono), "LV2 ZamComp load failed");
        CHECK(lv2.latency_samples() == 0, "ZamComp expected 0 latency");
        CHECK(!lv2.params().empty(), "ZamComp expected control ports");

        float buf[kBlock]{};
        bool finite_ok = true;
        float rms_in = 0.0f, rms_out = 0.0f;
        for (uint32_t b = 0; b < 50; ++b) {
            for (uint32_t i = 0; i < kBlock; ++i) {
                const float x = 0.25f * std::sin(2.0f * 3.14159265f * 1000.0f * static_cast<float>(b * kBlock + i) / kSr);
                buf[i] = x;
                rms_in += x * x;
            }
            const uint32_t bad = lv2.process_mono(buf, kBlock);
            if (bad != 0) finite_ok = false;
            for (uint32_t i = 0; i < kBlock; ++i) {
                if (!std::isfinite(buf[i])) finite_ok = false;
                rms_out += buf[i] * buf[i];
            }
        }
        CHECK(finite_ok, "ZamComp produced non-finite output");
        CHECK(rms_out > 0.001f, "ZamComp output silent");
        lv2.unload();
        std::fprintf(stdout, "[PASS] LV2 real mono (urn:zamaudio:ZamComp): rms_in=%.4f rms_out=%.4f 0-lat\n",
                     std::sqrt(rms_in / (50.0f * kBlock)), std::sqrt(rms_out / (50.0f * kBlock)));
    }

    // 2b. Real system LV2 mono (LSP Para EQ x8 Mono, canonical OLMS EQ + worker=1)
    {
        olms::plugins::Lv2Host lsp;
        CHECK(lsp.load("http://lsp-plug.in/plugins/lv2/para_equalizer_x8_mono", kSr, kBlock, olms::plugins::ChannelWidth::Mono),
              "LV2 LSP Para EQ x8 Mono load failed");
        CHECK(lsp.latency_samples() == 0, "LSP Para EQ x8 Mono expected 0 latency");
        float buf[kBlock]{};
        bool finite_ok = true;
        float rms_out = 0.0f;
        for (uint32_t b = 0; b < 50; ++b) {
            for (uint32_t i = 0; i < kBlock; ++i) {
                buf[i] = 0.25f * std::sin(2.0f * 3.14159265f * 1000.0f * static_cast<float>(b * kBlock + i) / kSr);
            }
            const uint32_t bad = lsp.process_mono(buf, kBlock);
            if (bad != 0) finite_ok = false;
            for (uint32_t i = 0; i < kBlock; ++i) rms_out += buf[i] * buf[i];
        }
        CHECK(finite_ok, "LSP Para EQ x8 Mono produced non-finite output");
        CHECK(rms_out > 0.001f, "LSP Para EQ x8 Mono output silent");
        std::fprintf(stdout, "[PASS] LV2 real mono (LSP Para EQ x8 Mono): lat=%u rms_out=%.4f has_worker=%d\n",
                     lsp.latency_samples(), std::sqrt(rms_out / (50.0f * kBlock)), lsp.has_worker() ? 1 : 0);
        lsp.unload();
    }

    // 3. Real system LV2 stereo (Dragonfly Room Reverb) from /usr/lib/lv2
    {
        olms::plugins::Lv2Host lv2s;
        const bool loaded = lv2s.load("urn:dragonfly:room", kSr, kBlock, olms::plugins::ChannelWidth::Stereo);
        CHECK(loaded, "LV2 DragonflyRoomReverb load failed");
        float l[kBlock]{}, r[kBlock]{};
        float peak = 0.0f;
        for (uint32_t b = 0; b < 40; ++b) {
            for (uint32_t i = 0; i < kBlock; ++i) {
                const float x = (b == 0 && i == 0) ? 0.8f : 0.0f;
                l[i] = x;
                r[i] = x;
            }
            CHECK(lv2s.process_stereo(l, r, kBlock) == 0, "Dragonfly produced NaN/Inf");
            for (uint32_t i = 0; i < kBlock; ++i) {
                peak = std::max(peak, std::max(std::fabs(l[i]), std::fabs(r[i])));
            }
        }
        CHECK(peak > 0.0f, "DragonflyRoomReverb output silent");
        std::fprintf(stdout, "[PASS] LV2 real stereo (urn:dragonfly:room): lat=%u peak=%.4f has_worker=%d\n",
                     lv2s.latency_samples(), peak, lv2s.has_worker() ? 1 : 0);
        lv2s.unload();
    }

    // 4. SHOW mode lock & latency policy enforcement via InsertManager + MixerEngine
    {
        olms::graph::EngineConfig cfg{};
        cfg.sample_rate = kSr;
        cfg.max_block = kBlock;
        cfg.dual_core = false;
        cfg.initial_mode = olms::control::EngineMode::SHOW;
        olms::graph::MixerEngine engine;
        CHECK(engine.init(cfg), "MixerEngine init failed");
        olms::control::InsertManager mgr(engine, kSr, kBlock);

        olms::control::InsertAttachRequest req{};
        req.id = olms::dsp::InsertPointId::CH_05;
        req.index = 0;
        req.format = olms::plugins::PluginFormat::CLAP;
        req.path_or_uri = gain_clap;
        CHECK(mgr.attach(req) == olms::control::ErrorCode::LockedInShowMode,
              "attach in SHOW mode must return LockedInShowMode");

        engine.set_mode(olms::control::EngineMode::CONFIG);
        CHECK(mgr.attach(req) == olms::control::ErrorCode::Ok, "attach CLAP INS-CH-05 in CONFIG failed");
        CHECK(mgr.attached_count() == 1, "attached_count mismatch");

        // Non-zero latency strictly forbidden on INS-CH-01..06
        auto dummy_mono = [](void*, float*, uint32_t) noexcept {};
        CHECK(engine.attach_mono_insert(olms::dsp::InsertPointId::CH_01, 0, dummy_mono, nullptr, 64) ==
                  olms::control::ErrorCode::LatencyNotAllowed,
              "nonzero latency on INS-CH-01 must be rejected");
        CHECK(engine.attach_mono_insert(olms::dsp::InsertPointId::AUX_01, 0, dummy_mono, nullptr, 64) ==
                  olms::control::ErrorCode::LatencyNotAllowed,
              "nonzero latency on INS-AUX-01 must be rejected");

        mgr.detach_all();
        CHECK(mgr.attached_count() == 0, "detach_all failed");
        std::fprintf(stdout, "[PASS] InsertManager SHOW lock & latency policy enforced\n");
    }

    std::fprintf(stdout, "[PASS] test_gate3_plugins: ALL CHECKS PASSED\n");
    return 0;
}

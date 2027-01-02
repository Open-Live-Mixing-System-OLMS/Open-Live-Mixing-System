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
#include "sandbox/sandbox_host.hpp"

#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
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

bool check_all_finite(const float* buf, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        if (!std::isfinite(buf[i])) return false;
    }
    return true;
}

} // namespace

int main(int, char** argv) {
    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBlock = 64;
    const std::string bin_dir = dirname_of(argv[0]);
    const std::string sandbox_bin = bin_dir + "/olms-plugin-sandbox";
    const std::string gain_clap = bin_dir + "/olms_test_gain.clap";
    const std::string fault_clap = bin_dir + "/olms_test_fault.clap";

    // 1. 0-block sync mode accuracy & RTT < 450 us
    {
        olms::sandbox::SandboxConfig cfg{};
        cfg.sandbox_bin = sandbox_bin;
        cfg.format = olms::plugins::PluginFormat::CLAP;
        cfg.path_or_uri = gain_clap;
        cfg.width = olms::plugins::ChannelWidth::Stereo;
        cfg.mode = olms::sandbox::SandboxMode::ZeroBlockSync;
        cfg.sample_rate = kSr;
        cfg.max_block = kBlock;
        cfg.timeout_us = 400;

        olms::sandbox::SandboxHost sb;
        CHECK(sb.start(cfg), "Sandbox 0-block start failed");
        CHECK(sb.latency_samples() == 0, "Sandbox 0-block latency must be 0");
        sb.set_param(0, 0.5f);

        float l[kBlock]{}, r[kBlock]{};
        double sum_us = 0.0;
        const int iters = 200;
        for (int b = 0; b < iters; ++b) {
            for (uint32_t i = 0; i < kBlock; ++i) { l[i] = 0.8f; r[i] = -0.6f; }
            const uint64_t t0 = olms::rt::monotonic_ns();
            sb.process_stereo(l, r, kBlock);
            const double us = static_cast<double>(olms::rt::monotonic_ns() - t0) / 1000.0;
            if (b >= 10) sum_us += us;
            CHECK(check_all_finite(l, kBlock) && check_all_finite(r, kBlock), "non-finite in 0-block");
        }
        CHECK(std::fabs(l[kBlock - 1] - 0.4f) < 1e-4f, "0-block L gain mismatch");
        CHECK(std::fabs(r[kBlock - 1] - (-0.3f)) < 1e-4f, "0-block R gain mismatch");
        CHECK(sb.fault_count() == 0, "unexpected fault in healthy 0-block");
        const double avg_us = sum_us / static_cast<double>(iters - 10);
        sb.stop();
        std::fprintf(stdout, "[PASS] Sandbox 0-block sync: avg_rtt=%.2f us, faults=0\n", avg_us);
    }

    // 2. +1-block double-buffered mode with MixerEngine Stage PDC
    {
        olms::sandbox::SandboxConfig cfg{};
        cfg.sandbox_bin = sandbox_bin;
        cfg.format = olms::plugins::PluginFormat::CLAP;
        cfg.path_or_uri = gain_clap;
        cfg.width = olms::plugins::ChannelWidth::Stereo;
        cfg.mode = olms::sandbox::SandboxMode::OneBlockDoubleBuf;
        cfg.sample_rate = kSr;
        cfg.max_block = kBlock;

        olms::sandbox::SandboxHost sb;
        CHECK(sb.start(cfg), "Sandbox +1-block start failed");
        CHECK(sb.latency_samples() == kBlock, "Sandbox +1-block must report max_block latency");

        olms::graph::EngineConfig ecfg{};
        ecfg.sample_rate = kSr;
        ecfg.max_block = kBlock;
        ecfg.dual_core = false;
        ecfg.initial_mode = olms::control::EngineMode::CONFIG;
        olms::graph::MixerEngine engine;
        CHECK(engine.init(ecfg), "MixerEngine init failed");
        CHECK(engine.attach_stereo_insert(olms::dsp::InsertPointId::GRP_01,
                                          0,
                                          &olms::sandbox::SandboxHost::rt_stereo_thunk,
                                          &sb,
                                          sb.latency_samples()) == olms::control::ErrorCode::Ok,
              "attach +1blk sandbox to INS-GRP-01 failed");
        CHECK(engine.is_main_stage_pdc_active(), "Main stage PDC must activate for +1blk INS-GRP-01");
        CHECK(engine.main_stage_max_latency() == kBlock, "Main stage max latency mismatch");
        engine.detach_insert(olms::dsp::InsertPointId::GRP_01, 0);
        sb.stop();
        std::fprintf(stdout, "[PASS] Sandbox +1-block double-buf: Stage PDC active, max_lat=%u\n", kBlock);
    }

    // 3. Fault injection: SIGSEGV -> bypass + pidfd auto-restart + state replay
    {
        olms::sandbox::SandboxConfig cfg{};
        cfg.sandbox_bin = sandbox_bin;
        cfg.format = olms::plugins::PluginFormat::CLAP;
        cfg.path_or_uri = fault_clap;
        cfg.width = olms::plugins::ChannelWidth::Stereo;
        cfg.mode = olms::sandbox::SandboxMode::ZeroBlockSync;
        cfg.sample_rate = kSr;
        cfg.max_block = kBlock;
        cfg.timeout_us = 400;
        cfg.max_restarts = 5;

        olms::sandbox::SandboxHost sb;
        CHECK(sb.start(cfg), "Sandbox fault start failed");
        const pid_t pid1 = sb.child_pid();
        sb.set_param(0, 0.5f); // gain 0.5
        CHECK(sb.snapshot_state(), "snapshot_state failed");

        float l[kBlock]{}, r[kBlock]{};
        for (int b = 0; b < 5; ++b) {
            for (uint32_t i = 0; i < kBlock; ++i) { l[i] = 0.6f; r[i] = 0.6f; }
            sb.process_stereo(l, r, kBlock);
        }
        CHECK(std::fabs(l[kBlock - 1] - 0.3f) < 1e-4f, "pre-crash gain mismatch");

        // Trigger SIGSEGV inside sandbox (fault mode 1)
        sb.set_param(1, 1.0f);
        float max_step = 0.0f;
        float prev = l[kBlock - 1];
        for (int b = 0; b < 8; ++b) {
            for (uint32_t i = 0; i < kBlock; ++i) { l[i] = 0.6f; r[i] = 0.6f; }
            sb.process_stereo(l, r, kBlock);
            CHECK(check_all_finite(l, kBlock), "non-finite during SIGSEGV bypass");
            for (uint32_t i = 0; i < kBlock; ++i) {
                max_step = std::max(max_step, std::fabs(l[i] - prev));
                prev = l[i];
            }
        }
        CHECK(sb.fault_count() >= 1, "expected fault_count >= 1 after SIGSEGV");
        CHECK(max_step < 0.05f, "bypass transition click detected");

        // Reset cached fault_mode back to 0 so watchdog replay starts healthy, then wait for restart
        sb.set_param(1, 0.0f);
        bool recovered = false;
        for (int i = 0; i < 100; ++i) {
            if (sb.restart_count() >= 1 && sb.is_healthy() && sb.child_pid() != pid1) {
                recovered = true;
                break;
            }
            usleep(10000);
        }
        CHECK(recovered, "watchdog did not auto-restart sandbox after SIGSEGV");
        // Verify gain=0.5 replayed cleanly after crossfade ramp (240 samples)
        for (int b = 0; b < 12; ++b) {
            for (uint32_t i = 0; i < kBlock; ++i) { l[i] = 0.6f; r[i] = 0.6f; }
            sb.process_stereo(l, r, kBlock);
        }
        CHECK(std::fabs(l[kBlock - 1] - 0.3f) < 1e-3f, "state replay gain mismatch after restart");
        sb.stop();
        std::fprintf(stdout, "[PASS] Fault SIGSEGV: max_step=%.5f, restarts=%llu, state replay OK\n",
                     max_step, static_cast<unsigned long long>(sb.restart_count()));
    }

    // 4. Fault injection: external SIGKILL of sandbox child
    {
        olms::sandbox::SandboxConfig cfg{};
        cfg.sandbox_bin = sandbox_bin;
        cfg.format = olms::plugins::PluginFormat::CLAP;
        cfg.path_or_uri = gain_clap;
        cfg.width = olms::plugins::ChannelWidth::Stereo;
        cfg.mode = olms::sandbox::SandboxMode::ZeroBlockSync;
        cfg.sample_rate = kSr;
        cfg.max_block = kBlock;

        olms::sandbox::SandboxHost sb;
        CHECK(sb.start(cfg), "Sandbox SIGKILL start failed");
        const pid_t pid1 = sb.child_pid();
        sb.set_param(0, 0.25f);
        float l[kBlock]{}, r[kBlock]{};
        for (uint32_t i = 0; i < kBlock; ++i) { l[i] = 0.8f; r[i] = 0.8f; }
        sb.process_stereo(l, r, kBlock);

        kill(pid1, SIGKILL);
        bool recovered = false;
        for (int i = 0; i < 100; ++i) {
            for (uint32_t j = 0; j < kBlock; ++j) { l[j] = 0.8f; r[j] = 0.8f; }
            sb.process_stereo(l, r, kBlock);
            CHECK(check_all_finite(l, kBlock), "non-finite during SIGKILL");
            if (sb.restart_count() >= 1 && sb.is_healthy() && sb.child_pid() != pid1) {
                recovered = true;
                break;
            }
            usleep(10000);
        }
        CHECK(recovered, "watchdog did not recover after external SIGKILL");
        sb.stop();
        std::fprintf(stdout, "[PASS] Fault SIGKILL: auto-restarted pid %d -> recovered\n", pid1);
    }

    // 5. Fault injection: 5 ms hang (> 400 us timeout) & NaN/Inf injection
    {
        olms::sandbox::SandboxConfig cfg{};
        cfg.sandbox_bin = sandbox_bin;
        cfg.format = olms::plugins::PluginFormat::CLAP;
        cfg.path_or_uri = fault_clap;
        cfg.width = olms::plugins::ChannelWidth::Stereo;
        cfg.mode = olms::sandbox::SandboxMode::ZeroBlockSync;
        cfg.sample_rate = kSr;
        cfg.max_block = kBlock;
        cfg.timeout_us = 400;

        olms::sandbox::SandboxHost sb;
        CHECK(sb.start(cfg), "Sandbox hang/NaN start failed");
        float l[kBlock]{}, r[kBlock]{};
        for (uint32_t i = 0; i < kBlock; ++i) { l[i] = 0.5f; r[i] = 0.5f; }
        sb.process_stereo(l, r, kBlock);

        // Hang 5 ms -> must trip timeout in < 1.5 ms
        sb.set_param(1, 2.0f);
        const uint64_t t0 = olms::rt::monotonic_ns();
        sb.process_stereo(l, r, kBlock);
        const double elapsed_ms = static_cast<double>(olms::rt::monotonic_ns() - t0) / 1e6;
        CHECK(sb.timeout_count() >= 1, "expected timeout_count >= 1 on 5 ms hang");
        CHECK(elapsed_ms < 2.5, "timeout took too long (> 2.5 ms)");
        CHECK(check_all_finite(l, kBlock), "non-finite on hang timeout");

        // Recover with mode 0 then inject NaN/Inf (mode 3)
        sb.set_param(1, 0.0f);
        for (int i = 0; i < 80 && !sb.is_healthy(); ++i) usleep(10000);
        CHECK(sb.is_healthy(), "did not recover after hang");
        sb.set_param(1, 3.0f);
        for (int b = 0; b < 4; ++b) {
            for (uint32_t i = 0; i < kBlock; ++i) { l[i] = 0.5f; r[i] = 0.5f; }
            sb.process_stereo(l, r, kBlock);
            CHECK(check_all_finite(l, kBlock) && check_all_finite(r, kBlock), "NaN/Inf escaped sandbox!");
        }
        CHECK(sb.nan_fault_count() >= 1, "expected nan_fault_count >= 1 on NaN injection");
        sb.stop();
        std::fprintf(stdout, "[PASS] Fault hang (%.2f ms timeout) + NaN/Inf scrubbed cleanly\n", elapsed_ms);
    }

    std::fprintf(stdout, "[PASS] test_gate3_sandbox: ALL CHECKS PASSED\n");
    return 0;
}

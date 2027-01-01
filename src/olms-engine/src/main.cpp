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

#include "backend/dummy_backend.hpp"
#include "backend/jack_backend.hpp"
#include "graph/mixer_engine.hpp"
#include "rt/rt_utils.hpp"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

std::atomic<bool> g_stop{false};

void handle_signal(int) noexcept {
    g_stop.store(true, std::memory_order_release);
}

void print_usage(const char* prog) {
    std::fprintf(stderr,
                 "Usage: %s [--dummy|--jack] [--blocks N] [--duration SEC] "
                 "[--dual-core|--single-thread] [--record PATH] [--passthrough-ch0] "
                 "[--no-mlock] [--server NAME]\n",
                 prog);
}

} // namespace

int main(int argc, char** argv) {
    bool use_jack = false;
    uint64_t num_blocks = 10000;
    uint32_t duration_sec = 60;
    bool dual_core = true;
    bool mlock_enabled = true;
    bool passthrough_ch0 = false;
    std::string record_path;
    std::string server_name = "olms";

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--dummy") == 0) {
            use_jack = false;
        } else if (std::strcmp(argv[i], "--jack") == 0) {
            use_jack = true;
        } else if (std::strcmp(argv[i], "--dual-core") == 0) {
            dual_core = true;
        } else if (std::strcmp(argv[i], "--single-thread") == 0) {
            dual_core = false;
        } else if (std::strcmp(argv[i], "--passthrough-ch0") == 0) {
            passthrough_ch0 = true;
        } else if (std::strcmp(argv[i], "--no-mlock") == 0) {
            mlock_enabled = false;
        } else if (std::strcmp(argv[i], "--blocks") == 0 && i + 1 < argc) {
            num_blocks = std::strtoull(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
            duration_sec = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--record") == 0 && i + 1 < argc) {
            record_path = argv[++i];
        } else if (std::strcmp(argv[i], "--server") == 0 && i + 1 < argc) {
            server_name = argv[++i];
        } else if (std::strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    olms::graph::EngineConfig cfg;
    cfg.sample_rate = 48000;
    cfg.max_block = 64;
    cfg.dual_core = dual_core;
    cfg.worker_core = use_jack ? 3 : -1;
    cfg.worker_fifo_prio = use_jack ? 70 : 0;
    cfg.io_core = 0;
    cfg.passthrough_ch0 = passthrough_ch0;

    if (use_jack) {
        // Keep main() and libjack non-RT message threads on Core 0 (never Core 1 IRQs or Core 2-3 RT).
        // JackBackend::process_cb explicitly pins the RT callback thread to Core 2;
        // FutexWorker pins itself to Core 3.
        olms::rt::pin_thread_to_core(0);
    }

    olms::graph::MixerEngine engine;
    if (!engine.init(cfg)) {
        std::fprintf(stderr, "ERROR: MixerEngine::init failed\n");
        return 1;
    }

    if (!engine.start_workers()) {
        std::fprintf(stderr, "ERROR: failed to start RT futex worker\n");
        return 1;
    }

    if (!record_path.empty()) {
        if (!engine.start_recording(record_path)) {
            std::fprintf(stderr, "ERROR: failed to start RF64 recorder at %s\n", record_path.c_str());
            return 1;
        }
    }

    // Lock pages AFTER engine.init() + ring pre-faulting and BEFORE jack_activate()
    if (mlock_enabled && !olms::rt::lock_and_prefault_memory(true)) {
        std::fprintf(stderr, "WARN: mlockall failed (running without memory lock)\n");
    }

    olms::backend::BackendStats stats{};
    bool ok = false;
    if (use_jack) {
        olms::backend::JackBackend jack(server_name, duration_sec);
        ok = jack.run(engine, g_stop, stats);
    } else {
        olms::backend::DummyBackend dummy(cfg.sample_rate, cfg.max_block, num_blocks);
        ok = dummy.run(engine, g_stop, stats);
    }

    if (!record_path.empty()) {
        engine.stop_recording();
    }
    engine.stop_workers();

    const auto wi = engine.worker_info();
    const char* cb_pol = (stats.cb_policy == SCHED_FIFO) ? "FF" : (stats.cb_policy == SCHED_RR ? "RR" : "TS");
    const char* wk_pol = (wi.policy == SCHED_FIFO) ? "FF" : (wi.policy == SCHED_RR ? "RR" : "TS");

    std::fprintf(stdout,
                 "\n=== OLMS-ENGINE GATE 1 SUMMARY ===\n"
                 "mode:                   %s (%s)\n"
                 "threads:                main=cpu%d jack_cb=cpu%d(%s:%d) worker=cpu%d(%s:%d) rf64_io=cpu%d\n"
                 "routing_logical_sends:  %zu\n"
                 "routing_matrix_entries: %zu\n"
                 "blocks_processed:       %llu\n"
                 "xruns:                  %llu\n"
                 "block_us (min/avg/p99/max): %.2f / %.2f / %.2f / %.2f\n"
                 "hist_us (<100/100-200/200-300/300-500/500-1k/1k-2k/>=2k): %llu / %llu / %llu / %llu / %llu / %llu / %llu\n"
                 "rt_cb_rusage_delta:     minflt=%ld majflt=%ld nvcsw=%ld nivcsw=%ld\n"
                 "worker_rusage_total:    minflt=%ld majflt=%ld nvcsw=%ld nivcsw=%ld\n"
                 "cpu_load_pct (avg/max): %.2f%% / %.2f%%\n"
                 "rss_mb:                 %.2f MB\n"
                 "rf64_frames_written:    %llu\n"
                 "rf64_dropped_blocks:    %llu\n"
                 "status:                 %s\n",
                 use_jack ? "jack" : "dummy",
                 dual_core ? "dual-core" : "single-thread",
                 sched_getcpu(),
                 stats.cb_core, cb_pol, stats.cb_prio,
                 wi.core, wk_pol, wi.prio,
                 engine.io_core_actual(),
                 engine.logical_send_count(),
                 engine.matrix_send_count(),
                 static_cast<unsigned long long>(stats.blocks_processed),
                 static_cast<unsigned long long>(stats.xruns),
                 stats.min_us, stats.avg_us, stats.p99_us, stats.max_us,
                 static_cast<unsigned long long>(stats.hist[0]),
                 static_cast<unsigned long long>(stats.hist[1]),
                 static_cast<unsigned long long>(stats.hist[2]),
                 static_cast<unsigned long long>(stats.hist[3]),
                 static_cast<unsigned long long>(stats.hist[4]),
                 static_cast<unsigned long long>(stats.hist[5]),
                 static_cast<unsigned long long>(stats.hist[6]),
                 stats.rt_minflt, stats.rt_majflt, stats.rt_nvcsw, stats.rt_nivcsw,
                 wi.minflt, wi.majflt, wi.nvcsw, wi.nivcsw,
                 stats.jack_cpu_load_avg, stats.jack_cpu_load_max,
                 stats.rss_mb,
                 static_cast<unsigned long long>(engine.recorder_frames_written()),
                 static_cast<unsigned long long>(engine.recorder_dropped_blocks()),
                 ok ? "OK" : "FAIL");

    if (stats.spike_count > 0) {
        std::fprintf(stdout, "--- Spikes > 500 us (first %u) ---\n", stats.spike_count);
        for (uint32_t i = 0; i < stats.spike_count; ++i) {
            const auto& sp = stats.spikes[i];
            const long long d_blk = (i > 0) ? static_cast<long long>(sp.block_idx - stats.spikes[i - 1].block_idx) : 0;
            const double d_ms = (i > 0) ? (static_cast<double>(sp.ts_ns - stats.spikes[i - 1].ts_ns) / 1e6) : 0.0;
            std::fprintf(stdout, "  [%2u] blk=%llu dt=%.2f us (d_blk=%lld d_ms=%.2f)\n",
                         i,
                         static_cast<unsigned long long>(sp.block_idx),
                         static_cast<double>(sp.dt_ns) / 1000.0,
                         d_blk, d_ms);
        }
    }
    return ok ? 0 : 1;
}

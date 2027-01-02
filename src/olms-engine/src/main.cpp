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

#include <sched.h>

namespace {

std::atomic<bool> g_stop{false};
std::atomic<uint64_t> g_stop_ts_ns{0};

void handle_signal(int) noexcept {
    if (!g_stop.exchange(true, std::memory_order_release)) {
        g_stop_ts_ns.store(olms::rt::monotonic_ns(), std::memory_order_release);
    }
}

void print_usage(const char* argv0) {
    std::fprintf(stderr,
                 "Usage: %s [options]\n"
                 "  --jack | --dummy        Select backend (default: --dummy)\n"
                 "  --server <name>         JACK server name (default: olms)\n"
                 "  --dual-core             Enable Core 3 SYS_futex worker (default)\n"
                 "  --single-thread         Disable worker thread (Core 2 only)\n"
                 "  --duration <sec>        JACK run duration in seconds (default: 10, 0=until SIGTERM)\n"
                 "  --blocks <n>            Dummy run block count (default: 5000, 0=until SIGTERM)\n"
                 "  --record <path.rf64>    Enable concurrent Core 0 48ch RF64 recording\n"
                 "  --vsc <path.rf64>       Open 48ch RF64 Virtual Soundcheck playback\n"
                 "  --mode <show|config>    Initial structural lock mode (default: show)\n"
                 "  --scene-churn           Commit periodic test scenes during JACK run\n"
                 "  --passthrough-ch0       Pass input ch_01 directly to master_L (RTL test)\n"
                 "  --cb-core <id>          Pin JACK RT callback to CPU core (default: 2)\n"
                 "  --worker-core <id>      Pin RT worker to CPU core (default: 3)\n"
                 "  --worker-prio <prio>    RT worker SCHED_FIFO priority (default: 70)\n"
                 "  --io-core <id>          Pin main/RF64 I/O thread to CPU core (default: 0)\n"
                 "  --no-mlock              Skip mlockall (for unprivileged CI)\n",
                 argv0);
}

} // namespace

int main(int argc, char** argv) {
    bool use_jack = false;
    std::string server_name = "olms";
    bool dual_core = true;
    uint32_t duration_sec = 10;
    uint32_t num_blocks = 5000;
    std::string record_path;
    std::string vsc_path;
    bool passthrough_ch0 = false;
    bool scene_churn = false;
    bool mlock_enabled = true;
    int cb_core = 2;
    int worker_core = 3;
    int worker_prio = 70;
    int io_core = 0;
    olms::control::EngineMode init_mode = olms::control::EngineMode::SHOW;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (std::strcmp(a, "--jack") == 0) {
            use_jack = true;
        } else if (std::strcmp(a, "--dummy") == 0) {
            use_jack = false;
        } else if (std::strcmp(a, "--server") == 0 && i + 1 < argc) {
            server_name = argv[++i];
        } else if (std::strcmp(a, "--dual-core") == 0) {
            dual_core = true;
        } else if (std::strcmp(a, "--single-thread") == 0) {
            dual_core = false;
        } else if (std::strcmp(a, "--duration") == 0 && i + 1 < argc) {
            duration_sec = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(a, "--blocks") == 0 && i + 1 < argc) {
            num_blocks = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(a, "--record") == 0 && i + 1 < argc) {
            record_path = argv[++i];
        } else if (std::strcmp(a, "--vsc") == 0 && i + 1 < argc) {
            vsc_path = argv[++i];
        } else if (std::strcmp(a, "--mode") == 0 && i + 1 < argc) {
            const char* m = argv[++i];
            if (std::strcmp(m, "config") == 0) init_mode = olms::control::EngineMode::CONFIG;
            else init_mode = olms::control::EngineMode::SHOW;
        } else if (std::strcmp(a, "--scene-churn") == 0) {
            scene_churn = true;
        } else if (std::strcmp(a, "--passthrough-ch0") == 0) {
            passthrough_ch0 = true;
        } else if (std::strcmp(a, "--cb-core") == 0 && i + 1 < argc) {
            cb_core = std::atoi(argv[++i]);
        } else if (std::strcmp(a, "--worker-core") == 0 && i + 1 < argc) {
            worker_core = std::atoi(argv[++i]);
        } else if (std::strcmp(a, "--worker-prio") == 0 && i + 1 < argc) {
            worker_prio = std::atoi(argv[++i]);
        } else if (std::strcmp(a, "--io-core") == 0 && i + 1 < argc) {
            io_core = std::atoi(argv[++i]);
        } else if (std::strcmp(a, "--no-mlock") == 0) {
            mlock_enabled = false;
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    olms::graph::EngineConfig cfg;
    cfg.sample_rate = 48000;
    cfg.max_block = 64;
    cfg.dual_core = dual_core;
    cfg.worker_core = worker_core;
    cfg.worker_fifo_prio = worker_prio;
    cfg.io_core = io_core;
    cfg.passthrough_ch0 = passthrough_ch0;
    cfg.buses_active_default = true;
    cfg.initial_mode = init_mode;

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

    if (!vsc_path.empty()) {
        if (!engine.open_vsc(vsc_path, true)) {
            std::fprintf(stderr, "ERROR: failed to open VSC RF64 file at %s\n", vsc_path.c_str());
            return 1;
        }
        engine.play_vsc();
        engine.set_vsc_all(true);
    }

    if (mlock_enabled && !olms::rt::lock_and_prefault_memory(true)) {
        std::fprintf(stderr, "WARN: mlockall failed (running without memory lock)\n");
    }

    olms::backend::BackendStats stats{};
    bool ok = false;
    if (use_jack) {
        olms::backend::JackBackend jack(server_name, duration_sec, scene_churn, cb_core, io_core);
        ok = jack.run(engine, g_stop, stats);
    } else {
        olms::backend::DummyBackend dummy(cfg.sample_rate, cfg.max_block, num_blocks);
        ok = dummy.run(engine, g_stop, stats);
    }

    const uint64_t td0 = g_stop_ts_ns.load(std::memory_order_acquire);
    const uint64_t teardown_start = (td0 > 0) ? td0 : olms::rt::monotonic_ns();
    if (!vsc_path.empty()) engine.close_vsc();
    if (!record_path.empty()) engine.stop_recording();
    engine.stop_workers();
    const double teardown_ms = static_cast<double>(olms::rt::monotonic_ns() - teardown_start) / 1e6;

    const auto wi = engine.worker_info();
    const char* cb_pol = (stats.cb_policy == SCHED_FIFO) ? "FF" : (stats.cb_policy == SCHED_RR ? "RR" : "TS");
    const char* wk_pol = (wi.policy == SCHED_FIFO) ? "FF" : (wi.policy == SCHED_RR ? "RR" : "TS");

    std::fprintf(stdout,
                 "\n=== OLMS-ENGINE GATE 2.5 SUMMARY ===\n"
                 "mode:                   %s (%s, %s)\n"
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
                 "vsc_underrun_blocks:    %llu\n"
                 "scene_generation:       %llu\n"
                 "teardown_ms:            %.2f ms\n"
                 "status:                 %s\n",
                 use_jack ? "jack" : "dummy",
                 dual_core ? "dual-core" : "single-thread",
                 engine.mode() == olms::control::EngineMode::SHOW ? "SHOW" : "CONFIG",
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
                 static_cast<unsigned long long>(engine.vsc_underrun_blocks()),
                 static_cast<unsigned long long>(engine.committed_scene_generation()),
                 teardown_ms,
                 ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}

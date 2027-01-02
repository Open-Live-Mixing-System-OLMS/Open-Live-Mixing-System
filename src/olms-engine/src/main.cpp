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
#include "control/control_hub_server.hpp"
#include "control/insert_manager.hpp"
#include "control/shm_meter_bridge.hpp"
#include "graph/mixer_engine.hpp"
#include "rt/crash_handler.hpp"
#include "rt/rt_utils.hpp"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <sched.h>

namespace {

std::atomic<bool> g_stop{false};
std::atomic<uint64_t> g_stop_ts_ns{0};

void handle_signal(int) noexcept {
    if (!g_stop.exchange(true, std::memory_order_release)) {
        g_stop_ts_ns.store(olms::rt::monotonic_ns(), std::memory_order_release);
    }
}

std::string dirname_of(const char* path) {
    if (!path) return ".";
    std::string s(path);
    const size_t pos = s.find_last_of('/');
    if (pos == std::string::npos) return ".";
    return (pos == 0) ? "/" : s.substr(0, pos);
}

struct CliAttachSpec {
    std::string code;
    uint32_t index{0};
    olms::plugins::PluginFormat format{olms::plugins::PluginFormat::CLAP};
    bool sandboxed{false};
    olms::sandbox::SandboxMode sandbox_mode{olms::sandbox::SandboxMode::ZeroBlockSync};
    std::string target;
};

bool parse_attach_spec(const std::string& raw,
                       olms::plugins::PluginFormat fmt,
                       bool sandboxed,
                       CliAttachSpec& out) {
    // Format:
    //   in-process:   <code>:<idx>:<path_or_uri>
    //   sandboxed:    <code>:<idx>:<mode>:<path_or_uri>
    const size_t p1 = raw.find(':');
    if (p1 == std::string::npos) return false;
    const size_t p2 = raw.find(':', p1 + 1);
    if (p2 == std::string::npos) return false;

    out.code = raw.substr(0, p1);
    out.index = static_cast<uint32_t>(std::strtoul(raw.substr(p1 + 1, p2 - p1 - 1).c_str(), nullptr, 10));
    out.format = fmt;
    out.sandboxed = sandboxed;

    if (sandboxed) {
        const size_t p3 = raw.find(':', p2 + 1);
        if (p3 == std::string::npos) return false;
        const int m = std::atoi(raw.substr(p2 + 1, p3 - p2 - 1).c_str());
        out.sandbox_mode = (m == 1) ? olms::sandbox::SandboxMode::OneBlockDoubleBuf
                                    : olms::sandbox::SandboxMode::ZeroBlockSync;
        out.target = raw.substr(p3 + 1);
    } else {
        out.target = raw.substr(p2 + 1);
    }
    return !out.code.empty() && !out.target.empty();
}

void print_usage(const char* argv0) {
    std::fprintf(stderr,
                 "Usage: %s [options]\n"
                 "  --jack | --dummy                 Select backend (default: --dummy)\n"
                 "  --server <name>                  JACK server name (default: olms)\n"
                 "  --dual-core                      Enable Core 3 SYS_futex worker (default)\n"
                 "  --single-thread                  Disable worker thread (Core 2 only)\n"
                 "  --duration <sec>                 JACK run duration in seconds (default: 10, 0=until SIGTERM)\n"
                 "  --blocks <n>                     Dummy run block count (default: 5000, 0=until SIGTERM)\n"
                 "  --record <path.rf64>             Enable concurrent Core 0 48ch RF64 recording\n"
                 "  --vsc <path.rf64>                Open 48ch RF64 Virtual Soundcheck playback\n"
                 "  --tier <8|16|24|32|40|48>        Initial active channel tier (default: 48)\n"
                 "  --max-block <16..256>            Max audio block size (default: 256 JACK, 64 dummy)\n"
                 "  --auto-connect                   Auto-connect physical capture & master playback ports\n"
                 "  --start-muted                    Start with Master bus muted until unmuted via OSC\n"
                 "  --mode <show|config>             Initial structural lock mode (default: show)\n"
                 "  --scene-churn                    Commit periodic test scenes during JACK run\n"
                 "  --passthrough-ch0                Pass input ch_01 directly to master_L (RTL test)\n"
                 "  --cb-core <id>                   Pin JACK RT callback to CPU core (default: 2)\n"
                 "  --worker-core <id>               Pin RT worker to CPU core (default: 3)\n"
                 "  --worker-prio <prio>             RT worker SCHED_FIFO priority (default: 70)\n"
                 "  --io-core <id>                   Pin main/RF64 I/O thread to CPU core (default: 0)\n"
                 "  --osc-port <port>                Enable liblo OSC UDP server (default: 0=off)\n"
                 "  --control-sock <path>            Enable binary AF_UNIX control socket\n"
                 "  --meter-shm <name>               Enable POSIX SHM SeqLock metering (/name)\n"
                 "  --sandbox-bin <path>             Path to olms-plugin-sandbox binary\n"
                 "  --attach-lv2 <c:i:uri>           Attach in-process LV2 plugin (CONFIG mode)\n"
                 "  --attach-clap <c:i:path>         Attach in-process CLAP plugin (CONFIG mode)\n"
                 "  --attach-sandbox-clap <c:i:m:p>  Attach sandboxed CLAP (m=0 sync, m=1 +1blk)\n"
                 "  --net-inserts <0..8>             Register P3-01 DSP Farm network insert pairs\n"
                 "  --slave-taps <0..48>             Register Pre-DSP upstream tap ports (ch_XX_tap)\n"
                 "  --no-mlock                       Skip mlockall (for unprivileged CI)\n",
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
    uint8_t tier_channels = 48;
    uint32_t max_block = 0; // 0 = auto (256 JACK, 64 dummy)
    bool auto_connect = false;
    bool start_muted = false;
    uint32_t net_inserts = 0;
    uint32_t slave_taps = 0;
    int cb_core = 2;
    int worker_core = 3;
    int worker_prio = 70;
    int io_core = 0;
    uint16_t osc_port = 0;
    std::string control_sock;
    std::string meter_shm;
    std::string sandbox_bin = dirname_of(argv[0]) + "/olms-plugin-sandbox";
    std::vector<CliAttachSpec> attach_specs;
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
        } else if (std::strcmp(a, "--tier") == 0 && i + 1 < argc) {
            const int t = std::atoi(argv[++i]);
            if (t != 8 && t != 16 && t != 24 && t != 32 && t != 40 && t != 48) {
                std::fprintf(stderr, "ERROR: invalid --tier %d (expected 8|16|24|32|40|48)\n", t);
                return 2;
            }
            tier_channels = static_cast<uint8_t>(t);
        } else if (std::strcmp(a, "--max-block") == 0 && i + 1 < argc) {
            const int mb = std::atoi(argv[++i]);
            if (mb < 16 || mb > 256) {
                std::fprintf(stderr, "ERROR: invalid --max-block %d (expected 16..256)\n", mb);
                return 2;
            }
            max_block = static_cast<uint32_t>(mb);
        } else if (std::strcmp(a, "--auto-connect") == 0) {
            auto_connect = true;
        } else if (std::strcmp(a, "--start-muted") == 0) {
            start_muted = true;
        } else if (std::strcmp(a, "--mode") == 0 && i + 1 < argc) {
            const char* m = argv[++i];
            init_mode = (std::strcmp(m, "config") == 0) ? olms::control::EngineMode::CONFIG
                                                        : olms::control::EngineMode::SHOW;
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
        } else if (std::strcmp(a, "--osc-port") == 0 && i + 1 < argc) {
            osc_port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (std::strcmp(a, "--control-sock") == 0 && i + 1 < argc) {
            control_sock = argv[++i];
        } else if (std::strcmp(a, "--meter-shm") == 0 && i + 1 < argc) {
            meter_shm = argv[++i];
        } else if (std::strcmp(a, "--sandbox-bin") == 0 && i + 1 < argc) {
            sandbox_bin = argv[++i];
        } else if (std::strcmp(a, "--attach-lv2") == 0 && i + 1 < argc) {
            CliAttachSpec s{};
            if (!parse_attach_spec(argv[++i], olms::plugins::PluginFormat::LV2, false, s)) {
                std::fprintf(stderr, "ERROR: invalid --attach-lv2 spec\n");
                return 2;
            }
            attach_specs.push_back(std::move(s));
        } else if (std::strcmp(a, "--attach-clap") == 0 && i + 1 < argc) {
            CliAttachSpec s{};
            if (!parse_attach_spec(argv[++i], olms::plugins::PluginFormat::CLAP, false, s)) {
                std::fprintf(stderr, "ERROR: invalid --attach-clap spec\n");
                return 2;
            }
            attach_specs.push_back(std::move(s));
        } else if (std::strcmp(a, "--attach-sandbox-clap") == 0 && i + 1 < argc) {
            CliAttachSpec s{};
            if (!parse_attach_spec(argv[++i], olms::plugins::PluginFormat::CLAP, true, s)) {
                std::fprintf(stderr, "ERROR: invalid --attach-sandbox-clap spec\n");
                return 2;
            }
            attach_specs.push_back(std::move(s));
        } else if (std::strcmp(a, "--net-inserts") == 0 && i + 1 < argc) {
            const int ni = std::atoi(argv[++i]);
            if (ni < 0 || ni > 8) {
                std::fprintf(stderr, "ERROR: invalid --net-inserts %d (expected 0..8)\n", ni);
                return 2;
            }
            net_inserts = static_cast<uint32_t>(ni);
        } else if (std::strcmp(a, "--slave-taps") == 0 && i + 1 < argc) {
            const int st = std::atoi(argv[++i]);
            if (st < 0 || st > 48) {
                std::fprintf(stderr, "ERROR: invalid --slave-taps %d (expected 0..48)\n", st);
                return 2;
            }
            slave_taps = static_cast<uint32_t>(st);
        } else if (std::strcmp(a, "--no-mlock") == 0) {
            mlock_enabled = false;
        } else if (std::strcmp(a, "--help") == 0 || std::strcmp(a, "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", a);
            print_usage(argv[0]);
            return 2;
        }
    }

    olms::rt::install_crash_handler("olms-engine");
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    // Pin main/housekeeping thread to Core 0 (never Core 1 IRQ or Core 2/3 RT).
    olms::rt::pin_thread_to_core(io_core);

    olms::graph::EngineConfig cfg{};
    cfg.sample_rate = 48000;
    cfg.max_block = (max_block > 0) ? max_block : (use_jack ? 256u : 64u);
    cfg.dual_core = dual_core;
    cfg.worker_core = worker_core;
    cfg.worker_fifo_prio = worker_prio;
    cfg.io_core = io_core;
    cfg.passthrough_ch0 = passthrough_ch0;
    cfg.initial_mode = init_mode;
    cfg.initial_tier_channels = tier_channels;
    cfg.start_muted = start_muted;

    olms::graph::MixerEngine engine;
    if (!engine.init(cfg)) {
        std::fprintf(stderr, "ERROR: MixerEngine::init() failed\n");
        return 1;
    }

    olms::control::ShmMeterBridge shm_meters;
    if (!meter_shm.empty()) {
        if (!shm_meters.open_writer(meter_shm, cfg.sample_rate)) {
            std::fprintf(stderr, "ERROR: failed to open SHM meter bridge %s\n", meter_shm.c_str());
            return 1;
        }
        engine.set_shm_meter_bridge(&shm_meters);
    }

    olms::control::InsertManager insert_mgr(engine, cfg.sample_rate, cfg.max_block);
    insert_mgr.set_sandbox_bin(sandbox_bin);

    for (const auto& s : attach_specs) {
        olms::dsp::InsertPointId iid{};
        if (!olms::control::InsertManager::parse_insert_code(s.code, iid)) {
            std::fprintf(stderr, "ERROR: unknown insert code %s\n", s.code.c_str());
            return 2;
        }
        olms::control::InsertAttachRequest req{};
        req.id = iid;
        req.index = s.index;
        req.format = s.format;
        req.sandboxed = s.sandboxed;
        req.sandbox_mode = s.sandbox_mode;
        req.path_or_uri = s.target;
        const auto rc = insert_mgr.attach(req);
        if (rc != olms::control::ErrorCode::Ok) {
            std::fprintf(stderr, "ERROR: attach %s:%u -> %s failed (code=%u)\n",
                         s.code.c_str(), s.index, s.target.c_str(), static_cast<unsigned>(rc));
            return 1;
        }
    }

    olms::control::ControlHubServer ctrl_server(engine, insert_mgr);
    if (osc_port > 0 || !control_sock.empty()) {
        olms::control::ControlServerConfig ccfg{};
        ccfg.osc_port = osc_port;
        ccfg.unix_sock_path = control_sock;
        ccfg.meter_hz = 20;
        ccfg.core_id = io_core;
        if (!ctrl_server.start(ccfg)) {
            std::fprintf(stderr, "ERROR: failed to start ControlHubServer\n");
            return 1;
        }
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
        olms::backend::JackBackend jack(server_name, duration_sec, scene_churn, cb_core, io_core, auto_connect, net_inserts, slave_taps);
        ok = jack.run(engine, g_stop, stats);
    } else {
        olms::backend::DummyBackend dummy(cfg.sample_rate, cfg.max_block, num_blocks);
        ok = dummy.run(engine, g_stop, stats);
    }

    const uint64_t td0 = g_stop_ts_ns.load(std::memory_order_acquire);
    const uint64_t teardown_start = (td0 > 0) ? td0 : olms::rt::monotonic_ns();
    ctrl_server.stop();
    const uint32_t osc_msgs = ctrl_server.osc_msgs_handled();
    const uint32_t ctrl_msgs = ctrl_server.ctrl_msgs_handled();
    const uint32_t attached_inserts = insert_mgr.attached_count();
    const uint64_t sbx_faults = insert_mgr.total_sandbox_faults();
    const uint64_t sbx_restarts = insert_mgr.total_sandbox_restarts();
    insert_mgr.detach_all();
    engine.set_shm_meter_bridge(nullptr);
    shm_meters.close();
    if (!vsc_path.empty()) engine.close_vsc();
    if (!record_path.empty()) engine.stop_recording();
    engine.stop_workers();
    const double teardown_ms = static_cast<double>(olms::rt::monotonic_ns() - teardown_start) / 1e6;

    const auto wi = engine.worker_info();
    const char* cb_pol = (stats.cb_policy == SCHED_FIFO) ? "FF" : (stats.cb_policy == SCHED_RR ? "RR" : "TS");
    const char* wk_pol = (wi.policy == SCHED_FIFO) ? "FF" : (wi.policy == SCHED_RR ? "RR" : "TS");

    std::fprintf(stdout,
                 "\n=== OLMS-ENGINE GATE 3 SUMMARY ===\n"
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
                 "attached_inserts:       %u\n"
                 "sandbox_faults:         %llu\n"
                 "sandbox_restarts:       %llu\n"
                 "osc_msgs_handled:       %u\n"
                 "ctrl_msgs_handled:      %u\n"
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
                 attached_inserts,
                 static_cast<unsigned long long>(sbx_faults),
                 static_cast<unsigned long long>(sbx_restarts),
                 osc_msgs,
                 ctrl_msgs,
                 teardown_ms,
                 ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}

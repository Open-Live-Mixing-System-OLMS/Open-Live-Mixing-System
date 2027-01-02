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

// Lean headless --dsp-node remote insert worker (P3-01 / ADR-014 / ADR-015).
// Zero Ardour, zero 48ch mixer graph, zero USB audio. Exposes N stereo insert
// pairs (slot_1_{in,out}_{L,R} .. slot_N_{in,out}_{L,R}) over JACK2 NetJACK2
// and hosts optional CLAP / LV2 / sandboxed plugins per slot.

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <jack/jack.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include "plugins/clap_host.hpp"
#include "plugins/lv2_host.hpp"
#include "rt/rt_utils.hpp"
#include "sandbox/sandbox_host.hpp"

namespace {

constexpr uint32_t kMaxSlots = 8;

std::atomic<bool> g_stop{false};

void handle_signal(int) noexcept {
    g_stop.store(true, std::memory_order_release);
}

enum class SlotKind : uint8_t {
    Bypass = 0,
    ClapInProcess = 1,
    Lv2InProcess = 2,
    ClapSandbox = 3,
};

struct AttachSpec {
    uint32_t slot{0}; // 0-based
    SlotKind kind{SlotKind::Bypass};
    olms::sandbox::SandboxMode sbx_mode{olms::sandbox::SandboxMode::ZeroBlockSync};
    std::string target;
};

struct SlotState {
    SlotKind kind{SlotKind::Bypass};
    std::unique_ptr<olms::plugins::ClapHost> clap;
    std::unique_ptr<olms::plugins::Lv2Host> lv2;
    std::unique_ptr<olms::sandbox::SandboxHost> sandbox;
    jack_port_t* in_l{nullptr};
    jack_port_t* in_r{nullptr};
    jack_port_t* out_l{nullptr};
    jack_port_t* out_r{nullptr};
    std::string target;
};

struct DspNodeApp {
    uint32_t num_slots{4};
    int cb_core_target{2};
    SlotState slots[kMaxSlots]{};

    std::atomic<bool> first_rt_init{false};
    std::atomic<bool> server_gone{false};
    std::atomic<uint64_t> blocks{0};
    std::atomic<uint64_t> xruns{0};
    std::atomic<uint64_t> max_cb_ns{0};
    std::atomic<int> cb_core{-1};
    std::atomic<int> cb_prio{0};
};

int xrun_cb(void* arg) noexcept {
    auto* app = static_cast<DspNodeApp*>(arg);
    app->xruns.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

void shutdown_cb(void* arg) noexcept {
    auto* app = static_cast<DspNodeApp*>(arg);
    app->server_gone.store(true, std::memory_order_release);
}

int process_cb(jack_nframes_t nframes, void* arg) noexcept {
    auto* app = static_cast<DspNodeApp*>(arg);
    if (!app->first_rt_init.load(std::memory_order_relaxed)) {
        olms::rt::enable_ftz_daz();
        olms::rt::prefault_stack_64kb();
        if (app->cb_core_target >= 0) {
            olms::rt::pin_thread_to_core(app->cb_core_target);
        }
        app->cb_core.store(sched_getcpu(), std::memory_order_relaxed);
        int policy = 0;
        sched_param sp{};
        if (pthread_getschedparam(pthread_self(), &policy, &sp) == 0) {
            app->cb_prio.store(sp.sched_priority, std::memory_order_relaxed);
        }
        app->first_rt_init.store(true, std::memory_order_release);
    }

    const uint64_t t0 = olms::rt::monotonic_ns();
    for (uint32_t s = 0; s < app->num_slots; ++s) {
        SlotState& st = app->slots[s];
        const auto* in_l = static_cast<const float*>(jack_port_get_buffer(st.in_l, nframes));
        const auto* in_r = static_cast<const float*>(jack_port_get_buffer(st.in_r, nframes));
        auto* out_l = static_cast<float*>(jack_port_get_buffer(st.out_l, nframes));
        auto* out_r = static_cast<float*>(jack_port_get_buffer(st.out_r, nframes));
        if (!in_l || !in_r || !out_l || !out_r) continue;

        if (out_l != in_l) std::memcpy(out_l, in_l, nframes * sizeof(float));
        if (out_r != in_r) std::memcpy(out_r, in_r, nframes * sizeof(float));

        switch (st.kind) {
            case SlotKind::ClapInProcess:
                if (st.clap && st.clap->is_loaded()) {
                    st.clap->process_stereo(out_l, out_r, nframes);
                }
                break;
            case SlotKind::Lv2InProcess:
                if (st.lv2 && st.lv2->is_loaded()) {
                    st.lv2->process_stereo(out_l, out_r, nframes);
                }
                break;
            case SlotKind::ClapSandbox:
                if (st.sandbox && st.sandbox->is_running()) {
                    st.sandbox->process_stereo(out_l, out_r, nframes);
                }
                break;
            case SlotKind::Bypass:
            default:
                break;
        }
    }
    const uint64_t dt = olms::rt::monotonic_ns() - t0;
    app->blocks.fetch_add(1, std::memory_order_relaxed);
    uint64_t cur_max = app->max_cb_ns.load(std::memory_order_relaxed);
    while (dt > cur_max &&
           !app->max_cb_ns.compare_exchange_weak(cur_max, dt, std::memory_order_relaxed)) {}
    return 0;
}

std::string dirname_of(const char* path) {
    if (!path) return ".";
    std::string s(path);
    const size_t pos = s.rfind('/');
    return (pos == std::string::npos) ? std::string(".") : s.substr(0, pos);
}

bool parse_slot_spec(const std::string& raw, SlotKind kind, AttachSpec& out) {
    const size_t p1 = raw.find(':');
    if (p1 == std::string::npos) return false;
    const int idx1 = std::atoi(raw.substr(0, p1).c_str());
    if (idx1 < 1 || idx1 > static_cast<int>(kMaxSlots)) return false;
    out.slot = static_cast<uint32_t>(idx1 - 1);
    out.kind = kind;
    if (kind == SlotKind::ClapSandbox) {
        const size_t p2 = raw.find(':', p1 + 1);
        if (p2 == std::string::npos) return false;
        const int mode = std::atoi(raw.substr(p1 + 1, p2 - p1 - 1).c_str());
        out.sbx_mode = (mode == 1) ? olms::sandbox::SandboxMode::OneBlockDoubleBuf
                                   : olms::sandbox::SandboxMode::ZeroBlockSync;
        out.target = raw.substr(p2 + 1);
    } else {
        out.target = raw.substr(p1 + 1);
    }
    return !out.target.empty();
}

void write_status_json(const std::string& path,
                       const DspNodeApp& app,
                       jack_client_t* client,
                       uint32_t sr,
                       uint32_t bs,
                       bool ready) noexcept {
    if (path.empty()) return;
    const std::string tmp = path + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "w");
    if (!f) return;
    const double cpu_load = client ? static_cast<double>(jack_cpu_load(client)) : 0.0;
    const double max_us = static_cast<double>(app.max_cb_ns.load(std::memory_order_relaxed)) / 1000.0;
    std::fprintf(f,
                 "{\n"
                 "  \"role\": \"dsp-node\",\n"
                 "  \"ready\": %s,\n"
                 "  \"slots\": %u,\n"
                 "  \"sample_rate\": %u,\n"
                 "  \"buffer_size\": %u,\n"
                 "  \"blocks\": %llu,\n"
                 "  \"xruns\": %llu,\n"
                 "  \"cpu_load_pct\": %.2f,\n"
                 "  \"max_cb_us\": %.2f,\n"
                 "  \"cb_core\": %d,\n"
                 "  \"cb_prio\": %d,\n"
                 "  \"rss_mb\": %.2f\n"
                 "}\n",
                 ready ? "true" : "false",
                 app.num_slots,
                 sr,
                 bs,
                 static_cast<unsigned long long>(app.blocks.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(app.xruns.load(std::memory_order_relaxed)),
                 cpu_load,
                 max_us,
                 app.cb_core.load(std::memory_order_relaxed),
                 app.cb_prio.load(std::memory_order_relaxed),
                 olms::rt::read_rss_mb());
    std::fclose(f);
    std::rename(tmp.c_str(), path.c_str());
}

void print_usage(const char* argv0) {
    std::fprintf(stderr,
                 "Usage: %s [options]\n"
                 "  --server <name>                  JACK server name (default: olms)\n"
                 "  --client-name <name>             JACK client name (default: olms-dsp-node)\n"
                 "  --slots <1..8>                   Stereo insert slot pairs (default: 4)\n"
                 "  --cb-core <id>                   Pin JACK RT callback to CPU core (default: 2)\n"
                 "  --io-core <id>                   Pin main housekeeping thread to core (default: 0)\n"
                 "  --status-file <path>             Write 1 Hz JSON telemetry (default: /run/olms/dsp-node.json)\n"
                 "  --sandbox-bin <path>             Path to olms-plugin-sandbox binary\n"
                 "  --attach-clap <slot:path>        Attach in-process CLAP plugin (slot 1..8)\n"
                 "  --attach-lv2 <slot:uri>          Attach in-process LV2 plugin (slot 1..8)\n"
                 "  --attach-sandbox-clap <s:m:path> Attach sandboxed CLAP (m=0 sync, m=1 +1blk)\n"
                 "  --auto-connect                   Connect slots to system:capture/playback ports\n"
                 "  --duration <sec>                 Run duration (default: 0 = until SIGTERM)\n"
                 "  --no-mlock                       Skip mlockall (for unprivileged CI)\n",
                 argv0);
}

} // namespace

int main(int argc, char** argv) {
    std::string server_name = "olms";
    std::string client_name = "olms-dsp-node";
    uint32_t num_slots = 4;
    int cb_core = 2;
    int io_core = 0;
    std::string status_file = "/run/olms/dsp-node.json";
    std::string sandbox_bin = dirname_of(argv[0]) + "/olms-plugin-sandbox";
    std::vector<AttachSpec> specs;
    bool auto_connect = false;
    bool mlock_enabled = true;
    uint32_t duration_sec = 0;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (std::strcmp(a, "--server") == 0 && i + 1 < argc) {
            server_name = argv[++i];
        } else if (std::strcmp(a, "--client-name") == 0 && i + 1 < argc) {
            client_name = argv[++i];
        } else if (std::strcmp(a, "--slots") == 0 && i + 1 < argc) {
            const int s = std::atoi(argv[++i]);
            if (s < 1 || s > static_cast<int>(kMaxSlots)) {
                std::fprintf(stderr, "ERROR: --slots must be 1..%u\n", kMaxSlots);
                return 2;
            }
            num_slots = static_cast<uint32_t>(s);
        } else if (std::strcmp(a, "--cb-core") == 0 && i + 1 < argc) {
            cb_core = std::atoi(argv[++i]);
        } else if (std::strcmp(a, "--io-core") == 0 && i + 1 < argc) {
            io_core = std::atoi(argv[++i]);
        } else if (std::strcmp(a, "--status-file") == 0 && i + 1 < argc) {
            status_file = argv[++i];
        } else if (std::strcmp(a, "--sandbox-bin") == 0 && i + 1 < argc) {
            sandbox_bin = argv[++i];
        } else if (std::strcmp(a, "--attach-clap") == 0 && i + 1 < argc) {
            AttachSpec sp{};
            if (!parse_slot_spec(argv[++i], SlotKind::ClapInProcess, sp)) {
                std::fprintf(stderr, "ERROR: invalid --attach-clap spec\n");
                return 2;
            }
            specs.push_back(std::move(sp));
        } else if (std::strcmp(a, "--attach-lv2") == 0 && i + 1 < argc) {
            AttachSpec sp{};
            if (!parse_slot_spec(argv[++i], SlotKind::Lv2InProcess, sp)) {
                std::fprintf(stderr, "ERROR: invalid --attach-lv2 spec\n");
                return 2;
            }
            specs.push_back(std::move(sp));
        } else if (std::strcmp(a, "--attach-sandbox-clap") == 0 && i + 1 < argc) {
            AttachSpec sp{};
            if (!parse_slot_spec(argv[++i], SlotKind::ClapSandbox, sp)) {
                std::fprintf(stderr, "ERROR: invalid --attach-sandbox-clap spec\n");
                return 2;
            }
            specs.push_back(std::move(sp));
        } else if (std::strcmp(a, "--auto-connect") == 0) {
            auto_connect = true;
        } else if (std::strcmp(a, "--duration") == 0 && i + 1 < argc) {
            duration_sec = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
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

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    if (io_core >= 0) {
        olms::rt::pin_thread_to_core(io_core);
    }

    DspNodeApp app{};
    app.num_slots = num_slots;
    app.cb_core_target = cb_core;

    jack_status_t status = static_cast<jack_status_t>(0);
    const jack_options_t opts = static_cast<jack_options_t>(JackNoStartServer | JackServerName);
    jack_client_t* client = jack_client_open(client_name.c_str(), opts, &status, server_name.c_str());
    if (!client) {
        std::fprintf(stderr, "ERROR: jack_client_open('%s', server='%s') failed (0x%x)\n",
                     client_name.c_str(), server_name.c_str(), static_cast<unsigned>(status));
        return 1;
    }

    const uint32_t sr = jack_get_sample_rate(client);
    const uint32_t bs = jack_get_buffer_size(client);

    for (uint32_t s = 0; s < num_slots; ++s) {
        char n[32];
        std::snprintf(n, sizeof(n), "slot_%u_in_L", s + 1);
        app.slots[s].in_l = jack_port_register(client, n, JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
        std::snprintf(n, sizeof(n), "slot_%u_in_R", s + 1);
        app.slots[s].in_r = jack_port_register(client, n, JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
        std::snprintf(n, sizeof(n), "slot_%u_out_L", s + 1);
        app.slots[s].out_l = jack_port_register(client, n, JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        std::snprintf(n, sizeof(n), "slot_%u_out_R", s + 1);
        app.slots[s].out_r = jack_port_register(client, n, JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        if (!app.slots[s].in_l || !app.slots[s].in_r || !app.slots[s].out_l || !app.slots[s].out_r) {
            std::fprintf(stderr, "ERROR: failed registering JACK ports for slot %u\n", s + 1);
            jack_client_close(client);
            return 1;
        }
    }

    // Load optional plugins before jack_activate (strictly off-RT)
    for (const auto& sp : specs) {
        if (sp.slot >= num_slots) {
            std::fprintf(stderr, "ERROR: plugin slot %u exceeds --slots %u\n", sp.slot + 1, num_slots);
            jack_client_close(client);
            return 2;
        }
        SlotState& st = app.slots[sp.slot];
        if (sp.kind == SlotKind::ClapInProcess) {
            auto host = std::make_unique<olms::plugins::ClapHost>();
            if (!host->load(sp.target, 0, static_cast<double>(sr), bs, olms::plugins::ChannelWidth::Stereo)) {
                std::fprintf(stderr, "ERROR: CLAP load failed slot=%u path=%s\n", sp.slot + 1, sp.target.c_str());
                jack_client_close(client);
                return 1;
            }
            st.clap = std::move(host);
        } else if (sp.kind == SlotKind::Lv2InProcess) {
            auto host = std::make_unique<olms::plugins::Lv2Host>();
            if (!host->load(sp.target, static_cast<double>(sr), bs, olms::plugins::ChannelWidth::Stereo)) {
                std::fprintf(stderr, "ERROR: LV2 load failed slot=%u uri=%s\n", sp.slot + 1, sp.target.c_str());
                jack_client_close(client);
                return 1;
            }
            st.lv2 = std::move(host);
        } else if (sp.kind == SlotKind::ClapSandbox) {
            auto host = std::make_unique<olms::sandbox::SandboxHost>();
            olms::sandbox::SandboxConfig scfg{};
            scfg.sandbox_bin = sandbox_bin;
            scfg.path_or_uri = sp.target;
            scfg.width = olms::plugins::ChannelWidth::Stereo;
            scfg.format = olms::plugins::PluginFormat::CLAP;
            scfg.sample_rate = static_cast<double>(sr);
            scfg.max_block = bs;
            scfg.mode = sp.sbx_mode;
            if (!host->start(scfg)) {
                std::fprintf(stderr, "ERROR: sandbox start failed slot=%u path=%s\n", sp.slot + 1, sp.target.c_str());
                jack_client_close(client);
                return 1;
            }
            st.sandbox = std::move(host);
        }
        st.kind = sp.kind;
        st.target = sp.target;
    }

    if (mlock_enabled && !olms::rt::lock_and_prefault_memory(true)) {
        std::fprintf(stderr, "WARN: mlockall failed (continuing without memory lock)\n");
    }

    jack_set_process_callback(client, &process_cb, &app);
    jack_set_xrun_callback(client, &xrun_cb, &app);
    jack_on_shutdown(client, &shutdown_cb, &app);

    if (jack_activate(client) != 0) {
        std::fprintf(stderr, "ERROR: jack_activate failed\n");
        jack_client_close(client);
        return 1;
    }

    if (auto_connect) {
        const char** phys_cap = jack_get_ports(client, nullptr, JACK_DEFAULT_AUDIO_TYPE,
                                               JackPortIsOutput | JackPortIsPhysical);
        const char** phys_play = jack_get_ports(client, nullptr, JACK_DEFAULT_AUDIO_TYPE,
                                                JackPortIsInput | JackPortIsPhysical);
        if (phys_cap) {
            for (uint32_t s = 0; s < num_slots; ++s) {
                const uint32_t i_l = s * 2;
                const uint32_t i_r = s * 2 + 1;
                if (!phys_cap[i_l] || !phys_cap[i_r]) break;
                jack_connect(client, phys_cap[i_l], jack_port_name(app.slots[s].in_l));
                jack_connect(client, phys_cap[i_r], jack_port_name(app.slots[s].in_r));
            }
            jack_free(phys_cap);
        }
        if (phys_play) {
            for (uint32_t s = 0; s < num_slots; ++s) {
                const uint32_t i_l = s * 2;
                const uint32_t i_r = s * 2 + 1;
                if (!phys_play[i_l] || !phys_play[i_r]) break;
                jack_connect(client, jack_port_name(app.slots[s].out_l), phys_play[i_l]);
                jack_connect(client, jack_port_name(app.slots[s].out_r), phys_play[i_r]);
            }
            jack_free(phys_play);
        }
    }

    std::fprintf(stdout,
                 "olms-dsp-node READY: server=%s client=%s sr=%u bs=%u slots=%u cb_core=%d\n",
                 server_name.c_str(), client_name.c_str(), sr, bs, num_slots, cb_core);
    std::fflush(stdout);

    const uint64_t start_ns = olms::rt::monotonic_ns();
    uint64_t last_status_ns = 0;
    while (!g_stop.load(std::memory_order_acquire) &&
           !app.server_gone.load(std::memory_order_acquire)) {
        const uint64_t now = olms::rt::monotonic_ns();
        if (duration_sec > 0 && now - start_ns >= static_cast<uint64_t>(duration_sec) * 1000000000ULL) {
            break;
        }
        if (now - last_status_ns >= 1000000000ULL) {
            write_status_json(status_file, app, client, sr, bs, true);
            last_status_ns = now;
        }
        ::usleep(20000);
    }

    write_status_json(status_file, app, client, sr, bs, false);
    jack_deactivate(client);
    jack_client_close(client);
    for (uint32_t s = 0; s < num_slots; ++s) {
        if (app.slots[s].sandbox) app.slots[s].sandbox->stop();
        if (app.slots[s].clap) app.slots[s].clap->unload();
        if (app.slots[s].lv2) app.slots[s].lv2->unload();
    }
    std::fprintf(stdout, "olms-dsp-node stopped cleanly (blocks=%llu xruns=%llu max_cb_us=%.2f)\n",
                 static_cast<unsigned long long>(app.blocks.load()),
                 static_cast<unsigned long long>(app.xruns.load()),
                 static_cast<double>(app.max_cb_ns.load()) / 1000.0);
    return 0;
}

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

// Dual-role headless RT plugin host worker (P3-01 / ADR-014 / ADR-015):
//   - --mode dsp-node    : Lean OLMS DSP Farm remote insert worker (48 kHz, NetJACK2)
//   - --mode plugin-rack : Standalone OLMS Live Rack for 3rd-party consoles
//                          (auto-follows 44.1 / 48 / 88.2 / 96 kHz, bit-perfect,
//                           1..32 stereo slots, Peak Headroom Meter, Core 0 OSC/MIDI-PC)

#include <atomic>
#include <cctype>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <dirent.h>
#include <jack/jack.h>
#include <lo/lo.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include "dsp/rack_headroom.hpp"
#include "dsp/rack_slot_io.hpp"
#include "plugins/clap_host.hpp"
#include "plugins/lv2_host.hpp"
#include "rt/crash_handler.hpp"
#include "rt/rt_utils.hpp"
#include "sandbox/sandbox_host.hpp"

namespace {

constexpr uint32_t kMaxSlots = 32;
constexpr size_t kHistSize = 256;

std::atomic<bool> g_stop{false};

void handle_signal(int) noexcept {
    g_stop.store(true, std::memory_order_release);
}

enum class RunMode : uint8_t {
    DspNode = 0,
    PluginRack = 1,
};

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
    std::atomic<bool> bypass{false};
    std::unique_ptr<olms::plugins::ClapHost> clap;
    std::unique_ptr<olms::plugins::Lv2Host> lv2;
    std::unique_ptr<olms::sandbox::SandboxHost> sandbox;
    jack_port_t* in_l{nullptr};
    jack_port_t* in_r{nullptr};
    jack_port_t* out_l{nullptr};
    jack_port_t* out_r{nullptr};
    std::atomic<uint64_t> last_ns{0};
    std::atomic<uint64_t> max_ns{0};
    std::atomic<uint32_t> latency_samples{0};
    olms::dsp::SlotIoDsp io_dsp{};
    uint8_t pdc_group{0};
    std::string target;
    olms::sandbox::SandboxMode sbx_mode{olms::sandbox::SandboxMode::ZeroBlockSync};
};

struct DspNodeApp {
    RunMode mode{RunMode::DspNode};
    uint32_t num_slots{4};
    int cb_core_target{2};
    double cpu_ceiling_pct{70.0};
    std::string state_dir{"/var/lib/olms/rack"};
    std::string sandbox_bin{};
    SlotState slots[kMaxSlots]{};

    std::atomic<bool> first_rt_init{false};
    std::atomic<bool> server_gone{false};
    std::atomic<bool> reloading{false};
    std::atomic<uint32_t> pending_sr{0};
    std::atomic<uint32_t> pending_bs{0};

    std::atomic<uint64_t> blocks{0};
    std::atomic<uint64_t> xruns{0};
    std::atomic<uint64_t> max_cb_ns{0};
    std::atomic<uint64_t> hist_ns[kHistSize]{};
    std::atomic<uint32_t> hist_idx{0};
    std::atomic<uint32_t> hist_count{0};
    std::atomic<int> cb_core{-1};
    std::atomic<int> cb_prio{0};
    std::atomic<uint64_t> sr_changes{0};
    std::atomic<uint64_t> scene_recalls{0};
    std::atomic<uint32_t> last_midi_pc{0};
    std::string active_scene{};
};

const char* slot_kind_str(SlotKind k) noexcept {
    switch (k) {
        case SlotKind::ClapInProcess: return "clap";
        case SlotKind::Lv2InProcess: return "lv2";
        case SlotKind::ClapSandbox: return "clap-sandbox";
        default: return "bypass";
    }
}

int xrun_cb(void* arg) noexcept {
    auto* app = static_cast<DspNodeApp*>(arg);
    app->xruns.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

void shutdown_cb(void* arg) noexcept {
    auto* app = static_cast<DspNodeApp*>(arg);
    app->server_gone.store(true, std::memory_order_release);
}

int srate_cb(jack_nframes_t nframes, void* arg) noexcept {
    auto* app = static_cast<DspNodeApp*>(arg);
    app->pending_sr.store(static_cast<uint32_t>(nframes), std::memory_order_release);
    return 0;
}

int bufsize_cb(jack_nframes_t nframes, void* arg) noexcept {
    auto* app = static_cast<DspNodeApp*>(arg);
    app->pending_bs.store(static_cast<uint32_t>(nframes), std::memory_order_release);
    return 0;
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
    const bool is_reloading = app->reloading.load(std::memory_order_acquire);

    for (uint32_t s = 0; s < app->num_slots; ++s) {
        SlotState& st = app->slots[s];
        const auto* in_l = static_cast<const float*>(jack_port_get_buffer(st.in_l, nframes));
        const auto* in_r = static_cast<const float*>(jack_port_get_buffer(st.in_r, nframes));
        auto* out_l = static_cast<float*>(jack_port_get_buffer(st.out_l, nframes));
        auto* out_r = static_cast<float*>(jack_port_get_buffer(st.out_r, nframes));
        if (!in_l || !in_r || !out_l || !out_r) continue;

        if (out_l != in_l) std::memcpy(out_l, in_l, nframes * sizeof(float));
        if (out_r != in_r) std::memcpy(out_r, in_r, nframes * sizeof(float));

        if (is_reloading || st.bypass.load(std::memory_order_relaxed)) {
            st.last_ns.store(0, std::memory_order_relaxed);
            continue;
        }

        const uint64_t s0 = olms::rt::monotonic_ns();
        st.io_dsp.process_input(out_l, out_r, nframes);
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
        st.io_dsp.process_output_and_pdc(out_l, out_r, nframes);
        const uint64_t sdt = olms::rt::monotonic_ns() - s0;
        st.last_ns.store(sdt, std::memory_order_relaxed);
        uint64_t smax = st.max_ns.load(std::memory_order_relaxed);
        while (sdt > smax &&
               !st.max_ns.compare_exchange_weak(smax, sdt, std::memory_order_relaxed)) {}
    }

    const uint64_t dt = olms::rt::monotonic_ns() - t0;
    const uint32_t hi = app->hist_idx.fetch_add(1, std::memory_order_relaxed) % kHistSize;
    app->hist_ns[hi].store(dt, std::memory_order_relaxed);
    const uint32_t hc = app->hist_count.load(std::memory_order_relaxed);
    if (hc < kHistSize) {
        app->hist_count.store(hc + 1, std::memory_order_relaxed);
    }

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

bool parse_host_port(const std::string& spec, std::string& host, std::string& port) {
    const size_t col = spec.rfind(':');
    if (col == std::string::npos || col == 0 || col + 1 >= spec.size()) return false;
    host = spec.substr(0, col);
    port = spec.substr(col + 1);
    return true;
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

bool load_slot_plugin(SlotState& st,
                      uint32_t slot_idx,
                      SlotKind kind,
                      const std::string& target,
                      olms::sandbox::SandboxMode sbx_mode,
                      const std::string& sandbox_bin,
                      uint32_t sr,
                      uint32_t bs) noexcept {
    if (kind == SlotKind::ClapInProcess) {
        auto host = std::make_unique<olms::plugins::ClapHost>();
        if (!host->load(target, 0, static_cast<double>(sr), bs, olms::plugins::ChannelWidth::Stereo)) {
            std::fprintf(stderr, "ERROR: CLAP load failed slot=%u path=%s\n", slot_idx + 1, target.c_str());
            return false;
        }
        st.latency_samples.store(host->latency_samples(), std::memory_order_relaxed);
        st.clap = std::move(host);
    } else if (kind == SlotKind::Lv2InProcess) {
        auto host = std::make_unique<olms::plugins::Lv2Host>();
        if (!host->load(target, static_cast<double>(sr), bs, olms::plugins::ChannelWidth::Stereo)) {
            std::fprintf(stderr, "ERROR: LV2 load failed slot=%u uri=%s\n", slot_idx + 1, target.c_str());
            return false;
        }
        st.latency_samples.store(host->latency_samples(), std::memory_order_relaxed);
        st.lv2 = std::move(host);
    } else if (kind == SlotKind::ClapSandbox) {
        auto host = std::make_unique<olms::sandbox::SandboxHost>();
        olms::sandbox::SandboxConfig scfg{};
        scfg.sandbox_bin = sandbox_bin;
        scfg.path_or_uri = target;
        scfg.width = olms::plugins::ChannelWidth::Stereo;
        scfg.format = olms::plugins::PluginFormat::CLAP;
        scfg.sample_rate = static_cast<double>(sr);
        scfg.max_block = bs;
        scfg.mode = sbx_mode;
        if (!host->start(scfg)) {
            std::fprintf(stderr, "ERROR: sandbox start failed slot=%u path=%s\n", slot_idx + 1, target.c_str());
            return false;
        }
        st.latency_samples.store(host->latency_samples(), std::memory_order_relaxed);
        st.sandbox = std::move(host);
    }
    st.kind = kind;
    st.target = target;
    st.sbx_mode = sbx_mode;
    return true;
}

void unload_slot_plugin(SlotState& st) noexcept {
    if (st.sandbox) {
        st.sandbox->stop();
        st.sandbox.reset();
    }
    if (st.clap) {
        st.clap->unload();
        st.clap.reset();
    }
    if (st.lv2) {
        st.lv2->unload();
        st.lv2.reset();
    }
}

void apply_slot_param(DspNodeApp& app, int slot1, int param_id, float value) noexcept {
    if (slot1 < 1 || static_cast<uint32_t>(slot1) > app.num_slots || param_id < 0) return;
    SlotState& st = app.slots[slot1 - 1];
    if (st.kind == SlotKind::ClapInProcess && st.clap) {
        st.clap->set_param(static_cast<uint32_t>(param_id), value);
    } else if (st.kind == SlotKind::Lv2InProcess && st.lv2) {
        st.lv2->set_param(static_cast<uint32_t>(param_id), value);
    } else if (st.kind == SlotKind::ClapSandbox && st.sandbox) {
        st.sandbox->set_param(static_cast<uint32_t>(param_id), value);
    }
}

void read_health_thermal(int& cpu_temp_c, bool& thermal_throttle) noexcept {
    cpu_temp_c = -1;
    thermal_throttle = false;
    FILE* f = std::fopen("/run/olms/health.json", "r");
    if (!f) return;
    char buf[1024]{};
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    if (n == 0) return;
    buf[n] = '\0';
    if (const char* t = std::strstr(buf, "\"cpu_temp_c\"")) {
        if (const char* c = std::strchr(t, ':')) {
            cpu_temp_c = std::atoi(c + 1);
        }
    }
    if (const char* th = std::strstr(buf, "\"thermal_throttle\"")) {
        if (const char* c = std::strchr(th, ':')) {
            while (*c == ':' || *c == ' ' || *c == '\t') ++c;
            thermal_throttle = (std::strncmp(c, "true", 4) == 0);
        }
    }
}

// Tiny dependency-free parser for scene JSON param entries:
//   "params": { "1": { "0": 0.5, "1": 1.0 }, "2": { ... } }
void apply_scene_json_file(DspNodeApp& app, const std::string& path, const std::string& label) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        std::fprintf(stderr, "[rack] scene file not found: %s\n", path.c_str());
        return;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string text = oss.str();

    const size_t ppos = text.find("\"params\"");
    if (ppos == std::string::npos) return;
    size_t i = text.find('{', ppos);
    if (i == std::string::npos) return;
    ++i;

    int depth = 1;
    int cur_slot = -1;
    size_t applied = 0;
    while (i < text.size() && depth > 0) {
        const char ch = text[i];
        if (ch == '{') { ++depth; ++i; continue; }
        if (ch == '}') {
            --depth;
            if (depth == 1) cur_slot = -1;
            ++i;
            continue;
        }
        if (ch == '"') {
            const size_t endq = text.find('"', i + 1);
            if (endq == std::string::npos) break;
            const std::string key = text.substr(i + 1, endq - i - 1);
            i = endq + 1;
            while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
            if (i < text.size() && text[i] == ':') {
                ++i;
                while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
                if (depth == 1 && !key.empty() && std::isdigit(static_cast<unsigned char>(key[0]))) {
                    cur_slot = std::atoi(key.c_str());
                } else if (depth == 2 && cur_slot >= 1 && !key.empty() && std::isdigit(static_cast<unsigned char>(key[0]))) {
                    const int pid = std::atoi(key.c_str());
                    char* endp = nullptr;
                    const float val = std::strtof(text.c_str() + i, &endp);
                    if (endp && endp != text.c_str() + i) {
                        apply_slot_param(app, cur_slot, pid, val);
                        ++applied;
                        i = static_cast<size_t>(endp - text.c_str());
                    }
                }
            }
            continue;
        }
        ++i;
    }
    app.active_scene = label;
    app.scene_recalls.fetch_add(1, std::memory_order_relaxed);
    std::fprintf(stdout, "[rack] recalled scene '%s' (%zu params applied)\n", label.c_str(), applied);
    std::fflush(stdout);
}

void recall_scene_by_name(DspNodeApp& app, const std::string& name) {
    if (name.empty() || name.find('/') != std::string::npos || name.find("..") != std::string::npos) return;
    std::string p = app.state_dir + "/scenes/" + name;
    if (p.size() < 5 || p.substr(p.size() - 5) != ".json") p += ".json";
    apply_scene_json_file(app, p, name);
}

void recall_scene_by_midi_pc(DspNodeApp& app, int program) {
    if (program < 0 || program > 127) return;
    app.last_midi_pc.store(static_cast<uint32_t>(program), std::memory_order_relaxed);
    // Try explicit numeric filenames: pc_0.json, s0.json, 0.json
    const std::string dir = app.state_dir + "/scenes";
    const std::string cands[3] = {
        dir + "/pc_" + std::to_string(program) + ".json",
        dir + "/s" + std::to_string(program) + ".json",
        dir + "/" + std::to_string(program) + ".json",
    };
    for (const auto& c : cands) {
        if (::access(c.c_str(), R_OK) == 0) {
            apply_scene_json_file(app, c, "pc:" + std::to_string(program));
            return;
        }
    }
    // Otherwise scan JSON files matching "program": <N>
    DIR* d = ::opendir(dir.c_str());
    if (!d) return;
    const std::string needle1 = "\"program\":" + std::to_string(program);
    const std::string needle2 = "\"program\": " + std::to_string(program);
    while (dirent* ent = ::readdir(d)) {
        const std::string fn = ent->d_name;
        if (fn.size() < 6 || fn.substr(fn.size() - 5) != ".json") continue;
        const std::string fp = dir + "/" + fn;
        std::ifstream ifs(fp);
        if (!ifs.is_open()) continue;
        std::ostringstream oss;
        oss << ifs.rdbuf();
        const std::string body = oss.str();
        if (body.find(needle1) != std::string::npos || body.find(needle2) != std::string::npos) {
            ::closedir(d);
            apply_scene_json_file(app, fp, "pc:" + std::to_string(program));
            return;
        }
    }
    ::closedir(d);
}

int osc_param_cb(const char*, const char*, lo_arg** argv, int, lo_message, void* user_data) {
    auto* app = static_cast<DspNodeApp*>(user_data);
    apply_slot_param(*app, argv[0]->i, argv[1]->i, argv[2]->f);
    return 0;
}

int osc_bypass_cb(const char*, const char*, lo_arg** argv, int, lo_message, void* user_data) {
    auto* app = static_cast<DspNodeApp*>(user_data);
    const int slot1 = argv[0]->i;
    const int byp = argv[1]->i;
    if (slot1 >= 1 && static_cast<uint32_t>(slot1) <= app->num_slots) {
        app->slots[slot1 - 1].bypass.store(byp != 0, std::memory_order_relaxed);
    }
    return 0;
}

int osc_scene_cb(const char*, const char*, lo_arg** argv, int, lo_message, void* user_data) {
    auto* app = static_cast<DspNodeApp*>(user_data);
    recall_scene_by_name(*app, &argv[0]->s);
    return 0;
}

int osc_midi_pc_cb(const char*, const char*, lo_arg** argv, int, lo_message, void* user_data) {
    auto* app = static_cast<DspNodeApp*>(user_data);
    recall_scene_by_midi_pc(*app, argv[0]->i);
    return 0;
}

int osc_trim_cb(const char*, const char*, lo_arg** argv, int, lo_message, void* user_data) {
    auto* app = static_cast<DspNodeApp*>(user_data);
    const int slot1 = argv[0]->i;
    if (slot1 >= 1 && static_cast<uint32_t>(slot1) <= app->num_slots) {
        app->slots[slot1 - 1].io_dsp.set_in_trim_db(argv[1]->f);
        app->slots[slot1 - 1].io_dsp.set_out_trim_db(argv[2]->f);
    }
    return 0;
}

int osc_polarity_cb(const char*, const char*, lo_arg** argv, int, lo_message, void* user_data) {
    auto* app = static_cast<DspNodeApp*>(user_data);
    const int slot1 = argv[0]->i;
    if (slot1 >= 1 && static_cast<uint32_t>(slot1) <= app->num_slots) {
        app->slots[slot1 - 1].io_dsp.set_polarity_invert(argv[1]->i != 0);
    }
    return 0;
}

int osc_pdc_delay_cb(const char*, const char*, lo_arg** argv, int, lo_message, void* user_data) {
    auto* app = static_cast<DspNodeApp*>(user_data);
    const int slot1 = argv[0]->i;
    const int delay = argv[1]->i;
    if (slot1 >= 1 && static_cast<uint32_t>(slot1) <= app->num_slots && delay >= 0) {
        app->slots[slot1 - 1].io_dsp.set_pdc_delay_samples(static_cast<uint32_t>(delay));
    }
    return 0;
}

void recompute_group_pdc(DspNodeApp& app) noexcept {
    uint32_t lats[kMaxSlots]{};
    uint8_t gids[kMaxSlots]{};
    uint32_t delays[kMaxSlots]{};
    for (uint32_t s = 0; s < app.num_slots; ++s) {
        lats[s] = app.slots[s].latency_samples.load(std::memory_order_relaxed);
        gids[s] = app.slots[s].pdc_group;
    }
    olms::dsp::compute_linked_group_pdc(lats, gids, app.num_slots, delays);
    for (uint32_t s = 0; s < app.num_slots; ++s) {
        app.slots[s].io_dsp.set_pdc_delay_samples(delays[s]);
    }
}

static bool json_extract_num(const std::string& obj, const char* key, double& out) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t pos = obj.find(needle);
    if (pos == std::string::npos) return false;
    pos = obj.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < obj.size() && std::isspace(static_cast<unsigned char>(obj[pos]))) ++pos;
    char* end = nullptr;
    const double v = std::strtod(obj.c_str() + pos, &end);
    if (end == obj.c_str() + pos) return false;
    out = v;
    return true;
}

static bool json_extract_bool(const std::string& obj, const char* key, bool& out) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t pos = obj.find(needle);
    if (pos == std::string::npos) return false;
    pos = obj.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < obj.size() && std::isspace(static_cast<unsigned char>(obj[pos]))) ++pos;
    if (obj.compare(pos, 4, "true") == 0) { out = true; return true; }
    if (obj.compare(pos, 5, "false") == 0) { out = false; return true; }
    return false;
}

void load_rack_io_conf(DspNodeApp& app, const std::string& path) {
    if (path.empty()) return;
    std::ifstream ifs(path);
    if (!ifs.is_open()) return;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string body = oss.str();
    size_t arr = body.find("\"slots\"");
    if (arr == std::string::npos) return;
    arr = body.find('[', arr);
    if (arr == std::string::npos) return;
    size_t pos = arr + 1;
    while (pos < body.size()) {
        const size_t ob = body.find('{', pos);
        const size_t cb_end = body.find(']', pos);
        if (ob == std::string::npos || (cb_end != std::string::npos && ob > cb_end)) break;
        const size_t oe = body.find('}', ob + 1);
        if (oe == std::string::npos) break;
        const std::string obj = body.substr(ob, oe - ob + 1);
        pos = oe + 1;
        double sid_d = 0.0;
        if (!json_extract_num(obj, "slot_id", sid_d)) continue;
        const int sid = static_cast<int>(sid_d);
        if (sid < 1 || static_cast<uint32_t>(sid) > app.num_slots) continue;
        SlotState& st = app.slots[sid - 1];
        double v = 0.0;
        if (json_extract_num(obj, "in_trim_db", v)) st.io_dsp.set_in_trim_db(static_cast<float>(v));
        if (json_extract_num(obj, "out_trim_db", v)) st.io_dsp.set_out_trim_db(static_cast<float>(v));
        bool b = false;
        if (json_extract_bool(obj, "polarity_invert", b)) st.io_dsp.set_polarity_invert(b);
        if (json_extract_bool(obj, "bypass", b)) st.bypass.store(b, std::memory_order_relaxed);
        if (json_extract_num(obj, "pdc_group", v) && v >= 0.0 && v <= 255.0) st.pdc_group = static_cast<uint8_t>(v);
    }
}

void write_json_escaped(FILE* f, const std::string& s) noexcept {
    std::fputc('"', f);
    for (char c : s) {
        if (c == '"' || c == '\\') {
            std::fputc('\\', f);
            std::fputc(c, f);
        } else if (static_cast<unsigned char>(c) >= 0x20) {
            std::fputc(c, f);
        }
    }
    std::fputc('"', f);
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

    uint64_t hist_copy[kHistSize]{};
    const uint32_t hc = app.hist_count.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < hc; ++i) {
        hist_copy[i] = app.hist_ns[i].load(std::memory_order_relaxed);
    }
    const double p99_us = olms::dsp::compute_p99_us_ns(hist_copy, hc);
    const double max_us = static_cast<double>(app.max_cb_ns.load(std::memory_order_relaxed)) / 1000.0;
    int cpu_temp_c = -1;
    bool thermal_throttle = false;
    read_health_thermal(cpu_temp_c, thermal_throttle);
    const auto hm = olms::dsp::compute_headroom_metrics(
        sr, bs, p99_us, max_us, app.cpu_ceiling_pct, thermal_throttle);
    const double cpu_load = client ? static_cast<double>(jack_cpu_load(client)) : 0.0;

    std::fprintf(f,
                 "{\n"
                 "  \"role\": \"%s\",\n"
                 "  \"ready\": %s,\n"
                 "  \"slots\": %u,\n"
                 "  \"sample_rate\": %u,\n"
                 "  \"buffer_size\": %u,\n"
                 "  \"budget_us\": %.2f,\n"
                 "  \"blocks\": %llu,\n"
                 "  \"xruns\": %llu,\n"
                 "  \"sr_changes\": %llu,\n"
                 "  \"scene_recalls\": %llu,\n"
                 "  \"last_midi_pc\": %u,\n"
                 "  \"cpu_load_pct\": %.2f,\n"
                 "  \"p99_cb_us\": %.2f,\n"
                 "  \"max_cb_us\": %.2f,\n"
                 "  \"peak_pct\": %.2f,\n"
                 "  \"cpu_ceiling_pct\": %.1f,\n"
                 "  \"effective_ceiling_pct\": %.1f,\n"
                 "  \"safe_headroom_pct\": %.2f,\n"
                 "  \"headroom_zone\": \"%s\",\n"
                 "  \"est_light_strips\": %u,\n"
                 "  \"est_stereo_reverbs\": %u,\n"
                 "  \"cpu_temp_c\": %d,\n"
                 "  \"thermal_throttle\": %s,\n"
                 "  \"cb_core\": %d,\n"
                 "  \"cb_prio\": %d,\n"
                 "  \"rss_mb\": %.2f,\n"
                 "  \"slot_telemetry\": [\n",
                 app.mode == RunMode::PluginRack ? "plugin-rack" : "dsp-node",
                 ready ? "true" : "false",
                 app.num_slots,
                 sr,
                 bs,
                 hm.budget_us,
                 static_cast<unsigned long long>(app.blocks.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(app.xruns.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(app.sr_changes.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(app.scene_recalls.load(std::memory_order_relaxed)),
                 app.last_midi_pc.load(std::memory_order_relaxed),
                 cpu_load,
                 hm.p99_cb_us,
                 hm.max_cb_us,
                 hm.peak_pct,
                 app.cpu_ceiling_pct,
                 hm.effective_ceiling_pct,
                 hm.safe_headroom_pct,
                 hm.zone,
                 hm.est_light_strips,
                 hm.est_stereo_reverbs,
                 cpu_temp_c,
                 thermal_throttle ? "true" : "false",
                 app.cb_core.load(std::memory_order_relaxed),
                 app.cb_prio.load(std::memory_order_relaxed),
                 olms::rt::read_rss_mb());

    for (uint32_t s = 0; s < app.num_slots; ++s) {
        const SlotState& st = app.slots[s];
        const double smax_us = static_cast<double>(st.max_ns.load(std::memory_order_relaxed)) / 1000.0;
        const double spct = (hm.budget_us > 0.0) ? (smax_us / hm.budget_us) * 100.0 : 0.0;
        const uint32_t lat_fr = st.latency_samples.load(std::memory_order_relaxed);
        const double lat_ms = olms::dsp::samples_to_ms(lat_fr, sr);
        std::fprintf(f, "    {\"slot\": %u, \"kind\": \"%s\", \"target\": ", s + 1, slot_kind_str(st.kind));
        write_json_escaped(f, st.target);
        std::fprintf(f,
                     ", \"bypass\": %s, \"in_trim_db\": %.2f, \"out_trim_db\": %.2f, \"polarity_invert\": %s, \"pdc_delay_samples\": %u, \"max_us\": %.2f, \"cpu_pct\": %.2f, \"latency_samples\": %u, \"latency_ms\": %.3f, \"air_meters\": %.3f}%s\n",
                     st.bypass.load(std::memory_order_relaxed) ? "true" : "false",
                     st.io_dsp.in_trim_db(),
                     st.io_dsp.out_trim_db(),
                     st.io_dsp.polarity_invert() ? "true" : "false",
                     st.io_dsp.pdc_delay_samples(),
                     smax_us,
                     spct,
                     lat_fr,
                     lat_ms,
                     olms::dsp::ms_to_air_meters(lat_ms),
                     (s + 1 < app.num_slots) ? "," : "");
    }

    std::fprintf(f, "  ]\n}\n");
    std::fclose(f);
    std::rename(tmp.c_str(), path.c_str());
}

void reload_plugins_for_rate(DspNodeApp& app, uint32_t new_sr, uint32_t new_bs) noexcept {
    app.reloading.store(true, std::memory_order_release);
    ::usleep(10000); // let any in-flight RT callback finish cleanly in bypass
    for (uint32_t s = 0; s < app.num_slots; ++s) {
        SlotState& st = app.slots[s];
        st.io_dsp.prepare(new_sr);
        if (st.kind == SlotKind::Bypass || st.target.empty()) continue;
        const SlotKind k = st.kind;
        const std::string tgt = st.target;
        const auto sbx_mode = st.sbx_mode;
        unload_slot_plugin(st);
        if (!load_slot_plugin(st, s, k, tgt, sbx_mode, app.sandbox_bin, new_sr, new_bs)) {
            st.kind = SlotKind::Bypass;
            st.latency_samples.store(0, std::memory_order_relaxed);
        }
        st.max_ns.store(0, std::memory_order_relaxed);
    }
    app.max_cb_ns.store(0, std::memory_order_relaxed);
    app.hist_count.store(0, std::memory_order_relaxed);
    app.hist_idx.store(0, std::memory_order_relaxed);
    recompute_group_pdc(app);
    app.sr_changes.fetch_add(1, std::memory_order_relaxed);
    app.reloading.store(false, std::memory_order_release);
}

void print_usage(const char* argv0) {
    std::fprintf(stderr,
                 "Usage: %s [options]\n"
                 "  --mode <dsp-node|plugin-rack>    Operating role (default: dsp-node)\n"
                 "  --server <name>                  JACK server name (default: olms)\n"
                 "  --client-name <name>             JACK client name (default: olms-dsp-node)\n"
                 "  --slots <1..32>                  Stereo slot pairs (default: 4 dsp-node, 8 plugin-rack)\n"
                 "  --cb-core <id>                   Pin JACK RT callback to CPU core (default: 2)\n"
                 "  --io-core <id>                   Pin Core 0 housekeeping/OSC thread (default: 0)\n"
                 "  --cpu-ceiling <60..80>           DSP headroom safety ceiling %% (default: 70)\n"
                 "  --state-dir <path>               Rack state/scenes directory (default: /var/lib/olms/rack)\n"
                 "  --rack-io-conf <path>            Optional ADR-016 rack-io.json for slot trim/polarity/PDC\n"
                 "  --osc-port <port>                Optional Core 0 OSC listener port (0 = off)\n"
                 "  --heartbeat-target <host:port>   Optional outbound OSC /olms/rack/heartbeat\n"
                 "  --status-file <path>             Write 1 Hz JSON telemetry\n"
                 "  --sandbox-bin <path>             Path to olms-plugin-sandbox binary\n"
                 "  --attach-clap <slot:path>        Attach in-process CLAP plugin (slot 1..32)\n"
                 "  --attach-lv2 <slot:uri>          Attach in-process LV2 plugin (slot 1..32)\n"
                 "  --attach-sandbox-clap <s:m:path> Attach sandboxed CLAP (m=0 sync, m=1 +1blk)\n"
                 "  --auto-connect                   Connect slots to system:capture/playback ports\n"
                 "  --duration <sec>                 Run duration (default: 0 = until SIGTERM)\n"
                 "  --no-mlock                       Skip mlockall (for unprivileged CI)\n",
                 argv0);
}

} // namespace

int main(int argc, char** argv) {
    olms::rt::install_crash_handler("olms-dsp-node");
    RunMode mode = RunMode::DspNode;
    bool slots_explicit = false;
    std::string server_name = "olms";
    std::string client_name = "olms-dsp-node";
    uint32_t num_slots = 4;
    int cb_core = 2;
    int io_core = 0;
    double cpu_ceiling = 70.0;
    std::string state_dir = "/var/lib/olms/rack";
    std::string rack_io_conf{};
    int osc_port = 0;
    std::string hb_target{};
    std::string status_file = "/run/olms/dsp-node.json";
    std::string sandbox_bin = dirname_of(argv[0]) + "/olms-plugin-sandbox";
    std::vector<AttachSpec> specs;
    bool auto_connect = false;
    bool mlock_enabled = true;
    uint32_t duration_sec = 0;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (std::strcmp(a, "--mode") == 0 && i + 1 < argc) {
            const char* mv = argv[++i];
            if (std::strcmp(mv, "dsp-node") == 0) {
                mode = RunMode::DspNode;
            } else if (std::strcmp(mv, "plugin-rack") == 0) {
                mode = RunMode::PluginRack;
            } else {
                std::fprintf(stderr, "ERROR: invalid --mode '%s' (expected dsp-node|plugin-rack)\n", mv);
                return 2;
            }
        } else if (std::strcmp(a, "--server") == 0 && i + 1 < argc) {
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
            slots_explicit = true;
        } else if (std::strcmp(a, "--cb-core") == 0 && i + 1 < argc) {
            cb_core = std::atoi(argv[++i]);
        } else if (std::strcmp(a, "--io-core") == 0 && i + 1 < argc) {
            io_core = std::atoi(argv[++i]);
        } else if (std::strcmp(a, "--cpu-ceiling") == 0 && i + 1 < argc) {
            cpu_ceiling = std::atof(argv[++i]);
        } else if (std::strcmp(a, "--state-dir") == 0 && i + 1 < argc) {
            state_dir = argv[++i];
        } else if (std::strcmp(a, "--rack-io-conf") == 0 && i + 1 < argc) {
            rack_io_conf = argv[++i];
        } else if (std::strcmp(a, "--osc-port") == 0 && i + 1 < argc) {
            osc_port = std::atoi(argv[++i]);
        } else if (std::strcmp(a, "--heartbeat-target") == 0 && i + 1 < argc) {
            hb_target = argv[++i];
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

    if (mode == RunMode::PluginRack && !slots_explicit) {
        num_slots = 8;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    if (io_core >= 0) {
        olms::rt::pin_thread_to_core(io_core);
    }

    DspNodeApp app{};
    app.mode = mode;
    app.num_slots = num_slots;
    app.cb_core_target = cb_core;
    app.cpu_ceiling_pct = cpu_ceiling;
    app.state_dir = state_dir;
    app.sandbox_bin = sandbox_bin;

    jack_status_t status = static_cast<jack_status_t>(0);
    const jack_options_t opts = static_cast<jack_options_t>(JackNoStartServer | JackServerName);
    jack_client_t* client = jack_client_open(client_name.c_str(), opts, &status, server_name.c_str());
    if (!client) {
        std::fprintf(stderr, "ERROR: jack_client_open('%s', server='%s') failed (0x%x)\n",
                     client_name.c_str(), server_name.c_str(), static_cast<unsigned>(status));
        return 1;
    }

    uint32_t sr = jack_get_sample_rate(client);
    uint32_t bs = jack_get_buffer_size(client);
    if (mode == RunMode::PluginRack) {
        if (!olms::dsp::is_supported_rack_sr(sr)) {
            std::fprintf(stderr, "ERROR: unsupported sample rate %u Hz in --plugin-rack (expected 44100/48000/88200/96000)\n", sr);
            jack_client_close(client);
            return 1;
        }
    } else if (sr != 48000u) {
        std::fprintf(stderr, "WARN: --dsp-node canonical sample rate is 48000 Hz (JACK reports %u Hz)\n", sr);
    }

    load_rack_io_conf(app, rack_io_conf);
    for (uint32_t s = 0; s < num_slots; ++s) {
        app.slots[s].io_dsp.prepare(sr);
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

    for (const auto& sp : specs) {
        if (sp.slot >= num_slots) {
            std::fprintf(stderr, "ERROR: plugin slot %u exceeds --slots %u\n", sp.slot + 1, num_slots);
            jack_client_close(client);
            return 2;
        }
        if (!load_slot_plugin(app.slots[sp.slot], sp.slot, sp.kind, sp.target, sp.sbx_mode, sandbox_bin, sr, bs)) {
            jack_client_close(client);
            return 1;
        }
    }

    recompute_group_pdc(app);
    if (mlock_enabled && !olms::rt::lock_and_prefault_memory(true)) {
        std::fprintf(stderr, "WARN: mlockall failed (continuing without memory lock)\n");
    }

    jack_set_process_callback(client, &process_cb, &app);
    jack_set_xrun_callback(client, &xrun_cb, &app);
    jack_on_shutdown(client, &shutdown_cb, &app);
    jack_set_sample_rate_callback(client, &srate_cb, &app);
    jack_set_buffer_size_callback(client, &bufsize_cb, &app);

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

    lo_server osc_srv = nullptr;
    if (osc_port > 0) {
        const std::string port_s = std::to_string(osc_port);
        osc_srv = lo_server_new(port_s.c_str(), nullptr);
        if (osc_srv) {
            lo_server_add_method(osc_srv, "/olms/rack/param", "iif", &osc_param_cb, &app);
            lo_server_add_method(osc_srv, "/olms/rack/bypass", "ii", &osc_bypass_cb, &app);
            lo_server_add_method(osc_srv, "/olms/rack/scene", "s", &osc_scene_cb, &app);
            lo_server_add_method(osc_srv, "/olms/rack/midi_pc", "i", &osc_midi_pc_cb, &app);
            lo_server_add_method(osc_srv, "/olms/rack/trim", "iff", &osc_trim_cb, &app);
            lo_server_add_method(osc_srv, "/olms/rack/polarity", "ii", &osc_polarity_cb, &app);
            lo_server_add_method(osc_srv, "/olms/rack/pdc_delay", "ii", &osc_pdc_delay_cb, &app);
            std::fprintf(stdout, "[rack] OSC listener ready on UDP :%d\n", osc_port);
        } else {
            std::fprintf(stderr, "WARN: failed opening OSC listener on UDP :%d\n", osc_port);
        }
    }

    lo_address hb_addr = nullptr;
    if (!hb_target.empty()) {
        std::string hh, hp;
        if (parse_host_port(hb_target, hh, hp)) {
            hb_addr = lo_address_new(hh.c_str(), hp.c_str());
        }
    }

    std::fprintf(stdout,
                 "%s READY: mode=%s server=%s client=%s sr=%u bs=%u slots=%u cb_core=%d budget_us=%.2f\n",
                 mode == RunMode::PluginRack ? "olms-plugin-rack" : "olms-dsp-node",
                 mode == RunMode::PluginRack ? "plugin-rack" : "dsp-node",
                 server_name.c_str(), client_name.c_str(), sr, bs, num_slots, cb_core,
                 olms::dsp::block_budget_us(sr, bs));
    std::fflush(stdout);

    const uint64_t start_ns = olms::rt::monotonic_ns();
    uint64_t last_status_ns = 0;
    uint64_t last_hb_ns = 0;
    while (!g_stop.load(std::memory_order_acquire) &&
           !app.server_gone.load(std::memory_order_acquire)) {
        const uint64_t now = olms::rt::monotonic_ns();
        if (duration_sec > 0 && now - start_ns >= static_cast<uint64_t>(duration_sec) * 1000000000ULL) {
            break;
        }
        if (osc_srv) {
            while (lo_server_recv_noblock(osc_srv, 0) > 0) {}
        }

        // Auto-follow external clock SR / buffer changes off-RT in --plugin-rack mode
        const uint32_t psr = app.pending_sr.exchange(0, std::memory_order_acq_rel);
        const uint32_t pbs = app.pending_bs.exchange(0, std::memory_order_acq_rel);
        if ((psr > 0 && psr != sr) || (pbs > 0 && pbs != bs)) {
            const uint32_t next_sr = (psr > 0) ? psr : sr;
            const uint32_t next_bs = (pbs > 0) ? pbs : bs;
            if (mode == RunMode::PluginRack && olms::dsp::is_supported_rack_sr(next_sr)) {
                std::fprintf(stdout, "[rack] auto-follow clock change %u/%u -> %u/%u\n", sr, bs, next_sr, next_bs);
                std::fflush(stdout);
                sr = next_sr;
                bs = next_bs;
                reload_plugins_for_rate(app, sr, bs);
            } else if (pbs > 0 && pbs != bs) {
                bs = next_bs;
                reload_plugins_for_rate(app, sr, bs);
            }
        }

        if (hb_addr && now - last_hb_ns >= 100000000ULL) {
            lo_send(hb_addr, "/olms/rack/heartbeat", "si", client_name.c_str(), static_cast<int>(sr));
            last_hb_ns = now;
        }

        if (now - last_status_ns >= 1000000000ULL) {
            write_status_json(status_file, app, client, sr, bs, true);
            last_status_ns = now;
        }
        ::usleep(10000);
    }

    write_status_json(status_file, app, client, sr, bs, false);
    if (hb_addr) lo_address_free(hb_addr);
    if (osc_srv) lo_server_free(osc_srv);
    jack_deactivate(client);
    jack_client_close(client);
    for (uint32_t s = 0; s < num_slots; ++s) {
        unload_slot_plugin(app.slots[s]);
    }
    std::fprintf(stdout, "%s stopped cleanly (blocks=%llu xruns=%llu max_cb_us=%.2f)\n",
                 mode == RunMode::PluginRack ? "olms-plugin-rack" : "olms-dsp-node",
                 static_cast<unsigned long long>(app.blocks.load()),
                 static_cast<unsigned long long>(app.xruns.load()),
                 static_cast<double>(app.max_cb_ns.load()) / 1000.0);
    return 0;
}

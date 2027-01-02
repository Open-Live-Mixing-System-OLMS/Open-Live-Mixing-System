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

#include "backend/jack_backend.hpp"
#include "graph/mixer_engine.hpp"
#include "rt/rt_utils.hpp"

#include <cstdio>
#include <jack/thread.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

namespace olms::backend {

namespace {

inline size_t hist_bucket(uint64_t dt_ns) noexcept {
    if (dt_ns < 100000ULL) return 0;   // <100 us
    if (dt_ns < 200000ULL) return 1;   // 100-200 us
    if (dt_ns < 300000ULL) return 2;   // 200-300 us
    if (dt_ns < 500000ULL) return 3;   // 300-500 us
    if (dt_ns < 1000000ULL) return 4;  // 500-1000 us
    if (dt_ns < 2000000ULL) return 5;  // 1000-2000 us
    return 6;                          // >=2000 us
}

} // namespace

JackBackend::JackBackend(std::string server_name,
                         uint32_t duration_sec,
                         bool scene_churn,
                         int cb_core,
                         int io_core,
                         bool auto_connect,
                         uint32_t net_insert_slots,
                         uint32_t slave_tap_count) noexcept
    : server_name_(std::move(server_name)),
      duration_sec_(duration_sec),
      scene_churn_(scene_churn),
      cb_core_target_(cb_core),
      io_core_target_(io_core),
      auto_connect_(auto_connect),
      net_insert_slots_(net_insert_slots <= ProcessBuffers::kMaxNetInserts
                            ? net_insert_slots
                            : ProcessBuffers::kMaxNetInserts),
      slave_tap_count_(slave_tap_count <= 48u ? slave_tap_count : 48u) {}

JackBackend::~JackBackend() {
    if (client_) {
        jack_client_close(client_);
        client_ = nullptr;
    }
}

int JackBackend::xrun_cb(void* arg) noexcept {
    auto* self = static_cast<JackBackend*>(arg);
    if (self->armed_.load(std::memory_order_relaxed)) {
        self->xruns_.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

void JackBackend::shutdown_cb(void* arg) noexcept {
    auto* self = static_cast<JackBackend*>(arg);
    self->server_gone_.store(true, std::memory_order_release);
}

void JackBackend::refresh_net_insert_conn_masks() noexcept {
    if (!client_ || net_insert_slots_ == 0) return;
    uint32_t pri_mask = 0;
    uint32_t stb_mask = 0;
    for (uint32_t s = 0; s < net_insert_slots_; ++s) {
        if (net_ins_ret_pri_[s][0] && net_ins_ret_pri_[s][1] &&
            jack_port_connected(net_ins_ret_pri_[s][0]) > 0 &&
            jack_port_connected(net_ins_ret_pri_[s][1]) > 0) {
            pri_mask |= (1u << s);
        }
        if (net_ins_ret_stb_[s][0] && net_ins_ret_stb_[s][1] &&
            jack_port_connected(net_ins_ret_stb_[s][0]) > 0 &&
            jack_port_connected(net_ins_ret_stb_[s][1]) > 0) {
            stb_mask |= (1u << s);
        }
    }
    net_ins_pri_conn_mask_.store(pri_mask, std::memory_order_release);
    net_ins_stb_conn_mask_.store(stb_mask, std::memory_order_release);
}

void JackBackend::port_connect_cb(jack_port_id_t, jack_port_id_t, int, void* arg) noexcept {
    auto* self = static_cast<JackBackend*>(arg);
    self->refresh_net_insert_conn_masks();
}

int JackBackend::process_cb(jack_nframes_t nframes, void* arg) noexcept {
    auto* self = static_cast<JackBackend*>(arg);
    if (!self->first_rt_init_.load(std::memory_order_relaxed)) {
        rt::enable_ftz_daz();
        rt::prefault_stack_64kb();
        // Pin JACK RT callback explicitly to Core 2 (so Core 0 handles I/O only)
        if (self->cb_core_target_ >= 0) {
            rt::pin_thread_to_core(self->cb_core_target_);
        }
        self->cb_core_.store(sched_getcpu(), std::memory_order_relaxed);
        int policy = 0;
        sched_param sp{};
        if (pthread_getschedparam(pthread_self(), &policy, &sp) == 0) {
            self->cb_policy_.store(policy, std::memory_order_relaxed);
            self->cb_prio_.store(sp.sched_priority, std::memory_order_relaxed);
        }
        self->first_rt_init_.store(true, std::memory_order_release);
    }

    if (self->capture_start_ru_.exchange(false, std::memory_order_acq_rel)) {
        getrusage(RUSAGE_THREAD, &self->ru_start_);
        self->armed_.store(true, std::memory_order_release);
    }

    ProcessBuffers bufs{};
    for (uint32_t ch = 0; ch < 48; ++ch) {
        bufs.ch_in[ch] = static_cast<const float*>(jack_port_get_buffer(self->in_ports_[ch], nframes));
    }
    bufs.media_a_in[0] = static_cast<const float*>(jack_port_get_buffer(self->media_a_in_[0], nframes));
    bufs.media_a_in[1] = static_cast<const float*>(jack_port_get_buffer(self->media_a_in_[1], nframes));
    bufs.media_b_in[0] = static_cast<const float*>(jack_port_get_buffer(self->media_b_in_[0], nframes));
    bufs.media_b_in[1] = static_cast<const float*>(jack_port_get_buffer(self->media_b_in_[1], nframes));
    bufs.talkback_in    = static_cast<const float*>(jack_port_get_buffer(self->talkback_in_, nframes));
    bufs.talkback_b_in  = static_cast<const float*>(jack_port_get_buffer(self->talkback_b_in_, nframes));

    bufs.master_out[0]    = static_cast<float*>(jack_port_get_buffer(self->master_out_[0], nframes));
    bufs.master_out[1]    = static_cast<float*>(jack_port_get_buffer(self->master_out_[1], nframes));
    bufs.monitor_out[0]   = static_cast<float*>(jack_port_get_buffer(self->monitor_out_[0], nframes));
    bufs.monitor_out[1]   = static_cast<float*>(jack_port_get_buffer(self->monitor_out_[1], nframes));
    bufs.monitor_b_out[0] = static_cast<float*>(jack_port_get_buffer(self->monitor_b_out_[0], nframes));
    bufs.monitor_b_out[1] = static_cast<float*>(jack_port_get_buffer(self->monitor_b_out_[1], nframes));
    for (uint32_t a = 0; a < 16; ++a) {
        bufs.aux_out[a] = static_cast<float*>(jack_port_get_buffer(self->aux_out_[a], nframes));
    }
    for (uint32_t m = 0; m < 16; ++m) {
        bufs.matrix_out[m] = static_cast<float*>(jack_port_get_buffer(self->matrix_out_[m], nframes));
    }
    bufs.net_insert_count = self->net_insert_slots_;
    bufs.net_ins_pri_conn_mask = self->net_ins_pri_conn_mask_.load(std::memory_order_relaxed);
    bufs.net_ins_stb_conn_mask = self->net_ins_stb_conn_mask_.load(std::memory_order_relaxed);
    for (uint32_t s = 0; s < self->net_insert_slots_; ++s) {
        bufs.net_ins_send[s][0] = static_cast<float*>(jack_port_get_buffer(self->net_ins_send_[s][0], nframes));
        bufs.net_ins_send[s][1] = static_cast<float*>(jack_port_get_buffer(self->net_ins_send_[s][1], nframes));
        bufs.net_ins_ret_pri[s][0] = static_cast<const float*>(jack_port_get_buffer(self->net_ins_ret_pri_[s][0], nframes));
        bufs.net_ins_ret_pri[s][1] = static_cast<const float*>(jack_port_get_buffer(self->net_ins_ret_pri_[s][1], nframes));
        bufs.net_ins_ret_stb[s][0] = static_cast<const float*>(jack_port_get_buffer(self->net_ins_ret_stb_[s][0], nframes));
        bufs.net_ins_ret_stb[s][1] = static_cast<const float*>(jack_port_get_buffer(self->net_ins_ret_stb_[s][1], nframes));
    }
    bufs.slave_tap_count = self->slave_tap_count_;
    for (uint32_t ch = 0; ch < self->slave_tap_count_; ++ch) {
        bufs.slave_tap_out[ch] = static_cast<float*>(jack_port_get_buffer(self->slave_tap_out_[ch], nframes));
    }

    const uint64_t t0 = rt::monotonic_ns();
    self->engine_->process_block(bufs, nframes);
    const uint64_t t1 = rt::monotonic_ns();

    if (self->armed_.load(std::memory_order_relaxed)) {
        const uint64_t dt = t1 - t0;
        const uint64_t idx = self->blocks_.fetch_add(1, std::memory_order_relaxed);
        self->sum_ns_.fetch_add(dt, std::memory_order_relaxed);
        uint64_t cur_min = self->min_ns_.load(std::memory_order_relaxed);
        while (dt < cur_min && !self->min_ns_.compare_exchange_weak(cur_min, dt, std::memory_order_relaxed)) {}
        uint64_t cur_max = self->max_ns_.load(std::memory_order_relaxed);
        while (dt > cur_max && !self->max_ns_.compare_exchange_weak(cur_max, dt, std::memory_order_relaxed)) {}
        uint64_t cur_wmax = self->window_max_ns_.load(std::memory_order_relaxed);
        while (dt > cur_wmax && !self->window_max_ns_.compare_exchange_weak(cur_wmax, dt, std::memory_order_relaxed)) {}
        self->hist_[hist_bucket(dt)].fetch_add(1, std::memory_order_relaxed);

        if (dt >= 500000ULL) {
            const uint32_t si = self->spike_count_.fetch_add(1, std::memory_order_relaxed);
            if (si < 16u) {
                self->spikes_[si] = {idx, dt, t1};
            }
        }
    }

    if (self->capture_end_ru_.exchange(false, std::memory_order_acq_rel)) {
        getrusage(RUSAGE_THREAD, &self->ru_end_);
        self->armed_.store(false, std::memory_order_release);
        self->end_ru_done_.store(true, std::memory_order_release);
    }
    return 0;
}

bool JackBackend::run(graph::MixerEngine& engine,
                      const std::atomic<bool>& stop_flag,
                      BackendStats& out_stats) noexcept {
    engine_ = &engine;
    server_gone_.store(false, std::memory_order_relaxed);

    jack_status_t status = static_cast<jack_status_t>(0);
    const jack_options_t opts = static_cast<jack_options_t>(JackNoStartServer | JackServerName);
    client_ = jack_client_open("olms-engine", opts, &status, server_name_.c_str());
    if (!client_) {
        std::fprintf(stderr, "ERROR: jack_client_open('olms-engine', server='%s') failed (status=0x%x)\n",
                     server_name_.c_str(), static_cast<unsigned>(status));
        return false;
    }

    const jack_nframes_t sr = jack_get_sample_rate(client_);
    const jack_nframes_t bs = jack_get_buffer_size(client_);
    const int jack_rt_prio = jack_client_real_time_priority(client_);
    std::fprintf(stdout, "JACK connected: server=%s sr=%u buffer=%u client_rt_prio=%d\n",
                 server_name_.c_str(), sr, bs, jack_rt_prio);
    if (bs > engine.max_block()) {
        std::fprintf(stderr, "WARN: JACK buffer size (%u) exceeds engine max_block (%u)\n",
                     bs, engine.max_block());
    }

    auto reg = [&](const char* name, unsigned long flags) noexcept -> jack_port_t* {
        jack_port_t* p = jack_port_register(client_, name, JACK_DEFAULT_AUDIO_TYPE, flags, 0);
        if (!p) {
            std::fprintf(stderr, "ERROR: failed registering JACK port %s\n", name);
        }
        return p;
    };

    for (uint32_t ch = 0; ch < 48; ++ch) {
        char name[16];
        std::snprintf(name, sizeof(name), "ch_%02u", ch + 1);
        in_ports_[ch] = reg(name, JackPortIsInput);
        if (!in_ports_[ch]) return false;
    }
    media_a_in_[0] = reg("media_a_in_L", JackPortIsInput);
    media_a_in_[1] = reg("media_a_in_R", JackPortIsInput);
    media_b_in_[0] = reg("media_b_in_L", JackPortIsInput);
    media_b_in_[1] = reg("media_b_in_R", JackPortIsInput);
    talkback_in_   = reg("talkback_in",   JackPortIsInput);
    talkback_b_in_ = reg("talkback_b_in", JackPortIsInput);
    if (!media_a_in_[0] || !media_a_in_[1] || !media_b_in_[0] || !media_b_in_[1] ||
        !talkback_in_ || !talkback_b_in_) {
        return false;
    }

    master_out_[0]    = reg("master_L",    JackPortIsOutput);
    master_out_[1]    = reg("master_R",    JackPortIsOutput);
    monitor_out_[0]   = reg("monitor_L",   JackPortIsOutput);
    monitor_out_[1]   = reg("monitor_R",   JackPortIsOutput);
    monitor_b_out_[0] = reg("monitor_b_L", JackPortIsOutput);
    monitor_b_out_[1] = reg("monitor_b_R", JackPortIsOutput);
    if (!master_out_[0] || !master_out_[1] || !monitor_out_[0] || !monitor_out_[1] ||
        !monitor_b_out_[0] || !monitor_b_out_[1]) {
        return false;
    }
    for (uint32_t a = 0; a < 16; ++a) {
        char name[16];
        std::snprintf(name, sizeof(name), "aux_%02u", a + 1);
        aux_out_[a] = reg(name, JackPortIsOutput);
        if (!aux_out_[a]) return false;
    }
    for (uint32_t m = 0; m < 8; ++m) {
        char name_l[20];
        char name_r[20];
        std::snprintf(name_l, sizeof(name_l), "matrix_%02u_L", m + 1);
        std::snprintf(name_r, sizeof(name_r), "matrix_%02u_R", m + 1);
        matrix_out_[m * 2] = reg(name_l, JackPortIsOutput);
        matrix_out_[m * 2 + 1] = reg(name_r, JackPortIsOutput);
        if (!matrix_out_[m * 2] || !matrix_out_[m * 2 + 1]) return false;
    }

    for (uint32_t s = 0; s < net_insert_slots_; ++s) {
        char n[32];
        std::snprintf(n, sizeof(n), "net_ins_%u_send_L", s + 1);
        net_ins_send_[s][0] = reg(n, JackPortIsOutput);
        std::snprintf(n, sizeof(n), "net_ins_%u_send_R", s + 1);
        net_ins_send_[s][1] = reg(n, JackPortIsOutput);
        std::snprintf(n, sizeof(n), "net_ins_%u_ret_L", s + 1);
        net_ins_ret_pri_[s][0] = reg(n, JackPortIsInput);
        std::snprintf(n, sizeof(n), "net_ins_%u_ret_R", s + 1);
        net_ins_ret_pri_[s][1] = reg(n, JackPortIsInput);
        std::snprintf(n, sizeof(n), "net_ins_%u_stb_L", s + 1);
        net_ins_ret_stb_[s][0] = reg(n, JackPortIsInput);
        std::snprintf(n, sizeof(n), "net_ins_%u_stb_R", s + 1);
        net_ins_ret_stb_[s][1] = reg(n, JackPortIsInput);
        if (!net_ins_send_[s][0] || !net_ins_send_[s][1] ||
            !net_ins_ret_pri_[s][0] || !net_ins_ret_pri_[s][1] ||
            !net_ins_ret_stb_[s][0] || !net_ins_ret_stb_[s][1]) {
            return false;
        }
    }

    for (uint32_t ch = 0; ch < slave_tap_count_; ++ch) {
        char name[20];
        std::snprintf(name, sizeof(name), "ch_%02u_tap", ch + 1);
        slave_tap_out_[ch] = reg(name, JackPortIsOutput);
        if (!slave_tap_out_[ch]) return false;
    }

    jack_set_process_callback(client_, &JackBackend::process_cb, this);
    jack_set_xrun_callback(client_, &JackBackend::xrun_cb, this);
    jack_on_shutdown(client_, &JackBackend::shutdown_cb, this);
    if (net_insert_slots_ > 0) {
        jack_set_port_connect_callback(client_, &JackBackend::port_connect_cb, this);
    }

    if (jack_activate(client_) != 0) {
        std::fprintf(stderr, "ERROR: jack_activate failed\n");
        return false;
    }

    if (auto_connect_) {
        uint32_t cap_conn = 0;
        uint32_t play_conn = 0;
        const uint32_t tier_ch = engine.active_tier_channels();
        if (const char** phys_cap = jack_get_ports(client_, nullptr, JACK_DEFAULT_AUDIO_TYPE,
                                                   JackPortIsOutput | JackPortIsPhysical)) {
            for (uint32_t i = 0; phys_cap[i] != nullptr && i < tier_ch && i < 48; ++i) {
                const char* dst_name = jack_port_name(in_ports_[i]);
                if (dst_name && jack_connect(client_, phys_cap[i], dst_name) == 0) {
                    ++cap_conn;
                }
            }
            jack_free(phys_cap);
        }
        if (const char** phys_play = jack_get_ports(client_, nullptr, JACK_DEFAULT_AUDIO_TYPE,
                                                    JackPortIsInput | JackPortIsPhysical)) {
            if (phys_play[0] != nullptr) {
                const char* src_l = jack_port_name(master_out_[0]);
                if (src_l && jack_connect(client_, src_l, phys_play[0]) == 0) ++play_conn;
                if (phys_play[1] != nullptr) {
                    const char* src_r = jack_port_name(master_out_[1]);
                    if (src_r && jack_connect(client_, src_r, phys_play[1]) == 0) ++play_conn;
                }
            }
            jack_free(phys_play);
        }
        std::fprintf(stdout, "JACK auto-connect: capture=%u playback=%u (tier=%uch)\n",
                     cap_conn, play_conn, tier_ch);
        std::fflush(stdout);
    }

    // Pin main() thread to io_core AFTER jack_activate() so libjack's RT thread
    // never inherits Core 0 affinity.
    if (io_core_target_ >= 0 && !rt::pin_thread_to_core(io_core_target_)) {
        std::fprintf(stderr, "WARN: could not pin main thread to core %d\n", io_core_target_);
    }

    // 250 ms warm-up before arming steady-state measurement
    ::usleep(250000);
    blocks_.store(0, std::memory_order_relaxed);
    xruns_.store(0, std::memory_order_relaxed);
    sum_ns_.store(0, std::memory_order_relaxed);
    min_ns_.store(UINT64_MAX, std::memory_order_relaxed);
    max_ns_.store(0, std::memory_order_relaxed);
    window_max_ns_.store(0, std::memory_order_relaxed);
    for (int i = 0; i < 7; ++i) hist_[i].store(0, std::memory_order_relaxed);
    spike_count_.store(0, std::memory_order_relaxed);
    capture_start_ru_.store(true, std::memory_order_release);

    const uint64_t end_ns = rt::monotonic_ns() + static_cast<uint64_t>(duration_sec_) * 1000000000ULL;
    double cpu_sum = 0.0;
    double cpu_max = 0.0;
    uint64_t cpu_samples = 0;
    uint64_t last_cpu_ns = rt::monotonic_ns();
    uint64_t last_churn_ns = last_cpu_ns;
    bool churn_toggle = false;

    // 20 ms poll interval guarantees prompt SIGTERM response (< 50 ms)
    while (!stop_flag.load(std::memory_order_relaxed) &&
           !server_gone_.load(std::memory_order_acquire) &&
           (duration_sec_ == 0 || rt::monotonic_ns() < end_ns)) {
        ::usleep(20000);
        const uint64_t now_ns = rt::monotonic_ns();
        if (armed_.load(std::memory_order_acquire) && now_ns - last_cpu_ns >= 500000000ULL) {
            const double cpu = static_cast<double>(jack_cpu_load(client_));
            cpu_sum += cpu;
            if (cpu > cpu_max) cpu_max = cpu;
            ++cpu_samples;
            const uint64_t wmax_ns = window_max_ns_.exchange(0, std::memory_order_relaxed);
            engine.set_cpu_load_pct(static_cast<float>(cpu));
            engine.set_xrun_count(xruns_.load(std::memory_order_relaxed));
            engine.set_cb_max_us_window(static_cast<float>(wmax_ns) / 1000.0f);
            engine.set_cb_spike_count(spike_count_.load(std::memory_order_relaxed));
            last_cpu_ns = now_ns;
        }
        if (scene_churn_ && now_ns - last_churn_ns >= 2000000000ULL) {
            auto& sc = engine.stage_scene();
            churn_toggle = !churn_toggle;
            sc.vca[0].gain = churn_toggle ? 0.8f : 1.0f;
            sc.active_mute_groups = churn_toggle ? 0x0001u : 0x0000u;
            sc.ch[0].vca_mask = 0x0001u;
            sc.ch[1].mg_mask = 0x0001u;
            sc.ch[0].order = churn_toggle ? control::StripOrder::CEG : control::StripOrder::GEC;
            sc.ramp_samples = 320;
            engine.commit_scene(true);
            last_churn_ns = now_ns;
        }
    }

    // Trigger final one-shot rusage capture inside RT thread before graceful mute
    capture_end_ru_.store(true, std::memory_order_release);
    for (int tries = 0; tries < 50 && !end_ru_done_.load(std::memory_order_acquire); ++tries) {
        if (server_gone_.load(std::memory_order_acquire)) break;
        ::usleep(2000);
    }

    // Graceful click-free 5 ms fade to exact digital silence before JACK deactivate
    if (!server_gone_.load(std::memory_order_acquire)) {
        engine.request_graceful_mute();
        ::usleep(18000); // > 13.3 ms (10+ blocks @ 64 frames / 48 kHz)
    }

    jack_deactivate(client_);
    jack_client_close(client_);
    client_ = nullptr;

    const uint64_t blks = blocks_.load(std::memory_order_relaxed);
    out_stats.blocks_processed = blks;
    out_stats.xruns = xruns_.load(std::memory_order_relaxed);
    out_stats.min_us = (blks > 0) ? (static_cast<double>(min_ns_.load()) / 1000.0) : 0.0;
    out_stats.avg_us = (blks > 0) ? (static_cast<double>(sum_ns_.load()) / (1000.0 * static_cast<double>(blks))) : 0.0;
    out_stats.max_us = static_cast<double>(max_ns_.load()) / 1000.0;
    out_stats.p99_us = out_stats.max_us;
    out_stats.jack_cpu_load_avg = (cpu_samples > 0) ? (cpu_sum / static_cast<double>(cpu_samples)) : 0.0;
    out_stats.jack_cpu_load_max = cpu_max;
    out_stats.rss_mb = rt::read_rss_mb();

    for (int i = 0; i < 7; ++i) out_stats.hist[i] = hist_[i].load(std::memory_order_relaxed);
    const uint32_t sc = spike_count_.load(std::memory_order_relaxed);
    out_stats.spike_count = (sc < 16u) ? sc : 16u;
    for (uint32_t i = 0; i < out_stats.spike_count; ++i) out_stats.spikes[i] = spikes_[i];

    out_stats.cb_core = cb_core_.load(std::memory_order_acquire);
    out_stats.cb_policy = cb_policy_.load(std::memory_order_acquire);
    out_stats.cb_prio = cb_prio_.load(std::memory_order_acquire);
    if (end_ru_done_.load(std::memory_order_acquire)) {
        out_stats.rt_minflt = ru_end_.ru_minflt - ru_start_.ru_minflt;
        out_stats.rt_majflt = ru_end_.ru_majflt - ru_start_.ru_majflt;
        out_stats.rt_nvcsw = ru_end_.ru_nvcsw - ru_start_.ru_nvcsw;
        out_stats.rt_nivcsw = ru_end_.ru_nivcsw - ru_start_.ru_nivcsw;
    }
    return true;
}

} // namespace olms::backend

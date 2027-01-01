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

JackBackend::JackBackend(std::string server_name, uint32_t duration_sec) noexcept
    : server_name_(std::move(server_name)), duration_sec_(duration_sec) {}

JackBackend::~JackBackend() {
    if (client_) {
        jack_client_close(client_);
        client_ = nullptr;
    }
}

int JackBackend::process_cb(jack_nframes_t nframes, void* arg) noexcept {
    auto* self = static_cast<JackBackend*>(arg);
    if (!self->first_rt_init_.load(std::memory_order_relaxed)) {
        // Explicitly pin JACK RT callback thread to Core 2 (shielded from Core 0 I/O and Core 1 IRQs)
        rt::pin_thread_to_core(2);
        rt::enable_ftz_daz();
        rt::prefault_stack_64kb();

        int policy = 0;
        sched_param sp{};
        pthread_getschedparam(pthread_self(), &policy, &sp);
        self->cb_core_.store(sched_getcpu(), std::memory_order_release);
        self->cb_policy_.store(policy, std::memory_order_release);
        self->cb_prio_.store(sp.sched_priority, std::memory_order_release);
        self->first_rt_init_.store(true, std::memory_order_release);
    }

    // One-shot start snapshot after 250 ms warm-up (zero syscalls in steady-state)
    if (self->capture_start_ru_.load(std::memory_order_acquire)) {
        getrusage(RUSAGE_THREAD, &self->ru_start_);
        self->capture_start_ru_.store(false, std::memory_order_release);
        self->armed_.store(true, std::memory_order_release);
    }

    const float* in_ptrs[48]{};
    for (uint32_t ch = 0; ch < 48; ++ch) {
        in_ptrs[ch] = static_cast<const float*>(jack_port_get_buffer(self->in_ports_[ch], nframes));
    }
    auto* out_l = static_cast<float*>(jack_port_get_buffer(self->out_l_, nframes));
    auto* out_r = static_cast<float*>(jack_port_get_buffer(self->out_r_, nframes));

    const uint64_t t0 = rt::monotonic_ns();
    self->engine_->process_block(in_ptrs, out_l, out_r, nframes);
    const uint64_t dt = rt::monotonic_ns() - t0;

    if (self->armed_.load(std::memory_order_relaxed) &&
        !self->end_ru_done_.load(std::memory_order_relaxed)) {
        const uint64_t blk_num = self->blocks_.fetch_add(1, std::memory_order_relaxed);
        self->sum_ns_.fetch_add(dt, std::memory_order_relaxed);
        self->hist_[hist_bucket(dt)].fetch_add(1, std::memory_order_relaxed);

        if (dt > 500000ULL) {
            const uint32_t idx = self->spike_count_.load(std::memory_order_relaxed);
            if (idx < 16u) {
                const uint32_t slot = self->spike_count_.fetch_add(1, std::memory_order_relaxed);
                if (slot < 16u) {
                    self->spikes_[slot] = {blk_num, dt, t0};
                }
            }
        }

        uint64_t cur_min = self->min_ns_.load(std::memory_order_relaxed);
        if (dt < cur_min) {
            self->min_ns_.store(dt, std::memory_order_relaxed);
        }
        uint64_t cur_max = self->max_ns_.load(std::memory_order_relaxed);
        if (dt > cur_max) {
            self->max_ns_.store(dt, std::memory_order_relaxed);
        }
    }

    // One-shot final snapshot right before jack_deactivate
    if (self->capture_end_ru_.load(std::memory_order_acquire) &&
        !self->end_ru_done_.load(std::memory_order_relaxed)) {
        getrusage(RUSAGE_THREAD, &self->ru_end_);
        self->end_ru_done_.store(true, std::memory_order_release);
    }

    return 0;
}

int JackBackend::xrun_cb(void* arg) noexcept {
    auto* self = static_cast<JackBackend*>(arg);
    if (self->armed_.load(std::memory_order_relaxed) &&
        !self->end_ru_done_.load(std::memory_order_relaxed)) {
        self->xruns_.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

void JackBackend::shutdown_cb(void* arg) noexcept {
    auto* self = static_cast<JackBackend*>(arg);
    self->server_gone_.store(true, std::memory_order_release);
}

bool JackBackend::run(graph::MixerEngine& engine,
                      const std::atomic<bool>& stop_flag,
                      BackendStats& out_stats) noexcept {
    engine_ = &engine;
    jack_status_t status = static_cast<jack_status_t>(0);
    const auto opts = static_cast<jack_options_t>(JackServerName | JackNoStartServer);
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

    for (uint32_t ch = 0; ch < 48; ++ch) {
        char name[16];
        std::snprintf(name, sizeof(name), "ch_%02u", ch + 1);
        in_ports_[ch] = jack_port_register(client_, name, JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
        if (!in_ports_[ch]) {
            std::fprintf(stderr, "ERROR: failed registering JACK input port %s\n", name);
            return false;
        }
    }
    out_l_ = jack_port_register(client_, "master_L", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
    out_r_ = jack_port_register(client_, "master_R", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
    if (!out_l_ || !out_r_) {
        std::fprintf(stderr, "ERROR: failed registering JACK output ports\n");
        return false;
    }

    jack_set_process_callback(client_, &JackBackend::process_cb, this);
    jack_set_xrun_callback(client_, &JackBackend::xrun_cb, this);
    jack_on_shutdown(client_, &JackBackend::shutdown_cb, this);

    if (jack_activate(client_) != 0) {
        std::fprintf(stderr, "ERROR: jack_activate failed\n");
        return false;
    }

    // 250 ms warm-up before arming steady-state measurement
    ::usleep(250000);
    blocks_.store(0, std::memory_order_relaxed);
    xruns_.store(0, std::memory_order_relaxed);
    sum_ns_.store(0, std::memory_order_relaxed);
    min_ns_.store(UINT64_MAX, std::memory_order_relaxed);
    max_ns_.store(0, std::memory_order_relaxed);
    for (int i = 0; i < 7; ++i) {
        hist_[i].store(0, std::memory_order_relaxed);
    }
    spike_count_.store(0, std::memory_order_relaxed);
    capture_start_ru_.store(true, std::memory_order_release);

    const uint64_t end_ns = rt::monotonic_ns() + static_cast<uint64_t>(duration_sec_) * 1000000000ULL;
    double cpu_sum = 0.0;
    double cpu_max = 0.0;
    uint64_t cpu_samples = 0;

    while (!stop_flag.load(std::memory_order_relaxed) &&
           !server_gone_.load(std::memory_order_acquire) &&
           (duration_sec_ == 0 || rt::monotonic_ns() < end_ns)) {
        ::usleep(500000);
        if (armed_.load(std::memory_order_acquire)) {
            const double cpu = static_cast<double>(jack_cpu_load(client_));
            cpu_sum += cpu;
            if (cpu > cpu_max) cpu_max = cpu;
            ++cpu_samples;
        }
    }

    // Trigger final one-shot rusage capture inside RT thread (wait up to 100 ms)
    capture_end_ru_.store(true, std::memory_order_release);
    for (int tries = 0; tries < 50 && !end_ru_done_.load(std::memory_order_acquire); ++tries) {
        if (server_gone_.load(std::memory_order_acquire)) break;
        ::usleep(2000);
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

    for (int i = 0; i < 7; ++i) {
        out_stats.hist[i] = hist_[i].load(std::memory_order_relaxed);
    }
    const uint32_t sc = spike_count_.load(std::memory_order_relaxed);
    out_stats.spike_count = (sc < 16u) ? sc : 16u;
    for (uint32_t i = 0; i < out_stats.spike_count; ++i) {
        out_stats.spikes[i] = spikes_[i];
    }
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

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

#ifndef OLMS_ENGINE_JACK_BACKEND_HPP
#define OLMS_ENGINE_JACK_BACKEND_HPP

#include "backend/audio_backend.hpp"

#include <string>
#include <jack/jack.h>
#include <sys/resource.h>

namespace olms::backend {

// Primary JACK2 AudioBackend.
// Client name ("olms-engine") MUST differ from JACK server name ("olms"),
// and always opens with JackNoStartServer.
class JackBackend final : public AudioBackend {
public:
    JackBackend(std::string server_name, uint32_t duration_sec) noexcept;
    ~JackBackend() override;

    bool run(graph::MixerEngine& engine,
             const std::atomic<bool>& stop_flag,
             BackendStats& out_stats) noexcept override;

private:
    static int process_cb(jack_nframes_t nframes, void* arg) noexcept;
    static int xrun_cb(void* arg) noexcept;
    static void shutdown_cb(void* arg) noexcept;

    std::string server_name_;
    uint32_t duration_sec_;
    jack_client_t* client_{nullptr};
    graph::MixerEngine* engine_{nullptr};
    jack_port_t* in_ports_[48]{};
    jack_port_t* out_l_{nullptr};
    jack_port_t* out_r_{nullptr};

    alignas(64) std::atomic<uint64_t> blocks_{0};
    alignas(64) std::atomic<uint64_t> xruns_{0};
    alignas(64) std::atomic<bool> server_gone_{false};
    alignas(64) std::atomic<uint64_t> sum_ns_{0};
    alignas(64) std::atomic<uint64_t> min_ns_{UINT64_MAX};
    alignas(64) std::atomic<uint64_t> max_ns_{0};
    alignas(64) std::atomic<uint64_t> hist_[7]{};
    SpikeSample spikes_[16]{};
    alignas(64) std::atomic<uint32_t> spike_count_{0};

    // One-shot lifecycle state (getrusage called strictly twice: warm-up end + final block)
    alignas(64) std::atomic<bool> first_rt_init_{false};
    alignas(64) std::atomic<bool> armed_{false};
    alignas(64) std::atomic<bool> capture_start_ru_{false};
    alignas(64) std::atomic<bool> capture_end_ru_{false};
    alignas(64) std::atomic<bool> end_ru_done_{false};

    alignas(64) std::atomic<int> cb_core_{-1};
    std::atomic<int> cb_policy_{0};
    std::atomic<int> cb_prio_{0};
    struct rusage ru_start_{};
    struct rusage ru_end_{};
};

} // namespace olms::backend

#endif // OLMS_ENGINE_JACK_BACKEND_HPP

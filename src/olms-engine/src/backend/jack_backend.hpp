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

#include <atomic>
#include <cstdint>
#include <string>

#include <jack/jack.h>
#include <sys/resource.h>

namespace olms::backend {

// Primary JACK2 AudioBackend exposing full canonical OLMS 48ch/48bus + Media A/B
// + TalkBack + Monitor/Solo ports. Client name is always "olms-engine" (distinct
// from JACK server name "olms") with JackNoStartServer.
class JackBackend final : public AudioBackend {
public:
    JackBackend(std::string server_name,
                uint32_t duration_sec,
                bool scene_churn = false,
                int cb_core = 2,
                int io_core = 0,
                bool auto_connect = false,
                uint32_t net_insert_slots = 0,
                uint32_t slave_tap_count = 0) noexcept;
    ~JackBackend() override;

    bool run(graph::MixerEngine& engine,
             const std::atomic<bool>& stop_flag,
             BackendStats& out_stats) noexcept override;

private:
    static int process_cb(jack_nframes_t nframes, void* arg) noexcept;
    static int xrun_cb(void* arg) noexcept;
    static void shutdown_cb(void* arg) noexcept;
    static void port_connect_cb(jack_port_id_t a, jack_port_id_t b, int connect, void* arg) noexcept;
    void refresh_net_insert_conn_masks() noexcept;

    std::string server_name_;
    uint32_t duration_sec_{60};
    bool scene_churn_{false};
    int cb_core_target_{2};
    int io_core_target_{0};
    bool auto_connect_{false};
    uint32_t net_insert_slots_{0};
    uint32_t slave_tap_count_{0};

    jack_client_t* client_{nullptr};
    graph::MixerEngine* engine_{nullptr};

    // Input ports: 48ch + Media A L/R + Media B L/R + TalkBack
    jack_port_t* in_ports_[48]{};
    jack_port_t* media_a_in_[2]{};
    jack_port_t* media_b_in_[2]{};
    jack_port_t* talkback_in_{nullptr};
    jack_port_t* talkback_b_in_{nullptr};

    // Output ports: Master L/R + Monitor L/R + Monitor B L/R + Aux 1..16 + Matrix 1..8 L/R
    jack_port_t* master_out_[2]{};
    jack_port_t* monitor_out_[2]{};
    jack_port_t* monitor_b_out_[2]{};
    jack_port_t* aux_out_[16]{};
    jack_port_t* matrix_out_[16]{};
    jack_port_t* slave_tap_out_[48]{};
    jack_port_t* net_ins_send_[ProcessBuffers::kMaxNetInserts][2]{};
    jack_port_t* net_ins_ret_pri_[ProcessBuffers::kMaxNetInserts][2]{};
    jack_port_t* net_ins_ret_stb_[ProcessBuffers::kMaxNetInserts][2]{};
    std::atomic<uint32_t> net_ins_pri_conn_mask_{0};
    std::atomic<uint32_t> net_ins_stb_conn_mask_{0};

    alignas(64) std::atomic<uint64_t> blocks_{0};
    alignas(64) std::atomic<uint64_t> xruns_{0};
    alignas(64) std::atomic<uint64_t> sum_ns_{0};
    alignas(64) std::atomic<uint64_t> min_ns_{UINT64_MAX};
    alignas(64) std::atomic<uint64_t> max_ns_{0};
    alignas(64) std::atomic<uint64_t> window_max_ns_{0};
    std::atomic<uint64_t> hist_[7]{};
    SpikeSample spikes_[16]{};
    std::atomic<uint32_t> spike_count_{0};

    alignas(64) std::atomic<bool> server_gone_{false};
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

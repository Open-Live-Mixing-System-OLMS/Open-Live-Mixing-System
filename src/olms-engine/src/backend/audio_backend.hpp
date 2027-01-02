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

#ifndef OLMS_ENGINE_AUDIO_BACKEND_HPP
#define OLMS_ENGINE_AUDIO_BACKEND_HPP

#include <atomic>
#include <cstdint>

namespace olms::graph {
class MixerEngine;
}

namespace olms::backend {

struct ProcessBuffers {
    const float* ch_in[48]{};
    const float* media_a_in[2]{};
    const float* media_b_in[2]{};
    const float* talkback_in{nullptr};
    const float* talkback_b_in{nullptr}; // Dormant ADR-014 Dual-Engineer MON TalkBack

    float* master_out[2]{};
    float* monitor_out[2]{};
    float* monitor_b_out[2]{};           // Dormant ADR-014 Dual-Engineer MON cue bus
    float* aux_out[16]{};
    float* matrix_out[16]{}; // 8 stereo L/R pairs: [2*m], [2*m+1]

    // Optional P3-01 DSP Farm stereo network insert pairs (0..8)
    static constexpr uint32_t kMaxNetInserts = 8;
    float* net_ins_send[kMaxNetInserts][2]{};
    const float* net_ins_ret_pri[kMaxNetInserts][2]{};
    const float* net_ins_ret_stb[kMaxNetInserts][2]{};
    uint32_t net_ins_pri_conn_mask{0};
    uint32_t net_ins_stb_conn_mask{0};
    uint32_t net_insert_count{0};

    // Optional Slave stagebox Pre-DSP / PostInstrumentFx upstream taps (0..48)
    float* slave_tap_out[48]{};
    uint32_t slave_tap_count{0};
};

struct SpikeSample {
    uint64_t block_idx{0};
    uint64_t dt_ns{0};
    uint64_t ts_ns{0};
};

struct BackendStats {
    uint64_t blocks_processed{0};
    uint64_t xruns{0};
    double min_us{0.0};
    double avg_us{0.0};
    double p99_us{0.0};
    double max_us{0.0};
    double jack_cpu_load_avg{0.0};
    double jack_cpu_load_max{0.0};
    double rss_mb{0.0};

    // 7-bucket block_us histogram:
    //   [0]: <100, [1]: 100-200, [2]: 200-300, [3]: 300-500,
    //   [4]: 500-1000, [5]: 1000-2000, [6]: >=2000 us
    uint64_t hist[7]{};

    // First 16 blocks exceeding 500 us (lock-free, zero alloc)
    SpikeSample spikes[16]{};
    uint32_t spike_count{0};

    // Actual JACK RT callback thread placement & steady-state rusage delta
    int cb_core{-1};
    int cb_policy{0};
    int cb_prio{0};
    long rt_minflt{0};
    long rt_majflt{0};
    long rt_nvcsw{0};
    long rt_nivcsw{0};
};

// Abstract AudioBackend interface (JACK2 primary; DummyBackend for CI).
class AudioBackend {
public:
    virtual ~AudioBackend() = default;
    virtual bool run(graph::MixerEngine& engine,
                     const std::atomic<bool>& stop_flag,
                     BackendStats& out_stats) noexcept = 0;
};

} // namespace olms::backend

#endif // OLMS_ENGINE_AUDIO_BACKEND_HPP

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

#ifndef OLMS_ENGINE_MIXER_ENGINE_HPP
#define OLMS_ENGINE_MIXER_ENGINE_HPP

#include <array>
#include <cstdint>
#include <string>

#include <crill/seqlock_object.h>

#include "dsp/channel_strip.hpp"
#include "fx/stereo_fx_rack.hpp"
#include "graph/futex_worker.hpp"
#include "matrix/sparse_matrix.hpp"
#include "recorder/rf64_recorder.hpp"

namespace olms::graph {

struct EngineConfig {
    uint32_t sample_rate{48000};
    uint32_t max_block{64};
    bool dual_core{true};
    int worker_core{3};
    int worker_fifo_prio{70};
    int io_core{0};
    bool passthrough_ch0{false};
};

struct MeterSnapshot {
    uint64_t block_counter{0};
    float ch_peak[48]{};
    float master_l_peak{0.0f};
    float master_r_peak{0.0f};
};

// Complete 48ch/48bus clean-room OLMS Gate 1 RT audio graph:
//   Stage 1 (parallel): 48 mono strips (Core 2: 0..24, Core 3: 25..47)
//   Stage 2 (parallel): SparseMatrix pull + 8 stereo FX (Core 2: Aux+Grp+FX0..3, Core 3: FX4..7+Mtx)
//   Stage 3 (Core 2):   Main Mix -> Master -> output L/R + RF64 SPSC push + SeqLock meter publish
class MixerEngine {
public:
    static constexpr uint32_t kNumChannels = 48;
    static constexpr uint32_t kNumAux = 16;
    static constexpr uint32_t kNumGroups = 16;
    static constexpr uint32_t kNumFx = 8;
    static constexpr uint32_t kNumMatrix = 8;
    static constexpr uint32_t kMaxBlock = 256;

    // Matrix buffer index layout (see SparseMatrix::build_canonical_48x48_routing)
    static constexpr uint32_t kNumMatrixSrc = 48 + 32 + 16 + 2; // 98
    static constexpr uint32_t kNumMatrixDst = 16 + 32 + 16 + 16 + 2; // 82

    MixerEngine() = default;
    ~MixerEngine();

    MixerEngine(const MixerEngine&) = delete;
    MixerEngine& operator=(const MixerEngine&) = delete;

    bool init(const EngineConfig& cfg) noexcept;
    bool start_workers() noexcept;
    void stop_workers() noexcept;

    bool start_recording(const std::string& path) noexcept;
    void stop_recording() noexcept;

    // Strictly zero-allocation RT block entry.
    void process_block(const float* const* inputs,
                       float* out_l,
                       float* out_r,
                       uint32_t nframes) noexcept;

    bool try_read_meters(MeterSnapshot& out) const noexcept { return meters_.try_load(out); }
    uint64_t recorder_dropped_blocks() const noexcept { return recorder_.dropped_blocks(); }
    uint64_t recorder_frames_written() const noexcept { return recorder_.frames_written(); }
    int io_core_actual() const noexcept { return recorder_.io_core_actual(); }
    WorkerInfo worker_info() const noexcept { return worker_.worker_info(); }
    size_t matrix_send_count() const noexcept { return matrix_.send_count(); }
    size_t logical_send_count() const noexcept { return logical_sends_; }

    // Accessors for targeted tests
    dsp::ChannelStrip& strip(uint32_t ch) noexcept { return strips_[ch]; }
    matrix::SparseMatrix& matrix() noexcept { return matrix_; }
    fx::StereoFxRack& fx_rack() noexcept { return fx_rack_; }

private:
    static void worker_stage1(void* ctx, uint32_t nframes) noexcept;
    static void worker_stage2(void* ctx, uint32_t nframes) noexcept;
    void run_stage1_range(uint32_t begin, uint32_t end, uint32_t nframes) noexcept;
    void run_fx_range(uint32_t begin, uint32_t end, uint32_t nframes) noexcept;

    EngineConfig cfg_{};
    size_t logical_sends_{0};
    uint64_t block_counter_{0};
    bool initialized_{false};

    // Active input pointer table valid during a single process_block call
    const float* const* cur_inputs_{nullptr};

    alignas(64) std::array<dsp::ChannelStrip, kNumChannels> strips_{};
    matrix::SparseMatrix matrix_{};
    fx::StereoFxRack fx_rack_{};
    recorder::Rf64Recorder recorder_{};
    FutexWorker worker_{};
    alignas(64) crill::seqlock_object<MeterSnapshot> meters_{};

    // Pre-allocated, cache-line-aligned audio buffers (zero runtime alloc)
    alignas(64) float ch_out_[kNumChannels][kMaxBlock]{};
    alignas(64) float aux_buf_[kNumAux][kMaxBlock]{};
    alignas(64) float grp_buf_[kNumGroups * 2][kMaxBlock]{};
    alignas(64) float fx_in_[kNumFx * 2][kMaxBlock]{};
    alignas(64) float fx_out_[kNumFx * 2][kMaxBlock]{};
    alignas(64) float mtx_buf_[kNumMatrix * 2][kMaxBlock]{};
    alignas(64) float main_buf_[2][kMaxBlock]{};
    alignas(64) float silence_buf_[kMaxBlock]{};

    const float* matrix_src_ptrs_[kNumMatrixSrc]{};
    float* matrix_dst_ptrs_[kNumMatrixDst]{};
};

} // namespace olms::graph

#endif // OLMS_ENGINE_MIXER_ENGINE_HPP

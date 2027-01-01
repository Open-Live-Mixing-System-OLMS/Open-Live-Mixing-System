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

#include "graph/mixer_engine.hpp"
#include "rt/rt_utils.hpp"

#include <cmath>
#include <cstring>

#include <lsp-plug.in/dsp/dsp.h>

namespace olms::graph {

MixerEngine::~MixerEngine() {
    stop_recording();
    stop_workers();
    if (initialized_) {
        for (auto& s : strips_) {
            s.destroy();
        }
        initialized_ = false;
    }
}

bool MixerEngine::init(const EngineConfig& cfg) noexcept {
    cfg_ = cfg;
    rt::enable_ftz_daz();

    // Initialize runtime CPU SIMD dispatch inside lsp-dsp-lib
    lsp::dsp::init();

    // Pre-fault all audio buffers
    std::memset(ch_out_, 0, sizeof(ch_out_));
    std::memset(aux_buf_, 0, sizeof(aux_buf_));
    std::memset(grp_buf_, 0, sizeof(grp_buf_));
    std::memset(fx_in_, 0, sizeof(fx_in_));
    std::memset(fx_out_, 0, sizeof(fx_out_));
    std::memset(mtx_buf_, 0, sizeof(mtx_buf_));
    std::memset(main_buf_, 0, sizeof(main_buf_));
    std::memset(silence_buf_, 0, sizeof(silence_buf_));

    // Wire sparse matrix source pointer table
    for (uint32_t i = 0; i < kNumChannels; ++i) {
        matrix_src_ptrs_[i] = ch_out_[i];
    }
    for (uint32_t i = 0; i < kNumGroups * 2; ++i) {
        matrix_src_ptrs_[48 + i] = grp_buf_[i];
    }
    for (uint32_t i = 0; i < kNumFx * 2; ++i) {
        matrix_src_ptrs_[80 + i] = fx_out_[i];
    }
    matrix_src_ptrs_[96] = main_buf_[0];
    matrix_src_ptrs_[97] = main_buf_[1];

    // Wire sparse matrix destination pointer table
    for (uint32_t i = 0; i < kNumAux; ++i) {
        matrix_dst_ptrs_[i] = aux_buf_[i];
    }
    for (uint32_t i = 0; i < kNumGroups * 2; ++i) {
        matrix_dst_ptrs_[16 + i] = grp_buf_[i];
    }
    for (uint32_t i = 0; i < kNumFx * 2; ++i) {
        matrix_dst_ptrs_[48 + i] = fx_in_[i];
    }
    for (uint32_t i = 0; i < kNumMatrix * 2; ++i) {
        matrix_dst_ptrs_[64 + i] = mtx_buf_[i];
    }
    matrix_dst_ptrs_[80] = main_buf_[0];
    matrix_dst_ptrs_[81] = main_buf_[1];

    for (uint32_t ch = 0; ch < kNumChannels; ++ch) {
        if (!strips_[ch].init(static_cast<double>(cfg_.sample_rate))) {
            return false;
        }
    }

    auto routing = matrix::SparseMatrix::build_canonical_48x48_routing(&logical_sends_);
    matrix_.init(kNumMatrixDst, routing);

    if (!fx_rack_.init(static_cast<double>(cfg_.sample_rate))) {
        return false;
    }

    if (!recorder_.init(cfg_.sample_rate)) {
        return false;
    }

    block_counter_ = 0;
    initialized_ = true;
    return true;
}

bool MixerEngine::start_workers() noexcept {
    if (!cfg_.dual_core) {
        return true;
    }
    return worker_.start(cfg_.worker_core, cfg_.worker_fifo_prio);
}

void MixerEngine::stop_workers() noexcept {
    worker_.stop();
}

bool MixerEngine::start_recording(const std::string& path) noexcept {
    return recorder_.start(path, cfg_.io_core);
}

void MixerEngine::stop_recording() noexcept {
    recorder_.stop();
}

void MixerEngine::run_stage1_range(uint32_t begin, uint32_t end, uint32_t nframes) noexcept {
    for (uint32_t ch = begin; ch < end; ++ch) {
        const float* in = (cur_inputs_ && cur_inputs_[ch]) ? cur_inputs_[ch] : silence_buf_;
        strips_[ch].process(in, ch_out_[ch], nframes);
    }
}

void MixerEngine::run_fx_range(uint32_t begin, uint32_t end, uint32_t nframes) noexcept {
    for (uint32_t f = begin; f < end; ++f) {
        fx_rack_.process_slot(
            f,
            fx_in_[f * 2], fx_in_[f * 2 + 1],
            fx_out_[f * 2], fx_out_[f * 2 + 1],
            nframes);
    }
}

void MixerEngine::worker_stage1(void* ctx, uint32_t nframes) noexcept {
    auto* self = static_cast<MixerEngine*>(ctx);
    self->run_stage1_range(25, kNumChannels, nframes);
}

void MixerEngine::worker_stage2(void* ctx, uint32_t nframes) noexcept {
    auto* self = static_cast<MixerEngine*>(ctx);
    // Worker handles FX slots 4..7 (pull inputs + run DSP) and Matrix buses 0..7
    self->matrix_.pull_range(self->matrix_src_ptrs_, self->matrix_dst_ptrs_, 56, 64, nframes);
    self->run_fx_range(4, kNumFx, nframes);
    self->matrix_.pull_range(self->matrix_src_ptrs_, self->matrix_dst_ptrs_, 64, 80, nframes);
}

void MixerEngine::process_block(const float* const* inputs,
                                float* out_l,
                                float* out_r,
                                uint32_t nframes) noexcept {
    if (!initialized_ || nframes == 0 || nframes > kMaxBlock) {
        return;
    }

    rt::enable_ftz_daz();
    cur_inputs_ = inputs;

    const bool use_worker = cfg_.dual_core && worker_.is_running();

    // Stage 1: 48 independent mono channel strips
    if (use_worker) {
        worker_.dispatch(&MixerEngine::worker_stage1, this, nframes);
        run_stage1_range(0, 25, nframes);
        worker_.wait();
    } else {
        run_stage1_range(0, kNumChannels, nframes);
    }

    // Barrier 1 -> Stage 2: Output-pull sparse matrix + 8 stereo FX (4+4 split)
    if (use_worker) {
        worker_.dispatch(&MixerEngine::worker_stage2, this, nframes);
        // Core 2 handles Aux 0..15, Group 0..15, FX 0..3 inputs + FX 0..3 DSP
        matrix_.pull_range(matrix_src_ptrs_, matrix_dst_ptrs_, 0, 56, nframes);
        run_fx_range(0, 4, nframes);
        worker_.wait();
    } else {
        matrix_.pull_range(matrix_src_ptrs_, matrix_dst_ptrs_, 0, 80, nframes);
        run_fx_range(0, kNumFx, nframes);
    }

    // Barrier 2 -> Stage 3 (Core 2): Main Mix L/R pull -> Master outputs
    matrix_.pull_range(matrix_src_ptrs_, matrix_dst_ptrs_, 80, 82, nframes);

    float pk_l = 0.0f;
    float pk_r = 0.0f;
    for (uint32_t i = 0; i < nframes; ++i) {
        const float sl = main_buf_[0][i];
        const float sr = main_buf_[1][i];
        if (out_l) {
            out_l[i] = (cfg_.passthrough_ch0 && inputs && inputs[0]) ? inputs[0][i] : sl;
        }
        if (out_r) {
            out_r[i] = sr;
        }
        const float al = std::fabs(sl);
        const float ar = std::fabs(sr);
        if (al > pk_l) pk_l = al;
        if (ar > pk_r) pk_r = ar;
    }

    // Wait-free enqueue to Core 0 RF64 recorder ring (if active)
    if (recorder_.is_recording() && inputs) {
        recorder_.try_push_block(inputs, nframes);
    }

    // Wait-free SeqLock telemetry publish (off-RT readers use try_load)
    MeterSnapshot snap{};
    snap.block_counter = ++block_counter_;
    for (uint32_t ch = 0; ch < kNumChannels; ++ch) {
        snap.ch_peak[ch] = strips_[ch].peak_level();
    }
    snap.master_l_peak = pk_l;
    snap.master_r_peak = pk_r;
    meters_.store(snap);

    cur_inputs_ = nullptr;
}

} // namespace olms::graph

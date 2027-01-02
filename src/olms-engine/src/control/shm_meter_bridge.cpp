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

#include "control/shm_meter_bridge.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "graph/mixer_engine.hpp"

namespace olms::control {

ShmMeterBridge::~ShmMeterBridge() {
    close();
}

bool ShmMeterBridge::open_writer(const std::string& shm_name, uint32_t sample_rate) noexcept {
    close();
    if (shm_name.empty() || shm_name[0] != '/') {
        std::fprintf(stderr, "ShmMeterBridge: shm_name must start with /\n");
        return false;
    }

    fd_ = shm_open(shm_name.c_str(), O_CREAT | O_RDWR, 0664);
    if (fd_ >= 0) ::fchmod(fd_, 0664);
    if (fd_ < 0) {
        std::fprintf(stderr, "ShmMeterBridge: shm_open(%s) failed: %s\n",
                     shm_name.c_str(), std::strerror(errno));
        return false;
    }
    if (ftruncate(fd_, static_cast<off_t>(sizeof(ShmMeterBlock))) != 0) {
        ::close(fd_);
        fd_ = -1;
        shm_unlink(shm_name.c_str());
        return false;
    }

    void* p = mmap(nullptr, sizeof(ShmMeterBlock), PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (p == MAP_FAILED) {
        ::close(fd_);
        fd_ = -1;
        shm_unlink(shm_name.c_str());
        return false;
    }

    block_ = static_cast<ShmMeterBlock*>(p);
    std::memset(block_, 0, sizeof(ShmMeterBlock));
    mlock(block_, sizeof(ShmMeterBlock)); // best-effort
    block_->magic = kMeterShmMagic;
    block_->version = kMeterShmVersion;
    block_->seq.store(0, std::memory_order_release);
    shm_name_ = shm_name;
    sample_rate_ = sample_rate;
    return true;
}

void ShmMeterBridge::close() noexcept {
    if (block_) {
        munmap(block_, sizeof(ShmMeterBlock));
        block_ = nullptr;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    if (!shm_name_.empty()) {
        shm_unlink(shm_name_.c_str());
        shm_name_.clear();
    }
}

void ShmMeterBridge::publish_rt(const graph::MeterSnapshot& snap,
                                uint32_t active_tier_ch,
                                uint32_t engine_mode,
                                uint32_t sandbox_fault_mask,
                                uint64_t xrun_count,
                                float cpu_load_pct,
                                float cb_max_us_window,
                                uint64_t cb_spike_count,
                                uint64_t sandbox_fault_count,
                                uint64_t sandbox_restart_count) noexcept {
    if (__builtin_expect(!block_, 0)) return;

    const uint64_t s = block_->seq.load(std::memory_order_relaxed);
    block_->seq.store(s + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);

    ShmMeterPayload& p = block_->payload;
    p.block_counter = snap.block_counter;
    p.scene_generation = snap.scene_generation;
    p.xrun_count = xrun_count;
    p.sample_rate = sample_rate_;
    p.active_tier_ch = active_tier_ch;
    p.engine_mode = engine_mode;
    p.sandbox_fault_mask = sandbox_fault_mask;
    p.cpu_load_pct = cpu_load_pct;
    std::memcpy(p.ch_peak, snap.ch_peak, sizeof(p.ch_peak));
    std::memcpy(p.ch_gate_gr, snap.ch_gate_gr, sizeof(p.ch_gate_gr));
    std::memcpy(p.ch_comp_gr, snap.ch_comp_gr, sizeof(p.ch_comp_gr));
    std::memcpy(p.aux_peak, snap.aux_peak, sizeof(p.aux_peak));
    std::memcpy(p.grp_peak, snap.grp_peak, sizeof(p.grp_peak));
    std::memcpy(p.mtx_peak, snap.mtx_peak, sizeof(p.mtx_peak));
    std::memcpy(p.media_a_peak, snap.media_a_peak, sizeof(p.media_a_peak));
    std::memcpy(p.media_b_peak, snap.media_b_peak, sizeof(p.media_b_peak));
    p.talkback_peak = snap.talkback_peak;
    p.main_l_peak = snap.main_l_peak;
    p.main_r_peak = snap.main_r_peak;
    p.master_l_peak = snap.master_l_peak;
    p.master_r_peak = snap.master_r_peak;
    p.master_lim_gr = snap.master_lim_gr;
    p.monitor_l_peak = snap.monitor_l_peak;
    p.monitor_r_peak = snap.monitor_r_peak;
    p.cb_max_us_window = cb_max_us_window;
    p.cb_spike_count = cb_spike_count;
    p.sandbox_fault_count = sandbox_fault_count;
    p.sandbox_restart_count = sandbox_restart_count;

    block_->seq.store(s + 2, std::memory_order_release);
}

ShmMeterReader::~ShmMeterReader() {
    close();
}

bool ShmMeterReader::open_reader(const std::string& shm_name) noexcept {
    close();
    fd_ = shm_open(shm_name.c_str(), O_RDONLY, 0);
    if (fd_ < 0) return false;
    void* p = mmap(nullptr, sizeof(ShmMeterBlock), PROT_READ, MAP_SHARED, fd_, 0);
    if (p == MAP_FAILED) {
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    const auto* b = static_cast<const ShmMeterBlock*>(p);
    if (b->magic != kMeterShmMagic || b->version != kMeterShmVersion) {
        munmap(p, sizeof(ShmMeterBlock));
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    block_ = b;
    return true;
}

void ShmMeterReader::close() noexcept {
    if (block_) {
        munmap(const_cast<ShmMeterBlock*>(block_), sizeof(ShmMeterBlock));
        block_ = nullptr;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

bool ShmMeterReader::try_read(ShmMeterPayload& out) const noexcept {
    if (!block_) return false;
    const uint64_t s1 = block_->seq.load(std::memory_order_acquire);
    if (s1 & 1ULL) return false; // writer in progress
    std::memcpy(&out, &block_->payload, sizeof(out));
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t s2 = block_->seq.load(std::memory_order_relaxed);
    return s1 == s2;
}

} // namespace olms::control

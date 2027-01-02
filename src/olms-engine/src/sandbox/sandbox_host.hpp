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

#ifndef OLMS_ENGINE_SANDBOX_HOST_HPP
#define OLMS_ENGINE_SANDBOX_HOST_HPP

#include <atomic>
#include <cstdint>
#include <mutex>
#include <pthread.h>
#include <string>
#include <unordered_map>
#include <vector>

#include "plugins/plugin_host_common.hpp"
#include "sandbox/sandbox_shm.hpp"

namespace olms::sandbox {

struct SandboxConfig {
    std::string sandbox_bin{};
    plugins::PluginFormat format{plugins::PluginFormat::CLAP};
    std::string path_or_uri{};
    uint32_t plugin_index{0};
    plugins::ChannelWidth width{plugins::ChannelWidth::Stereo};
    SandboxMode mode{SandboxMode::ZeroBlockSync};
    double sample_rate{48000.0};
    uint32_t max_block{64};
    uint32_t timeout_us{kSandboxDefaultTimeoutUs}; // strictly < 450 us
    uint32_t max_restarts{5};
    int worker_rt_core{-1};
    int worker_rt_prio{0};
};

// Host-side supervisor for an out-of-process olms-plugin-sandbox child.
//   - memfd SHM + cross-process SYS_futex (NO _PRIVATE)
//   - AF_UNIX SOCK_SEQPACKET + SCM_RIGHTS FD passing
//   - pidfd watchdog thread on Core 0 with state-replay auto-restart
//   - RT-safe 5 ms (240-sample) anti-click bypass/recovery circuit breaker
class SandboxHost {
public:
    static constexpr uint32_t kBypassRampSamples = 240; // 5 ms @ 48 kHz

    SandboxHost() noexcept = default;
    ~SandboxHost();

    SandboxHost(const SandboxHost&) = delete;
    SandboxHost& operator=(const SandboxHost&) = delete;

    bool start(const SandboxConfig& cfg) noexcept;
    void stop() noexcept;

    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    bool is_healthy() const noexcept { return healthy_.load(std::memory_order_acquire); }
    uint32_t latency_samples() const noexcept;
    uint32_t plugin_latency_samples() const noexcept { return plugin_latency_; }
    SandboxMode mode() const noexcept { return cfg_.mode; }
    pid_t child_pid() const noexcept { return child_pid_.load(std::memory_order_acquire); }

    uint64_t fault_count() const noexcept { return fault_count_.load(std::memory_order_relaxed); }
    uint64_t timeout_count() const noexcept { return timeout_count_.load(std::memory_order_relaxed); }
    uint64_t nan_fault_count() const noexcept { return nan_fault_count_.load(std::memory_order_relaxed); }
    uint64_t restart_count() const noexcept { return restart_count_.load(std::memory_order_relaxed); }

    // Off-RT parameter write (also cached for state replay across auto-restart).
    bool set_param(uint32_t param_id, float value) noexcept;
    // Off-RT snapshot of plugin state via CLAP_EXT_STATE inside sandbox.
    bool snapshot_state() noexcept;

    // RT audio entry points (zero heap alloc, zero mutex, click-free bypass on fault).
    void process_mono(float* buf, uint32_t nframes) noexcept;
    void process_stereo(float* buf_l, float* buf_r, uint32_t nframes) noexcept;

    static void rt_mono_thunk(void* ctx, float* buf, uint32_t nframes) noexcept;
    static void rt_stereo_thunk(void* ctx, float* buf_l, float* buf_r, uint32_t nframes) noexcept;

private:
    bool create_shm() noexcept;
    void destroy_shm() noexcept;
    bool spawn_and_load() noexcept;
    void terminate_child() noexcept;
    void replay_state_and_params() noexcept;
    void push_param_shm(uint32_t param_id, float value) noexcept;

    static void* watchdog_entry(void* arg) noexcept;
    void watchdog_loop() noexcept;

    void trip_fault_rt(bool is_timeout, bool is_nan, const float* dry_l, const float* dry_r) noexcept;
    void apply_bypass_or_crossfade_rt(float* out_l,
                                      float* out_r,
                                      const float* dry_l,
                                      const float* dry_r,
                                      const float* wet_l,
                                      const float* wet_r,
                                      bool have_wet,
                                      uint32_t nframes,
                                      bool stereo) noexcept;

    SandboxConfig cfg_{};
    int memfd_{-1};
    SandboxShm* shm_{nullptr};
    std::atomic<int> ctrl_fd_{-1};
    std::atomic<int> pidfd_{-1};
    std::atomic<pid_t> child_pid_{-1};
    uint32_t plugin_latency_{0};

    std::atomic<bool> running_{false};
    std::atomic<bool> healthy_{false};
    std::atomic<bool> stop_watchdog_{false};
    std::atomic<bool> reset_seq_req_{false};
    std::atomic<uint32_t> rt_in_shm_{0};
    std::atomic<uint32_t> rt_fault_seq_{0};
    uint32_t handled_fault_seq_{0};

    std::atomic<uint64_t> fault_count_{0};
    std::atomic<uint64_t> timeout_count_{0};
    std::atomic<uint64_t> nan_fault_count_{0};
    std::atomic<uint64_t> restart_count_{0};

    pthread_t watchdog_thread_{};
    bool watchdog_running_{false};

    // Cached state & parameters for auto-restart replay (Core 0 only).
    std::mutex state_mu_{};
    std::vector<uint8_t> saved_state_{};
    std::unordered_map<uint32_t, float> saved_params_{};

    // RT-owned sequence and anti-click bypass ramp state.
    uint32_t next_seq_{0};
    uint32_t prev_seq_{0};
    bool primed_{false};
    float wet_gain_{1.0f};
    float last_wet_[2]{0.0f, 0.0f};
    float residual_[2]{0.0f, 0.0f};
    uint32_t residual_rem_{0};
    alignas(64) float dry_copy_[2][kSandboxMaxBlock]{};
    alignas(64) float wet_copy_[2][kSandboxMaxBlock]{};
};

} // namespace olms::sandbox

#endif // OLMS_ENGINE_SANDBOX_HOST_HPP

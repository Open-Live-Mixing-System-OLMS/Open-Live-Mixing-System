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

#ifndef OLMS_ENGINE_FUTEX_WORKER_HPP
#define OLMS_ENGINE_FUTEX_WORKER_HPP

#include <atomic>
#include <cstdint>
#include <pthread.h>

namespace olms::graph {

using WorkerFn = void (*)(void* ctx, uint32_t nframes) noexcept;

struct WorkerInfo {
    int core{-1};
    int policy{0};
    int prio{0};
    long minflt{0};
    long majflt{0};
    long nvcsw{0};
    long nivcsw{0};
};

// Raw Linux SYS_futex zero-spin single RT helper worker (Core 3, SCHED_FIFO <= JACK).
// Uses FUTEX_WAIT_PRIVATE / FUTEX_WAKE_PRIVATE with waiter_sleeping_ fast-path
// to avoid unnecessary FUTEX_WAKE syscalls when the worker finishes before caller waits.
class FutexWorker {
public:
    FutexWorker() = default;
    ~FutexWorker();

    FutexWorker(const FutexWorker&) = delete;
    FutexWorker& operator=(const FutexWorker&) = delete;

    // Starts the pinned worker thread (must be called after parent thread pinning).
    bool start(int core_id, int fifo_priority) noexcept;
    void stop() noexcept;

    // Dispatches a job to the worker thread (non-blocking wake).
    void dispatch(WorkerFn fn, void* ctx, uint32_t nframes) noexcept;

    // Waits on done_gen_ via FUTEX_WAIT_PRIVATE (0% busy-spin).
    void wait() noexcept;

    bool is_running() const noexcept { return running_.load(std::memory_order_relaxed); }
    WorkerInfo worker_info() const noexcept;

private:
    static void* thread_entry(void* arg) noexcept;
    void run_loop() noexcept;

    pthread_t thread_{};
    int core_id_{-1};
    int fifo_priority_{0};
    std::atomic<bool> running_{false};

    // Separate cache lines to eliminate false sharing between caller and worker.
    alignas(64) std::atomic<uint32_t> req_gen_{0};
    alignas(64) std::atomic<uint32_t> done_gen_{0};
    alignas(64) std::atomic<uint32_t> waiter_sleeping_{0};
    alignas(64) std::atomic<uint32_t> stop_flag_{0};

    alignas(64) WorkerFn pending_fn_{nullptr};
    void* pending_ctx_{nullptr};
    uint32_t pending_nframes_{0};
    uint32_t dispatched_gen_{0};

    alignas(64) std::atomic<int> actual_core_{-1};
    std::atomic<int> actual_policy_{0};
    std::atomic<int> actual_prio_{0};
    std::atomic<long> final_minflt_{0};
    std::atomic<long> final_majflt_{0};
    std::atomic<long> final_nvcsw_{0};
    std::atomic<long> final_nivcsw_{0};
};

} // namespace olms::graph

#endif // OLMS_ENGINE_FUTEX_WORKER_HPP

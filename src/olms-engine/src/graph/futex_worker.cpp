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

#include "graph/futex_worker.hpp"
#include "rt/rt_utils.hpp"

#include <linux/futex.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace olms::graph {

namespace {

inline void futex_wait_private(std::atomic<uint32_t>* addr, uint32_t expected) noexcept {
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAIT_PRIVATE, expected,
            nullptr, nullptr, 0);
}

inline void futex_wake_private(std::atomic<uint32_t>* addr, int count) noexcept {
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAKE_PRIVATE, count,
            nullptr, nullptr, 0);
}

} // namespace

FutexWorker::~FutexWorker() {
    stop();
}

bool FutexWorker::start(int core_id, int fifo_priority) noexcept {
    if (running_.load(std::memory_order_relaxed)) {
        return true;
    }
    core_id_ = core_id;
    fifo_priority_ = fifo_priority;
    stop_flag_.store(0, std::memory_order_relaxed);
    req_gen_.store(0, std::memory_order_relaxed);
    done_gen_.store(0, std::memory_order_relaxed);
    waiter_sleeping_.store(0, std::memory_order_relaxed);
    dispatched_gen_ = 0;

    actual_core_.store(-1, std::memory_order_relaxed);
    actual_policy_.store(0, std::memory_order_relaxed);
    actual_prio_.store(0, std::memory_order_relaxed);

    if (pthread_create(&thread_, nullptr, &FutexWorker::thread_entry, this) != 0) {
        return false;
    }
    running_.store(true, std::memory_order_release);
    return true;
}

void FutexWorker::stop() noexcept {
    if (!running_.load(std::memory_order_relaxed)) {
        return;
    }
    stop_flag_.store(1, std::memory_order_release);
    req_gen_.fetch_add(1, std::memory_order_release);
    futex_wake_private(&req_gen_, 1);
    pthread_join(thread_, nullptr);
    running_.store(false, std::memory_order_release);
}

WorkerInfo FutexWorker::worker_info() const noexcept {
    WorkerInfo info{};
    info.core = actual_core_.load(std::memory_order_acquire);
    info.policy = actual_policy_.load(std::memory_order_acquire);
    info.prio = actual_prio_.load(std::memory_order_acquire);
    info.minflt = final_minflt_.load(std::memory_order_acquire);
    info.majflt = final_majflt_.load(std::memory_order_acquire);
    info.nvcsw = final_nvcsw_.load(std::memory_order_acquire);
    info.nivcsw = final_nivcsw_.load(std::memory_order_acquire);
    return info;
}

void FutexWorker::dispatch(WorkerFn fn, void* ctx, uint32_t nframes) noexcept {
    pending_fn_ = fn;
    pending_ctx_ = ctx;
    pending_nframes_ = nframes;
    const uint32_t next = dispatched_gen_ + 1;
    dispatched_gen_ = next;
    req_gen_.store(next, std::memory_order_release);
    futex_wake_private(&req_gen_, 1);
}

void FutexWorker::wait() noexcept {
    const uint32_t target = dispatched_gen_;
    // Fast path: already completed before caller entered wait()
    uint32_t cur = done_gen_.load(std::memory_order_acquire);
    if (cur == target) {
        return;
    }
    waiter_sleeping_.store(1, std::memory_order_seq_cst);
    cur = done_gen_.load(std::memory_order_seq_cst);
    while (cur != target) {
        futex_wait_private(&done_gen_, cur);
        cur = done_gen_.load(std::memory_order_seq_cst);
    }
    waiter_sleeping_.store(0, std::memory_order_release);
}

void* FutexWorker::thread_entry(void* arg) noexcept {
    auto* self = static_cast<FutexWorker*>(arg);
    pthread_setname_np(pthread_self(), "olms-rt-w1");
    rt::pin_thread_to_core(self->core_id_);
    rt::set_thread_fifo(self->fifo_priority_);
    rt::enable_ftz_daz();
    rt::prefault_stack_64kb();

    int policy = 0;
    sched_param sp{};
    pthread_getschedparam(pthread_self(), &policy, &sp);
    self->actual_core_.store(sched_getcpu(), std::memory_order_release);
    self->actual_policy_.store(policy, std::memory_order_release);
    self->actual_prio_.store(sp.sched_priority, std::memory_order_release);

    self->run_loop();

    struct rusage ru{};
    if (getrusage(RUSAGE_THREAD, &ru) == 0) {
        self->final_minflt_.store(ru.ru_minflt, std::memory_order_release);
        self->final_majflt_.store(ru.ru_majflt, std::memory_order_release);
        self->final_nvcsw_.store(ru.ru_nvcsw, std::memory_order_release);
        self->final_nivcsw_.store(ru.ru_nivcsw, std::memory_order_release);
    }
    return nullptr;
}

void FutexWorker::run_loop() noexcept {
    uint32_t seen_gen = 0;
    for (;;) {
        uint32_t cur_gen = req_gen_.load(std::memory_order_acquire);
        while (cur_gen == seen_gen) {
            futex_wait_private(&req_gen_, seen_gen);
            cur_gen = req_gen_.load(std::memory_order_acquire);
        }
        seen_gen = cur_gen;

        if (stop_flag_.load(std::memory_order_acquire) != 0) {
            break;
        }

        WorkerFn fn = pending_fn_;
        void* ctx = pending_ctx_;
        const uint32_t nframes = pending_nframes_;
        if (fn != nullptr) {
            fn(ctx, nframes);
        }

        done_gen_.store(seen_gen, std::memory_order_seq_cst);
        if (waiter_sleeping_.load(std::memory_order_seq_cst) != 0) {
            futex_wake_private(&done_gen_, 1);
        }
    }
}

} // namespace olms::graph

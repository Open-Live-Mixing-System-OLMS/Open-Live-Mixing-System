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

#ifndef OLMS_ENGINE_RT_UTILS_HPP
#define OLMS_ENGINE_RT_UTILS_HPP

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <pmmintrin.h>
#include <xmmintrin.h>
#endif

#if defined(__clang__) && __clang_major__ >= 20
#define OLMS_NONBLOCKING [[clang::nonblocking]]
#else
#define OLMS_NONBLOCKING
#endif

namespace olms::rt {

inline void enable_ftz_daz() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    unsigned int mxcsr = _mm_getcsr();
    mxcsr |= 0x8040u; // FTZ (bit 15) + DAZ (bit 6)
    _mm_setcsr(mxcsr);
#endif
}

inline void prefault_stack_64kb() noexcept {
    volatile uint8_t dummy[65536];
    for (size_t i = 0; i < sizeof(dummy); i += 4096) {
        dummy[i] = 0;
    }
    dummy[sizeof(dummy) - 1] = 0;
}

inline bool lock_and_prefault_memory(bool mlock_enabled) noexcept {
    if (!mlock_enabled) {
        return true;
    }
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        return false;
    }
    return true;
}

inline bool pin_thread_to_core(int core_id) noexcept {
    if (core_id < 0) {
        return true;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core_id, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
}

inline bool set_thread_fifo(int priority) noexcept {
    if (priority <= 0) {
        return true;
    }
    sched_param sp{};
    sp.sched_priority = priority;
    return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0;
}

inline double read_rss_mb() noexcept {
    FILE* f = std::fopen("/proc/self/status", "r");
    if (!f) {
        return 0.0;
    }
    char line[256];
    double rss_kb = 0.0;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, "VmRSS:", 6) == 0) {
            unsigned long val = 0;
            if (std::sscanf(line + 6, "%lu", &val) == 1) {
                rss_kb = static_cast<double>(val);
            }
            break;
        }
    }
    std::fclose(f);
    return rss_kb / 1024.0;
}

inline uint64_t monotonic_ns() noexcept {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

} // namespace olms::rt

#endif // OLMS_ENGINE_RT_UTILS_HPP

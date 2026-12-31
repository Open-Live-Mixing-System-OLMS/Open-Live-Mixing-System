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

#pragma once

#include <atomic>
#include <cstddef>
#include <vector>

namespace olms {

// Lock-free single-producer/single-consumer ring buffer for float audio samples.
// Capacity is always rounded up to a power of 2 for cheap masking.
// Safe for use in JACK real-time callbacks (zero locks, zero allocations after init).
class SpscRing {
public:
    explicit SpscRing(std::size_t min_capacity)
        : capacity_(next_pow2(min_capacity)),
          mask_(capacity_ - 1),
          buffer_(capacity_, 0.0f) {}

    std::size_t capacity() const noexcept { return capacity_; }

    std::size_t readable() const noexcept {
        const std::size_t w = write_.load(std::memory_order_acquire);
        const std::size_t r = read_.load(std::memory_order_relaxed);
        return w - r;
    }

    std::size_t writable() const noexcept {
        const std::size_t w = write_.load(std::memory_order_relaxed);
        const std::size_t r = read_.load(std::memory_order_acquire);
        return capacity_ - (w - r);
    }

    void clear() noexcept {
        read_.store(write_.load(std::memory_order_acquire), std::memory_order_release);
    }

    std::size_t push(const float* src, std::size_t count) noexcept {
        const std::size_t w = write_.load(std::memory_order_relaxed);
        const std::size_t r = read_.load(std::memory_order_acquire);
        const std::size_t avail = capacity_ - (w - r);
        const std::size_t n = (count < avail) ? count : avail;
        for (std::size_t i = 0; i < n; ++i) {
            buffer_[(w + i) & mask_] = src[i];
        }
        write_.store(w + n, std::memory_order_release);
        return n;
    }

    std::size_t pop(float* dst, std::size_t count) noexcept {
        const std::size_t r = read_.load(std::memory_order_relaxed);
        const std::size_t w = write_.load(std::memory_order_acquire);
        const std::size_t avail = w - r;
        const std::size_t n = (count < avail) ? count : avail;
        for (std::size_t i = 0; i < n; ++i) {
            dst[i] = buffer_[(r + i) & mask_];
        }
        read_.store(r + n, std::memory_order_release);
        return n;
    }

private:
    static std::size_t next_pow2(std::size_t v) noexcept {
        std::size_t p = 1;
        while (p < v) p <<= 1;
        return p;
    }

    const std::size_t capacity_;
    const std::size_t mask_;
    std::vector<float> buffer_;
    alignas(64) std::atomic<std::size_t> write_{0};
    alignas(64) std::atomic<std::size_t> read_{0};
};

} // namespace olms

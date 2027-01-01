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

#ifndef OLMS_ENGINE_RF64_RECORDER_HPP
#define OLMS_ENGINE_RF64_RECORDER_HPP

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include <pthread.h>

namespace olms::recorder {

// Pre-faulted lock-free SPSC ring + Core 0 POSIX RF64 48ch multitrack writer.
// Strictly NO io_uring (avoids io-wq/SQPOLL jitter on PREEMPT_RT).
class Rf64Recorder {
public:
    static constexpr uint32_t kNumChannels = 48;
    static constexpr uint32_t kBlockFrames = 64;
    static constexpr uint32_t kRingBlocks = 1500; // 2.0 s @ 48 kHz / 64 frames (~18.4 MB)
    static constexpr size_t kChunkBytes = 512 * 1024;
    static constexpr uint64_t kPreallocChunkBytes = 64ULL * 1024ULL * 1024ULL;

    Rf64Recorder() = default;
    ~Rf64Recorder();

    Rf64Recorder(const Rf64Recorder&) = delete;
    Rf64Recorder& operator=(const Rf64Recorder&) = delete;

    // Allocates and pre-faults the 2 s SPSC RAM ring (off-RT).
    bool init(uint32_t sample_rate) noexcept;

    // Opens the RF64 file and starts the Core 0 POSIX I/O writer thread.
    bool start(const std::string& path, int io_core_id = 0) noexcept;
    void stop() noexcept;

    // Wait-free RT enqueue (interleaves 48ch x nframes into ring slot).
    bool try_push_block(const float* const* inputs, uint32_t nframes) noexcept;

    bool is_recording() const noexcept { return recording_.load(std::memory_order_acquire); }
    uint64_t dropped_blocks() const noexcept { return dropped_blocks_.load(std::memory_order_relaxed); }
    uint64_t frames_written() const noexcept { return frames_written_.load(std::memory_order_relaxed); }
    int io_core_actual() const noexcept { return actual_core_.load(std::memory_order_acquire); }

private:
    static void* writer_entry(void* arg) noexcept;
    void writer_loop() noexcept;
    bool write_header(int fd, uint64_t data_bytes) noexcept;
    bool flush_chunk(int fd) noexcept;
    bool ensure_prealloc(int fd, uint64_t target_end) noexcept;

    uint32_t sample_rate_{48000};
    int fd_{-1};
    int io_core_id_{0};
    pthread_t writer_thread_{};
    bool thread_started_{false};

    // Pre-faulted SPSC ring storage (kRingBlocks * kBlockFrames * kNumChannels floats)
    std::vector<float> ring_;
    std::vector<uint8_t> io_buf_;
    size_t io_buf_pos_{0};
    uint64_t data_bytes_written_{0};
    uint64_t prealloc_end_{0};

    alignas(64) std::atomic<uint64_t> write_idx_{0};
    alignas(64) std::atomic<uint64_t> read_idx_{0};
    alignas(64) std::atomic<bool> recording_{false};
    alignas(64) std::atomic<bool> stop_requested_{false};
    alignas(64) std::atomic<uint64_t> dropped_blocks_{0};
    alignas(64) std::atomic<uint64_t> frames_written_{0};
    alignas(64) std::atomic<int> actual_core_{-1};
};

} // namespace olms::recorder

#endif // OLMS_ENGINE_RF64_RECORDER_HPP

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

#ifndef OLMS_ENGINE_RF64_PLAYER_HPP
#define OLMS_ENGINE_RF64_PLAYER_HPP

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include <pthread.h>

namespace olms::recorder {

// Specular Core 0 POSIX reader + pre-faulted 2.5 s frame-level SPSC ring
// for 48ch 32-bit float RF64 Virtual Soundcheck playback.
// Strictly NO io_uring (PREEMPT_RT determinism).
class Rf64Player {
public:
    static constexpr uint32_t kNumChannels = 48;
    static constexpr uint32_t kHeaderSize = 80;
    static constexpr uint32_t kRingFrames = 120000; // 2.5 s @ 48 kHz (~23.04 MB)
    static constexpr size_t kChunkBytes = 512 * 1024;
    static constexpr uint32_t kMaxBlock = 256;

    Rf64Player() = default;
    ~Rf64Player();

    Rf64Player(const Rf64Player&) = delete;
    Rf64Player& operator=(const Rf64Player&) = delete;

    // Allocates and pre-faults the SPSC RAM ring (off-RT).
    bool init(uint32_t sample_rate) noexcept;

    // Opens a 48ch float32 RF64 file (optionally auto-healing ds64 header first)
    // and starts the Core 0 pre-fill reader thread.
    bool open(const std::string& path, int io_core_id = 0, bool auto_heal = true) noexcept;
    void close() noexcept;

    void play() noexcept { playing_.store(true, std::memory_order_release); }
    void pause() noexcept { playing_.store(false, std::memory_order_release); }
    bool seek(uint64_t target_frame) noexcept;
    bool is_open() const noexcept { return file_open_.load(std::memory_order_acquire); }
    bool is_playing() const noexcept { return playing_.load(std::memory_order_acquire); }
    bool eof_reached() const noexcept { return eof_.load(std::memory_order_acquire); }

    uint64_t total_frames() const noexcept { return total_frames_; }
    uint64_t underrun_blocks() const noexcept { return underrun_blocks_.load(std::memory_order_relaxed); }
    uint64_t position_frame() const noexcept { return read_frame_.load(std::memory_order_relaxed); }
    int io_core_actual() const noexcept { return actual_core_.load(std::memory_order_acquire); }

    // Wait-free RT dequeue: de-interleaves up to 48ch x nframes into out_ch.
    // On EOF or underrun, outputs clean zeros for missing frames (no garbage/clicks).
    bool try_pop_block(float out_ch[kNumChannels][kMaxBlock], uint32_t nframes) noexcept;

private:
    static void* reader_entry(void* arg) noexcept;
    void reader_loop() noexcept;

    uint32_t sample_rate_{48000};
    uint16_t file_channels_{0};
    uint64_t total_frames_{0};
    int fd_{-1};
    int io_core_id_{0};
    pthread_t reader_thread_{};
    bool thread_started_{false};

    std::vector<float> ring_;
    std::vector<uint8_t> io_buf_;

    alignas(64) std::atomic<uint64_t> write_frame_{0};
    alignas(64) std::atomic<uint64_t> read_frame_{0};
    alignas(64) std::atomic<bool> file_open_{false};
    alignas(64) std::atomic<bool> playing_{false};
    alignas(64) std::atomic<bool> eof_{false};
    alignas(64) std::atomic<bool> file_done_{false};
    alignas(64) std::atomic<bool> stop_requested_{false};
    alignas(64) std::atomic<uint64_t> seek_req_frame_{UINT64_MAX};
    alignas(64) std::atomic<uint64_t> seek_ack_seq_{0};
    alignas(64) std::atomic<uint64_t> seek_req_seq_{0};
    alignas(64) std::atomic<bool> flush_ring_req_{false};
    alignas(64) std::atomic<uint64_t> underrun_blocks_{0};
    alignas(64) std::atomic<int> actual_core_{-1};
    std::string current_path_;
};

} // namespace olms::recorder

#endif // OLMS_ENGINE_RF64_PLAYER_HPP

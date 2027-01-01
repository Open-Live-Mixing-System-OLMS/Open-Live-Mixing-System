#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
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

#include "recorder/rf64_recorder.hpp"
#include "rt/rt_utils.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace olms::recorder {

namespace {

// Canonical 32-bit IEEE float RF64 header (80 bytes):
//   [0..3]   "RF64"
//   [4..7]   0xFFFFFFFF
//   [8..11]  "WAVE"
//   [12..15] "ds64"
//   [16..19] 28 (ds64 chunk size)
//   [20..27] riffSize64   (= 72 + dataSize64)
//   [28..35] dataSize64
//   [36..43] sampleCount64
//   [44..47] tableLength = 0
//   [48..51] "fmt "
//   [52..55] 16 (fmt chunk size)
//   [56..57] audioFormat = 3 (IEEE_FLOAT)
//   [58..59] numChannels = 48
//   [60..63] sampleRate
//   [64..67] byteRate
//   [68..69] blockAlign
//   [70..71] bitsPerSample = 32
//   [72..75] "data"
//   [76..79] 0xFFFFFFFF

inline uint16_t get_u16(const uint8_t* p) noexcept {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
inline uint32_t get_u32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
inline uint64_t get_u64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
inline void put_u16(uint8_t* p, uint16_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}
inline void put_u32(uint8_t* p, uint32_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}
inline void put_u64(uint8_t* p, uint64_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}

ssize_t write_all(int fd, const uint8_t* buf, size_t len) noexcept {
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::write(fd, buf + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        done += static_cast<size_t>(n);
    }
    return static_cast<ssize_t>(done);
}

} // namespace

Rf64HealResult rf64_auto_heal(const std::string& path) noexcept {
    const uint64_t t0 = rt::monotonic_ns();
    Rf64HealResult res{};

    const int fd = ::open(path.c_str(), O_RDWR);
    if (fd < 0) {
        res.elapsed_us = (rt::monotonic_ns() - t0) / 1000ULL;
        return res;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(Rf64Recorder::kHeaderSize)) {
        ::close(fd);
        res.elapsed_us = (rt::monotonic_ns() - t0) / 1000ULL;
        return res;
    }

    uint8_t hdr[Rf64Recorder::kHeaderSize]{};
    if (::pread(fd, hdr, sizeof(hdr), 0) != static_cast<ssize_t>(sizeof(hdr))) {
        ::close(fd);
        res.elapsed_us = (rt::monotonic_ns() - t0) / 1000ULL;
        return res;
    }

    const bool tags_ok =
        std::memcmp(hdr + 0, "RF64", 4) == 0 &&
        std::memcmp(hdr + 8, "WAVE", 4) == 0 &&
        std::memcmp(hdr + 12, "ds64", 4) == 0 &&
        std::memcmp(hdr + 48, "fmt ", 4) == 0 &&
        std::memcmp(hdr + 72, "data", 4) == 0;
    const uint16_t audio_fmt = get_u16(hdr + 56);
    const uint16_t num_ch = get_u16(hdr + 58);
    const uint32_t sr = get_u32(hdr + 60);
    const uint16_t bps = get_u16(hdr + 70);
    if (!tags_ok || audio_fmt != 3u || bps != 32u || num_ch == 0 || sr == 0) {
        ::close(fd);
        res.elapsed_us = (rt::monotonic_ns() - t0) / 1000ULL;
        return res;
    }

    const uint64_t block_align = static_cast<uint64_t>(num_ch) * sizeof(float);
    const uint64_t file_size = static_cast<uint64_t>(st.st_size);
    const uint64_t raw_data_bytes = file_size - Rf64Recorder::kHeaderSize;
    const uint64_t valid_data_bytes = (raw_data_bytes / block_align) * block_align;
    const uint64_t valid_frames = valid_data_bytes / block_align;
    const uint64_t expected_riff = (Rf64Recorder::kHeaderSize - 8ULL) + valid_data_bytes;

    const uint64_t cur_riff = get_u64(hdr + 20);
    const uint64_t cur_data = get_u64(hdr + 28);
    const uint64_t cur_samples = get_u64(hdr + 36);

    const bool has_partial_tail = (valid_data_bytes != raw_data_bytes);
    const bool header_mismatch = (cur_riff != expected_riff) ||
                                 (cur_data != valid_data_bytes) ||
                                 (cur_samples != valid_frames);

    if (has_partial_tail || header_mismatch) {
        if (has_partial_tail) {
            if (::ftruncate(fd, static_cast<off_t>(Rf64Recorder::kHeaderSize + valid_data_bytes)) != 0) {
                ::close(fd);
                res.elapsed_us = (rt::monotonic_ns() - t0) / 1000ULL;
                return res;
            }
        }
        put_u64(hdr + 20, expected_riff);
        put_u64(hdr + 28, valid_data_bytes);
        put_u64(hdr + 36, valid_frames);
        if (::pwrite(fd, hdr + 20, 24, 20) != 24) {
            ::close(fd);
            res.elapsed_us = (rt::monotonic_ns() - t0) / 1000ULL;
            return res;
        }
        res.metadata_us = (rt::monotonic_ns() - t0) / 1000ULL;
        (void)::fdatasync(fd);
        res.was_healed = true;
    } else {
        res.metadata_us = (rt::monotonic_ns() - t0) / 1000ULL;
    }

    ::close(fd);
    res.ok = true;
    res.num_channels = num_ch;
    res.sample_rate = sr;
    res.recovered_frames = valid_frames;
    res.elapsed_us = (rt::monotonic_ns() - t0) / 1000ULL;
    return res;
}

Rf64Recorder::~Rf64Recorder() {
    stop();
}

bool Rf64Recorder::init(uint32_t sample_rate) noexcept {
    sample_rate_ = sample_rate;
    const size_t total_floats = static_cast<size_t>(kRingFrames) * kNumChannels;
    ring_.assign(total_floats, 0.0f);
    io_buf_.assign(kChunkBytes, 0);
    // Explicitly touch every page to guarantee zero runtime page faults
    for (size_t i = 0; i < total_floats; i += 1024) {
        ring_[i] = 0.0f;
    }
    write_frame_.store(0, std::memory_order_relaxed);
    read_frame_.store(0, std::memory_order_relaxed);
    dropped_blocks_.store(0, std::memory_order_relaxed);
    frames_written_.store(0, std::memory_order_relaxed);
    checkpoints_.store(0, std::memory_order_relaxed);
    return true;
}

bool Rf64Recorder::write_header(int fd, uint64_t data_bytes) noexcept {
    const uint16_t block_align = static_cast<uint16_t>(kNumChannels * sizeof(float));
    const uint32_t byte_rate = sample_rate_ * block_align;
    const uint64_t sample_count = data_bytes / block_align;
    const uint64_t riff_size = (kHeaderSize - 8) + data_bytes;

    uint8_t hdr[kHeaderSize]{};
    std::memcpy(hdr + 0, "RF64", 4);
    put_u32(hdr + 4, 0xFFFFFFFFu);
    std::memcpy(hdr + 8, "WAVE", 4);
    std::memcpy(hdr + 12, "ds64", 4);
    put_u32(hdr + 16, 28u);
    put_u64(hdr + 20, riff_size);
    put_u64(hdr + 28, data_bytes);
    put_u64(hdr + 36, sample_count);
    put_u32(hdr + 44, 0u);
    std::memcpy(hdr + 48, "fmt ", 4);
    put_u32(hdr + 52, 16u);
    put_u16(hdr + 56, 3u); // IEEE float
    put_u16(hdr + 58, static_cast<uint16_t>(kNumChannels));
    put_u32(hdr + 60, sample_rate_);
    put_u32(hdr + 64, byte_rate);
    put_u16(hdr + 68, block_align);
    put_u16(hdr + 70, 32u);
    std::memcpy(hdr + 72, "data", 4);
    put_u32(hdr + 76, 0xFFFFFFFFu);

    const ssize_t n = ::pwrite(fd, hdr, kHeaderSize, 0);
    return n == static_cast<ssize_t>(kHeaderSize);
}

bool Rf64Recorder::ensure_prealloc(int fd, uint64_t target_end) noexcept {
    if (target_end <= prealloc_end_) {
        return true;
    }
    const uint64_t next_end = prealloc_end_ + kPreallocChunkBytes;
    const uint64_t alloc_len = (target_end > next_end) ? (target_end - prealloc_end_) : kPreallocChunkBytes;
    if (::fallocate(fd, FALLOC_FL_KEEP_SIZE, static_cast<off_t>(prealloc_end_),
                    static_cast<off_t>(alloc_len)) == 0) {
        prealloc_end_ += alloc_len;
    }
    return true;
}

bool Rf64Recorder::flush_chunk(int fd) noexcept {
    if (io_buf_pos_ == 0) {
        return true;
    }
    ensure_prealloc(fd, kHeaderSize + data_bytes_written_ + io_buf_pos_);
    if (write_all(fd, io_buf_.data(), io_buf_pos_) < 0) {
        return false;
    }
    data_bytes_written_ += io_buf_pos_;
    io_buf_pos_ = 0;
    return true;
}

bool Rf64Recorder::start(const std::string& path, int io_core_id) noexcept {
    if (recording_.load(std::memory_order_relaxed)) {
        return true;
    }
    if (ring_.empty()) {
        return false;
    }
    io_core_id_ = io_core_id;
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd_ < 0) {
        return false;
    }
    prealloc_end_ = 0;
    data_bytes_written_ = 0;
    io_buf_pos_ = 0;
    write_frame_.store(0, std::memory_order_relaxed);
    read_frame_.store(0, std::memory_order_relaxed);
    dropped_blocks_.store(0, std::memory_order_relaxed);
    frames_written_.store(0, std::memory_order_relaxed);
    checkpoints_.store(0, std::memory_order_relaxed);
    stop_requested_.store(false, std::memory_order_relaxed);

    ensure_prealloc(fd_, kPreallocChunkBytes);
    if (!write_header(fd_, 0)) {
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    ::lseek(fd_, kHeaderSize, SEEK_SET);

    recording_.store(true, std::memory_order_release);
    if (pthread_create(&writer_thread_, nullptr, &Rf64Recorder::writer_entry, this) != 0) {
        recording_.store(false, std::memory_order_release);
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    thread_started_ = true;
    return true;
}

void Rf64Recorder::stop() noexcept {
    if (!thread_started_) {
        return;
    }
    recording_.store(false, std::memory_order_release);
    stop_requested_.store(true, std::memory_order_release);
    pthread_join(writer_thread_, nullptr);
    thread_started_ = false;
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

bool Rf64Recorder::try_push_block(const float* const* inputs, uint32_t nframes) noexcept {
    if (!recording_.load(std::memory_order_acquire) || !inputs || nframes == 0 || nframes > kRingFrames) {
        return false;
    }
    const uint64_t w = write_frame_.load(std::memory_order_relaxed);
    const uint64_t r = read_frame_.load(std::memory_order_acquire);
    if ((w - r) + nframes > kRingFrames) {
        dropped_blocks_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    for (uint32_t f = 0; f < nframes; ++f) {
        const size_t slot = static_cast<size_t>((w + f) % kRingFrames);
        float* frame = ring_.data() + slot * kNumChannels;
        for (uint32_t ch = 0; ch < kNumChannels; ++ch) {
            frame[ch] = inputs[ch] ? inputs[ch][f] : 0.0f;
        }
    }
    write_frame_.store(w + nframes, std::memory_order_release);
    return true;
}

void* Rf64Recorder::writer_entry(void* arg) noexcept {
    auto* self = static_cast<Rf64Recorder*>(arg);
    pthread_setname_np(pthread_self(), "olms-rf64-io");
    rt::pin_thread_to_core(self->io_core_id_);
    setpriority(PRIO_PROCESS, 0, -5);
    self->actual_core_.store(sched_getcpu(), std::memory_order_release);
    self->writer_loop();
    return nullptr;
}

void Rf64Recorder::writer_loop() noexcept {
    constexpr size_t kFrameBytes = static_cast<size_t>(kNumChannels) * sizeof(float);
    uint64_t last_sync_ns = rt::monotonic_ns();
    uint64_t last_fadv_offset = 0;

    for (;;) {
        const uint64_t r = read_frame_.load(std::memory_order_relaxed);
        const uint64_t w = write_frame_.load(std::memory_order_acquire);
        const uint64_t avail = (w > r) ? (w - r) : 0;

        if (avail > 0) {
            const uint64_t max_copy_frames = (kChunkBytes - io_buf_pos_) / kFrameBytes;
            if (max_copy_frames == 0) {
                flush_chunk(fd_);
                continue;
            }
            const uint64_t batch = (avail < max_copy_frames) ? avail : max_copy_frames;
            const size_t start_slot = static_cast<size_t>(r % kRingFrames);
            const size_t first_part = std::min<size_t>(static_cast<size_t>(batch), kRingFrames - start_slot);
            const size_t first_bytes = first_part * kFrameBytes;

            std::memcpy(io_buf_.data() + io_buf_pos_,
                        ring_.data() + start_slot * kNumChannels,
                        first_bytes);
            io_buf_pos_ += first_bytes;

            const size_t second_part = static_cast<size_t>(batch) - first_part;
            if (second_part > 0) {
                const size_t second_bytes = second_part * kFrameBytes;
                std::memcpy(io_buf_.data() + io_buf_pos_, ring_.data(), second_bytes);
                io_buf_pos_ += second_bytes;
            }
            read_frame_.store(r + batch, std::memory_order_release);

            if (io_buf_pos_ + kFrameBytes > kChunkBytes) {
                flush_chunk(fd_);
            }

            const uint64_t now_ns = rt::monotonic_ns();
            const uint64_t sync_ns =
                static_cast<uint64_t>(checkpoint_interval_ms_.load(std::memory_order_relaxed)) * 1000000ULL;
            if (now_ns - last_sync_ns >= sync_ns) {
                flush_chunk(fd_);
                write_header(fd_, data_bytes_written_);
                (void)::fdatasync(fd_);
                const uint64_t cur_end = kHeaderSize + data_bytes_written_;
                if (cur_end > last_fadv_offset) {
                    (void)::posix_fadvise(fd_, static_cast<off_t>(last_fadv_offset),
                                          static_cast<off_t>(cur_end - last_fadv_offset),
                                          POSIX_FADV_DONTNEED);
                    last_fadv_offset = cur_end;
                }
                frames_written_.store(data_bytes_written_ / kFrameBytes, std::memory_order_release);
                checkpoints_.fetch_add(1, std::memory_order_relaxed);
                last_sync_ns = now_ns;
            }
        } else {
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            ::usleep(2000);
        }
    }

    flush_chunk(fd_);
    write_header(fd_, data_bytes_written_);
    (void)::ftruncate(fd_, static_cast<off_t>(kHeaderSize + data_bytes_written_));
    (void)::fdatasync(fd_);
    frames_written_.store(data_bytes_written_ / kFrameBytes, std::memory_order_release);
}

} // namespace olms::recorder

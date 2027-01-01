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

#include <cstring>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

namespace olms::recorder {

namespace {

constexpr uint32_t kHeaderSize = 80;
// Layout of minimal canonical 32-bit IEEE float RF64 header (80 bytes):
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
        if (n <= 0) {
            return -1;
        }
        done += static_cast<size_t>(n);
    }
    return static_cast<ssize_t>(done);
}

} // namespace

Rf64Recorder::~Rf64Recorder() {
    stop();
}

bool Rf64Recorder::init(uint32_t sample_rate) noexcept {
    sample_rate_ = sample_rate;
    const size_t total_floats = static_cast<size_t>(kRingBlocks) * kBlockFrames * kNumChannels;
    ring_.assign(total_floats, 0.0f);
    io_buf_.assign(kChunkBytes, 0);
    // Explicitly touch every page to guarantee zero runtime page faults
    for (size_t i = 0; i < total_floats; i += 1024) {
        ring_[i] = 0.0f;
    }
    write_idx_.store(0, std::memory_order_relaxed);
    read_idx_.store(0, std::memory_order_relaxed);
    dropped_blocks_.store(0, std::memory_order_relaxed);
    frames_written_.store(0, std::memory_order_relaxed);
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
    write_idx_.store(0, std::memory_order_relaxed);
    read_idx_.store(0, std::memory_order_relaxed);
    dropped_blocks_.store(0, std::memory_order_relaxed);
    frames_written_.store(0, std::memory_order_relaxed);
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
    if (!recording_.load(std::memory_order_acquire) || nframes != kBlockFrames) {
        return false;
    }
    const uint64_t w = write_idx_.load(std::memory_order_relaxed);
    const uint64_t r = read_idx_.load(std::memory_order_acquire);
    if (w - r >= kRingBlocks) {
        dropped_blocks_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    const size_t slot = static_cast<size_t>(w % kRingBlocks);
    float* dst = ring_.data() + slot * kBlockFrames * kNumChannels;
    for (uint32_t f = 0; f < kBlockFrames; ++f) {
        float* frame = dst + f * kNumChannels;
        for (uint32_t ch = 0; ch < kNumChannels; ++ch) {
            frame[ch] = inputs[ch][f];
        }
    }
    write_idx_.store(w + 1, std::memory_order_release);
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
    constexpr size_t kBlockBytes = static_cast<size_t>(kBlockFrames) * kNumChannels * sizeof(float);
    uint64_t last_sync_ns = rt::monotonic_ns();
    uint64_t last_fadv_offset = 0;
    const uint64_t sync_interval_ns = 3000000000ULL; // 3 s ds64 checkpoint

    for (;;) {
        const uint64_t r = read_idx_.load(std::memory_order_relaxed);
        const uint64_t w = write_idx_.load(std::memory_order_acquire);
        if (r < w) {
            const size_t slot = static_cast<size_t>(r % kRingBlocks);
            const uint8_t* src = reinterpret_cast<const uint8_t*>(
                ring_.data() + slot * kBlockFrames * kNumChannels);
            if (io_buf_pos_ + kBlockBytes > kChunkBytes) {
                flush_chunk(fd_);
            }
            std::memcpy(io_buf_.data() + io_buf_pos_, src, kBlockBytes);
            io_buf_pos_ += kBlockBytes;
            read_idx_.store(r + 1, std::memory_order_release);

            const uint64_t now_ns = rt::monotonic_ns();
            if (now_ns - last_sync_ns >= sync_interval_ns) {
                flush_chunk(fd_);
                write_header(fd_, data_bytes_written_);
                ::fdatasync(fd_);
                const uint64_t cur_end = kHeaderSize + data_bytes_written_;
                if (cur_end > last_fadv_offset) {
                    ::posix_fadvise(fd_, static_cast<off_t>(last_fadv_offset),
                                    static_cast<off_t>(cur_end - last_fadv_offset),
                                    POSIX_FADV_DONTNEED);
                    last_fadv_offset = cur_end;
                }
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
    ::fdatasync(fd_);
    frames_written_.store(
        data_bytes_written_ / (static_cast<uint64_t>(kNumChannels) * sizeof(float)),
        std::memory_order_release);
}

} // namespace olms::recorder

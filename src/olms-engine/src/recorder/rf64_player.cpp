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

#include "recorder/rf64_player.hpp"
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

ssize_t read_all(int fd, uint8_t* buf, size_t len) noexcept {
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::read(fd, buf + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            break;
        }
        done += static_cast<size_t>(n);
    }
    return static_cast<ssize_t>(done);
}

} // namespace

Rf64Player::~Rf64Player() {
    close();
}

bool Rf64Player::init(uint32_t sample_rate) noexcept {
    sample_rate_ = sample_rate;
    const size_t total_floats = static_cast<size_t>(kRingFrames) * kNumChannels;
    ring_.assign(total_floats, 0.0f);
    io_buf_.assign(kChunkBytes, 0);
    for (size_t i = 0; i < total_floats; i += 1024) {
        ring_[i] = 0.0f;
    }
    write_frame_.store(0, std::memory_order_relaxed);
    read_frame_.store(0, std::memory_order_relaxed);
    underrun_blocks_.store(0, std::memory_order_relaxed);
    return true;
}

bool Rf64Player::open(const std::string& path, int io_core_id, bool auto_heal) noexcept {
    close();
    if (ring_.empty()) {
        return false;
    }
    if (auto_heal) {
        const Rf64HealResult hr = rf64_auto_heal(path);
        if (!hr.ok) {
            return false;
        }
    }

    fd_ = ::open(path.c_str(), O_RDONLY);
    if (fd_ < 0) {
        return false;
    }

    uint8_t hdr[kHeaderSize]{};
    if (::pread(fd_, hdr, sizeof(hdr), 0) != static_cast<ssize_t>(sizeof(hdr))) {
        ::close(fd_);
        fd_ = -1;
        return false;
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
    const uint64_t data_bytes = get_u64(hdr + 28);
    if (!tags_ok || audio_fmt != 3u || bps != 32u || num_ch == 0 || num_ch > kNumChannels || sr == 0) {
        ::close(fd_);
        fd_ = -1;
        return false;
    }

    file_channels_ = num_ch;
    const uint64_t frame_bytes = static_cast<uint64_t>(num_ch) * sizeof(float);
    total_frames_ = data_bytes / frame_bytes;
    current_path_ = path;
    io_core_id_ = io_core_id;
    ::lseek(fd_, kHeaderSize, SEEK_SET);
    seek_req_frame_.store(UINT64_MAX, std::memory_order_relaxed);
    flush_ring_req_.store(false, std::memory_order_relaxed);

    write_frame_.store(0, std::memory_order_relaxed);
    read_frame_.store(0, std::memory_order_relaxed);
    underrun_blocks_.store(0, std::memory_order_relaxed);
    eof_.store(false, std::memory_order_relaxed);
    file_done_.store(false, std::memory_order_relaxed);
    playing_.store(false, std::memory_order_relaxed);
    stop_requested_.store(false, std::memory_order_relaxed);
    file_open_.store(true, std::memory_order_release);

    if (pthread_create(&reader_thread_, nullptr, &Rf64Player::reader_entry, this) != 0) {
        file_open_.store(false, std::memory_order_release);
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    thread_started_ = true;

    // Wait briefly (up to 100 ms) to pre-fill initial cushion so playback starts glitch-free
    const uint64_t target_prefill = std::min<uint64_t>(total_frames_, 4800ULL);
    for (int i = 0; i < 50; ++i) {
        if (write_frame_.load(std::memory_order_acquire) >= target_prefill ||
            file_done_.load(std::memory_order_acquire)) {
            break;
        }
        ::usleep(2000);
    }
    return true;
}

bool Rf64Player::seek(uint64_t target_frame) noexcept {
    if (!file_open_.load(std::memory_order_acquire) || fd_ < 0 || file_channels_ == 0) {
        return false;
    }
    const uint64_t clamped = (target_frame < total_frames_) ? target_frame
                           : (total_frames_ > 0 ? total_frames_ - 1 : 0);
    const bool was_playing = playing_.exchange(false, std::memory_order_acq_rel);
    ::usleep(3000);
    const uint64_t next_seq = seek_req_seq_.load(std::memory_order_relaxed) + 1;
    seek_req_frame_.store(clamped, std::memory_order_release);
    seek_req_seq_.store(next_seq, std::memory_order_release);
    for (int i = 0; i < 100; ++i) {
        if (seek_ack_seq_.load(std::memory_order_acquire) >= next_seq) {
            break;
        }
        ::usleep(2000);
    }
    // Pre-fill a brief cushion while paused before restoring playback
    const uint64_t target_prefill = std::min<uint64_t>(total_frames_, clamped + 4800ULL);
    for (int i = 0; i < 50; ++i) {
        if (write_frame_.load(std::memory_order_acquire) >= target_prefill ||
            file_done_.load(std::memory_order_acquire)) {
            break;
        }
        ::usleep(2000);
    }
    eof_.store(false, std::memory_order_release);
    file_done_.store(false, std::memory_order_release);
    if (was_playing) {
        playing_.store(true, std::memory_order_release);
    }
    return true;
}

void Rf64Player::close() noexcept {
    playing_.store(false, std::memory_order_release);
    if (thread_started_) {
        stop_requested_.store(true, std::memory_order_release);
        pthread_join(reader_thread_, nullptr);
        thread_started_ = false;
    }
    file_open_.store(false, std::memory_order_release);
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

void* Rf64Player::reader_entry(void* arg) noexcept {
    auto* self = static_cast<Rf64Player*>(arg);
    pthread_setname_np(pthread_self(), "olms-rf64-play");
    rt::pin_thread_to_core(self->io_core_id_);
    setpriority(PRIO_PROCESS, 0, -5);
    self->actual_core_.store(sched_getcpu(), std::memory_order_release);
    self->reader_loop();
    return nullptr;
}

void Rf64Player::reader_loop() noexcept {
    const size_t file_frame_bytes = static_cast<size_t>(file_channels_) * sizeof(float);
    uint64_t frames_read_from_disk = 0;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        const uint64_t sreq = seek_req_frame_.exchange(UINT64_MAX, std::memory_order_acq_rel);
        if (sreq != UINT64_MAX) {
            const uint64_t clamped = (sreq < total_frames_) ? sreq : total_frames_;
            const off_t off = static_cast<off_t>(kHeaderSize) + static_cast<off_t>(clamped * file_frame_bytes);
            if (::lseek(fd_, off, SEEK_SET) >= 0) {
                frames_read_from_disk = clamped;
                // Keep absolute frame coordinates so position_frame() stays accurate
                read_frame_.store(clamped, std::memory_order_release);
                write_frame_.store(clamped, std::memory_order_release);
                file_done_.store(clamped >= total_frames_, std::memory_order_release);
                eof_.store(false, std::memory_order_release);
            }
            seek_ack_seq_.store(seek_req_seq_.load(std::memory_order_acquire), std::memory_order_release);
            continue;
        }
        if (frames_read_from_disk >= total_frames_) {
            file_done_.store(true, std::memory_order_release);
            ::usleep(5000);
            continue;
        }
        const uint64_t w = write_frame_.load(std::memory_order_relaxed);
        const uint64_t r = read_frame_.load(std::memory_order_acquire);
        const uint64_t free_frames = kRingFrames - (w - r);
        const uint64_t chunk_frames = kChunkBytes / file_frame_bytes;
        const uint64_t rem_file = total_frames_ - frames_read_from_disk;
        const uint64_t want = std::min({free_frames, chunk_frames, rem_file});

        if (want == 0) {
            ::usleep(2000);
            continue;
        }

        const size_t want_bytes = static_cast<size_t>(want) * file_frame_bytes;
        const ssize_t got = read_all(fd_, io_buf_.data(), want_bytes);
        if (got <= 0) {
            file_done_.store(true, std::memory_order_release);
            continue;
        }
        const uint64_t got_frames = static_cast<uint64_t>(got) / file_frame_bytes;
        const float* src = reinterpret_cast<const float*>(io_buf_.data());

        for (uint64_t f = 0; f < got_frames; ++f) {
            const size_t slot = static_cast<size_t>((w + f) % kRingFrames);
            float* dst = ring_.data() + slot * kNumChannels;
            const float* src_f = src + f * file_channels_;
            for (uint16_t ch = 0; ch < file_channels_; ++ch) {
                dst[ch] = src_f[ch];
            }
            for (uint32_t ch = file_channels_; ch < kNumChannels; ++ch) {
                dst[ch] = 0.0f;
            }
        }
        frames_read_from_disk += got_frames;
        write_frame_.store(w + got_frames, std::memory_order_release);
    }
}

bool Rf64Player::try_pop_block(float out_ch[kNumChannels][kMaxBlock], uint32_t nframes) noexcept {
    if (!playing_.load(std::memory_order_acquire) || nframes == 0 || nframes > kMaxBlock) {
        for (uint32_t ch = 0; ch < kNumChannels; ++ch) {
            std::memset(out_ch[ch], 0, sizeof(float) * nframes);
        }
        return false;
    }

    const uint64_t r = read_frame_.load(std::memory_order_relaxed);
    const uint64_t w = write_frame_.load(std::memory_order_acquire);
    const uint64_t avail = (w > r) ? (w - r) : 0;
    const uint32_t copy_n = static_cast<uint32_t>((avail < nframes) ? avail : nframes);

    for (uint32_t f = 0; f < copy_n; ++f) {
        const size_t slot = static_cast<size_t>((r + f) % kRingFrames);
        const float* frame = ring_.data() + slot * kNumChannels;
        for (uint32_t ch = 0; ch < kNumChannels; ++ch) {
            out_ch[ch][f] = frame[ch];
        }
    }
    if (copy_n > 0) {
        read_frame_.store(r + copy_n, std::memory_order_release);
    }

    if (copy_n < nframes) {
        for (uint32_t ch = 0; ch < kNumChannels; ++ch) {
            std::memset(out_ch[ch] + copy_n, 0, sizeof(float) * (nframes - copy_n));
        }
        if (file_done_.load(std::memory_order_acquire)) {
            eof_.store(true, std::memory_order_release);
        } else {
            underrun_blocks_.fetch_add(1, std::memory_order_relaxed);
        }
        return false;
    }
    return true;
}

} // namespace olms::recorder

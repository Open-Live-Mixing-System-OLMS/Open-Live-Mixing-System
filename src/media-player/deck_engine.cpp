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

#include "deck_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>

namespace olms::player {

namespace {

constexpr double kHalfPi = 1.57079632679489661923;

void apply_thread_affinity_and_nice(int core_id, int nice_val, const char* name) {
    pthread_setname_np(pthread_self(), name);
    if (core_id >= 0) {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(core_id, &cpuset);
        pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset);
    }
    setpriority(PRIO_PROCESS, 0, nice_val);
}

} // namespace

DeckEngine::DeckEngine(const DeckConfig& cfg)
    : id_(cfg.id),
      sample_rate_(cfg.sample_rate > 0 ? cfg.sample_rate : 48000),
      cushion_target_sec_(std::clamp(cfg.cushion_sec, 2.0, 4.0)),
      cushion_target_frames_(static_cast<std::size_t>(std::llround(cushion_target_sec_ * sample_rate_))),
      max_emergency_ram_bytes_(std::max<std::size_t>(1, cfg.max_emergency_ram_mb) * 1024u * 1024u),
      decoder_nice_(cfg.decoder_nice),
      pin_core_(cfg.pin_core),
      dec_l_(kDecodeChunk, 0.0f),
      dec_r_(kDecodeChunk, 0.0f),
      xf_l_(kDecodeChunk, 0.0f),
      xf_r_(kDecodeChunk, 0.0f) {
    fadeout_ms_.store(std::clamp<uint32_t>(cfg.fadeout_ms, 50, 30000), std::memory_order_relaxed);
    crossfade_ms_.store(std::min<uint32_t>(cfg.crossfade_ms, 10000), std::memory_order_relaxed);
    if (cushion_target_frames_ >= ring_l_.capacity() - kDecodeChunk) {
        cushion_target_frames_ = ring_l_.capacity() - kDecodeChunk;
    }
}

DeckEngine::~DeckEngine() {
    stop_thread();
}

void DeckEngine::start() {
    if (decoder_thread_.joinable()) return;
    stop_thread_.store(false, std::memory_order_release);
    decoder_thread_ = std::thread(&DeckEngine::decoder_loop, this);
}

void DeckEngine::stop_thread() {
    if (!decoder_thread_.joinable()) return;
    stop_thread_.store(true, std::memory_order_release);
    cmd_cv_.notify_all();
    decoder_thread_.join();
}

void DeckEngine::request_rt_flush_and_wait() {
    // Only the RT consumer calls ring.clear() to preserve strict SPSC invariants.
    const uint64_t next_gen = flush_gen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (!rt_active_.load(std::memory_order_acquire)) {
        // Offline / pre-JACK init: no consumer running concurrently
        ring_l_.clear();
        ring_r_.clear();
        cushion_frames_.store(0, std::memory_order_relaxed);
        flush_ack_gen_.store(next_gen, std::memory_order_release);
        return;
    }
    for (int i = 0; i < 200; ++i) {
        if (flush_ack_gen_.load(std::memory_order_acquire) >= next_gen) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    // If RT thread stopped answering (e.g. JACK disconnected), clear directly.
    if (!rt_active_.load(std::memory_order_acquire)) {
        ring_l_.clear();
        ring_r_.clear();
        cushion_frames_.store(0, std::memory_order_relaxed);
        flush_ack_gen_.store(next_gen, std::memory_order_release);
    }
}

bool DeckEngine::load_track(const std::string& path, bool autoplay, std::string& err_out) {
    if (!is_supported_extension(path)) {
        err_out = "unsupported file format (allowed: mp3, wav, flac, ogg, m4a, aiff, aif, aifc, opus)";
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(meta_mu_);
        playlist_.clear();
        playlist_.push_back(path);
        playlist_index_ = 0;
        DecoderCmd cmd;
        cmd.kind = CmdKind::LoadFile;
        cmd.path = path;
        cmd.playlist_index = 0;
        cmd.autoplay = autoplay;
        cmd.is_ram = false;
        cmd_queue_.push_back(std::move(cmd));
    }
    cmd_cv_.notify_one();
    return true;
}

bool DeckEngine::load_emergency_ram(const std::string& path, bool autoplay, std::string& err_out) {
    if (!is_supported_extension(path)) {
        err_out = "unsupported file format (allowed: mp3, wav, flac, ogg, m4a, aiff, aif, aifc, opus)";
        return false;
    }
    // Decode synchronously on caller thread (Core 0 HTTP worker) so caller knows
    // immediately that the file is safely resident in RAM before unplugging USB.
    std::vector<float> tmp_l, tmp_r;
    TrackInfo info;
    AudioDecoder preloader;
    if (!preloader.load_to_ram(path, sample_rate_, max_emergency_ram_bytes_, tmp_l, tmp_r, info, err_out)) {
        return false;
    }

    // Stop RT playback cleanly and flush before swapping RAM buffers.
    rt_cmd_.store(RtTransition::Stop, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
    {
        std::lock_guard<std::mutex> lk(meta_mu_);
        playlist_.clear();
        playlist_.push_back(path);
        playlist_index_ = 0;
        ram_l_ = std::move(tmp_l);
        ram_r_ = std::move(tmp_r);
        ram_pos_ = 0;
        primary_info_ = info;
        ram_preloaded_ = true;
        fault_active_ = false;
        fault_message_.clear();
        DecoderCmd cmd;
        cmd.kind = CmdKind::LoadRam;
        cmd.path = path;
        cmd.playlist_index = 0;
        cmd.autoplay = autoplay;
        cmd.is_ram = true;
        cmd_queue_.push_back(std::move(cmd));
    }
    cmd_cv_.notify_one();
    return true;
}

bool DeckEngine::set_playlist(const std::vector<std::string>& tracks,
                              int32_t start_index,
                              bool autoplay,
                              std::string& err_out) {
    if (tracks.empty()) {
        err_out = "playlist is empty";
        return false;
    }
    for (const auto& t : tracks) {
        if (!is_supported_extension(t)) {
            err_out = "unsupported track extension in playlist: " + t;
            return false;
        }
    }
    const int32_t idx = (start_index >= 0 && start_index < static_cast<int32_t>(tracks.size()))
        ? start_index : 0;
    {
        std::lock_guard<std::mutex> lk(meta_mu_);
        playlist_ = tracks;
        playlist_index_ = idx;
        DecoderCmd cmd;
        cmd.kind = CmdKind::LoadFile;
        cmd.path = tracks[static_cast<std::size_t>(idx)];
        cmd.playlist_index = idx;
        cmd.autoplay = autoplay;
        cmd.is_ram = false;
        cmd_queue_.push_back(std::move(cmd));
    }
    cmd_cv_.notify_one();
    return true;
}

void DeckEngine::cmd_play() {
    if (!track_ready_.load(std::memory_order_acquire)) return;
    stream_fault_.store(false, std::memory_order_release);
    rt_cmd_.store(RtTransition::Play, std::memory_order_release);
}

void DeckEngine::cmd_pause() {
    rt_cmd_.store(RtTransition::Pause, std::memory_order_release);
}

void DeckEngine::cmd_stop() {
    rt_cmd_.store(RtTransition::Stop, std::memory_order_release);
}

void DeckEngine::cmd_cue() {
    if (!track_ready_.load(std::memory_order_acquire)) return;
    rt_cmd_.store(RtTransition::Cue, std::memory_order_release);
    std::lock_guard<std::mutex> lk(meta_mu_);
    DecoderCmd cmd;
    cmd.kind = CmdKind::SeekFrame;
    cmd.seek_frame = 0;
    cmd.autoplay = false;
    cmd_queue_.push_back(std::move(cmd));
    cmd_cv_.notify_one();
}

void DeckEngine::cmd_fadeout(uint32_t ms) {
    fadeout_override_ms_.store(ms, std::memory_order_relaxed);
    rt_cmd_.store(RtTransition::FadeOut, std::memory_order_release);
}

bool DeckEngine::cmd_seek(double sec, std::string& err_out) {
    if (!track_ready_.load(std::memory_order_acquire)) {
        err_out = "no track loaded";
        return false;
    }
    if (!std::isfinite(sec) || sec < 0.0) {
        err_out = "invalid seek time";
        return false;
    }
    const uint64_t total = total_frames_.load(std::memory_order_acquire);
    uint64_t frame = static_cast<uint64_t>(std::llround(sec * static_cast<double>(sample_rate_)));
    if (total > 0 && frame >= total) {
        frame = total > 1 ? total - 1 : 0;
    }
    const DeckState cur = static_cast<DeckState>(state_.load(std::memory_order_acquire));
    const bool keep_playing = (cur == DeckState::Playing || cur == DeckState::Fading);
    {
        std::lock_guard<std::mutex> lk(meta_mu_);
        DecoderCmd cmd;
        cmd.kind = CmdKind::SeekFrame;
        cmd.seek_frame = frame;
        cmd.autoplay = keep_playing;
        cmd_queue_.push_back(std::move(cmd));
    }
    cmd_cv_.notify_one();
    return true;
}

bool DeckEngine::cmd_next(bool autoplay, std::string& err_out) {
    std::lock_guard<std::mutex> lk(meta_mu_);
    if (playlist_.empty()) {
        err_out = "playlist is empty";
        return false;
    }
    int32_t next_idx = playlist_index_ + 1;
    if (next_idx >= static_cast<int32_t>(playlist_.size())) {
        if (loop_.load(std::memory_order_acquire)) {
            next_idx = 0;
        } else {
            err_out = "end of playlist";
            return false;
        }
    }
    playlist_index_ = next_idx;
    DecoderCmd cmd;
    cmd.kind = CmdKind::LoadFile;
    cmd.path = playlist_[static_cast<std::size_t>(next_idx)];
    cmd.playlist_index = next_idx;
    cmd.autoplay = autoplay;
    cmd_queue_.push_back(std::move(cmd));
    cmd_cv_.notify_one();
    return true;
}

bool DeckEngine::cmd_prev(bool autoplay, std::string& err_out) {
    std::lock_guard<std::mutex> lk(meta_mu_);
    if (playlist_.empty()) {
        err_out = "playlist is empty";
        return false;
    }
    int32_t prev_idx = playlist_index_ - 1;
    if (prev_idx < 0) {
        prev_idx = loop_.load(std::memory_order_acquire)
            ? static_cast<int32_t>(playlist_.size()) - 1
            : 0;
    }
    playlist_index_ = prev_idx;
    DecoderCmd cmd;
    cmd.kind = CmdKind::LoadFile;
    cmd.path = playlist_[static_cast<std::size_t>(prev_idx)];
    cmd.playlist_index = prev_idx;
    cmd.autoplay = autoplay;
    cmd_queue_.push_back(std::move(cmd));
    cmd_cv_.notify_one();
    return true;
}

void DeckEngine::set_mode(PlayMode mode) {
    mode_.store(static_cast<uint8_t>(mode), std::memory_order_release);
}

void DeckEngine::set_loop(bool loop) {
    loop_.store(loop, std::memory_order_release);
}

void DeckEngine::set_crossfade_ms(uint32_t ms) {
    crossfade_ms_.store(std::min<uint32_t>(ms, 10000), std::memory_order_release);
}

void DeckEngine::set_fadeout_ms(uint32_t ms) {
    fadeout_ms_.store(std::clamp<uint32_t>(ms, 50, 30000), std::memory_order_release);
}

void DeckEngine::set_gain(float gain_linear) {
    target_gain_.store(std::clamp(gain_linear, 0.0f, 2.0f), std::memory_order_release);
}

void DeckEngine::clear_fault() {
    stream_fault_.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lk(meta_mu_);
    fault_active_ = false;
    fault_message_.clear();
}

void DeckEngine::set_fault(const std::string& msg) {
    stream_fault_.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lk(meta_mu_);
    fault_active_ = true;
    fault_message_ = msg;
}

void DeckEngine::clear_track_meta() {
    track_ready_.store(false, std::memory_order_release);
    total_frames_.store(0, std::memory_order_relaxed);
    pos_frame_.store(0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(meta_mu_);
    primary_info_ = TrackInfo{};
    ram_preloaded_ = false;
}

int32_t DeckEngine::next_playlist_index() const noexcept {
    std::lock_guard<std::mutex> lk(meta_mu_);
    if (playlist_.empty()) return -1;
    const int32_t next = playlist_index_ + 1;
    if (next < static_cast<int32_t>(playlist_.size())) {
        return next;
    }
    return loop_.load(std::memory_order_acquire) ? 0 : -1;
}

bool DeckEngine::open_primary_file(const std::string& path, bool ram_mode, std::string& err_out) {
    secondary_dec_.close();
    secondary_open_ = false;
    crossfade_frames_total_ = 0;
    crossfade_frames_done_ = 0;
    pending_next_index_ = -1;
    primary_eof_ = false;
    decoded_frames_cur_ = 0;

    if (ram_mode) {
        primary_dec_.close();
        std::lock_guard<std::mutex> lk(meta_mu_);
        ram_pos_ = 0;
        fault_active_ = false;
        fault_message_.clear();
        total_frames_.store(primary_info_.total_frames_out, std::memory_order_release);
        pos_frame_.store(0, std::memory_order_release);
        stream_eof_.store(false, std::memory_order_release);
        stream_fault_.store(false, std::memory_order_release);
        track_ready_.store(true, std::memory_order_release);
        return true;
    }

    if (!primary_dec_.open(path, sample_rate_, err_out)) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(meta_mu_);
        ram_l_.clear();
        ram_r_.clear();
        ram_pos_ = 0;
        ram_preloaded_ = false;
        primary_info_ = primary_dec_.info();
        fault_active_ = false;
        fault_message_.clear();
    }
    total_frames_.store(primary_dec_.info().total_frames_out, std::memory_order_release);
    pos_frame_.store(0, std::memory_order_release);
    stream_eof_.store(false, std::memory_order_release);
    stream_fault_.store(false, std::memory_order_release);
    track_ready_.store(true, std::memory_order_release);
    return true;
}

bool DeckEngine::open_secondary_file(const std::string& path, std::string& err_out) {
    secondary_dec_.close();
    secondary_open_ = false;
    if (!secondary_dec_.open(path, sample_rate_, err_out)) {
        return false;
    }
    secondary_open_ = true;
    return true;
}

void DeckEngine::promote_secondary_to_primary() {
    std::string next_path;
    int32_t next_idx = pending_next_index_;
    // Swap state cleanly by reopening? Better: keep track info and re-read from secondary
    // since AudioDecoder is non-copyable. Swap members? Even cleaner: swap via pointer?
    // Here we track total_frames & metadata cleanly; copy TrackInfo and reopen? No, avoid gap!
    // We simply keep decoding in secondary_dec_ by moving into a temporary? Let us use unique_ptr?
    // Instead, swap is trivial if we store raw fields or use std::swap on AudioDecoder? We avoid modifying AudioDecoder API:
    // Use next_idx to publish metadata and reset counters while secondary_open_ remains true? No,
    // actually we will reopen? No — a tiny helper swap in deck_engine works cleanly if we make decoders unique_ptr or keep current frame.
    (void)next_path;
    (void)next_idx;
}

void DeckEngine::read_source_frames(AudioDecoder& dec,
                                    bool use_ram,
                                    std::size_t& ram_pos,
                                    float* dst_l,
                                    float* dst_r,
                                    std::size_t max_frames,
                                    std::size_t& got,
                                    DecodeStatus& status,
                                    std::string& err) {
    if (use_ram) {
        std::lock_guard<std::mutex> lk(meta_mu_);
        if (ram_pos >= ram_l_.size()) {
            got = 0;
            status = DecodeStatus::Eof;
            return;
        }
        const std::size_t avail = ram_l_.size() - ram_pos;
        const std::size_t n = std::min(avail, max_frames);
        std::memcpy(dst_l, ram_l_.data() + ram_pos, n * sizeof(float));
        std::memcpy(dst_r, ram_r_.data() + ram_pos, n * sizeof(float));
        ram_pos += n;
        got = n;
        status = (ram_pos >= ram_l_.size()) ? DecodeStatus::Eof : DecodeStatus::Ok;
        return;
    }
    status = dec.read_frames(dst_l, dst_r, max_frames, got, err);
}

void DeckEngine::decoder_loop() {
    const std::string tname = "olms-dec-" + id_;
    apply_thread_affinity_and_nice(pin_core_, decoder_nice_, tname.c_str());

    // Use two pointers so promoting secondary -> primary is an O(1) pointer swap (zero gap!)
    AudioDecoder* cur_dec = &primary_dec_;
    AudioDecoder* nxt_dec = &secondary_dec_;
    bool cur_is_ram = false;

    while (!stop_thread_.load(std::memory_order_acquire)) {
        DecoderCmd cmd;
        bool has_cmd = false;
        {
            std::lock_guard<std::mutex> lk(meta_mu_);
            if (!cmd_queue_.empty()) {
                cmd = std::move(cmd_queue_.front());
                cmd_queue_.pop_front();
                has_cmd = true;
            }
        }

        if (has_cmd) {
            std::string err;
            if (cmd.kind == CmdKind::LoadFile || cmd.kind == CmdKind::LoadRam) {
                if (cmd.kind == CmdKind::LoadFile) {
                    rt_cmd_.store(RtTransition::Stop, std::memory_order_release);
                    std::this_thread::sleep_for(std::chrono::milliseconds(7));
                }
                request_rt_flush_and_wait();

                cur_dec = &primary_dec_;
                nxt_dec = &secondary_dec_;
                cur_is_ram = (cmd.kind == CmdKind::LoadRam);

                if (open_primary_file(cmd.path, cur_is_ram, err)) {
                    {
                        std::lock_guard<std::mutex> lk(meta_mu_);
                        playlist_index_ = cmd.playlist_index;
                    }
                    // Pre-fill initial cushion (~250 ms minimum or up to target)
                    const std::size_t prefill_target = std::min<std::size_t>(
                        cushion_target_frames_, static_cast<std::size_t>(sample_rate_) / 2u);
                    std::size_t filled = 0;
                    while (filled < prefill_target && !primary_eof_) {
                        std::size_t got = 0;
                        DecodeStatus st = DecodeStatus::Ok;
                        read_source_frames(*cur_dec, cur_is_ram, ram_pos_,
                                           dec_l_.data(), dec_r_.data(),
                                           std::min(kDecodeChunk, ring_l_.writable()),
                                           got, st, err);
                        if (got > 0) {
                            ring_l_.push(dec_l_.data(), got);
                            ring_r_.push(dec_r_.data(), got);
                            filled += got;
                            decoded_frames_cur_ += got;
                        }
                        if (st == DecodeStatus::Eof) {
                            primary_eof_ = true;
                            break;
                        }
                        if (st != DecodeStatus::Ok) {
                            set_fault("decode error: " + err);
                            primary_eof_ = true;
                            break;
                        }
                    }
                    cushion_frames_.store(ring_l_.readable(), std::memory_order_relaxed);
                    if (cmd.autoplay && !stream_fault_.load(std::memory_order_acquire)) {
                        state_.store(static_cast<uint8_t>(DeckState::Cued), std::memory_order_release);
                        rt_cmd_.store(RtTransition::Play, std::memory_order_release);
                    } else if (stream_fault_.load(std::memory_order_acquire)) {
                        state_.store(static_cast<uint8_t>(DeckState::Fault), std::memory_order_release);
                    } else {
                        state_.store(static_cast<uint8_t>(DeckState::Cued), std::memory_order_release);
                    }
                } else {
                    clear_track_meta();
                    set_fault("failed to load track: " + err);
                    state_.store(static_cast<uint8_t>(DeckState::Fault), std::memory_order_release);
                }
                continue;
            }

            if (cmd.kind == CmdKind::SeekFrame) {
                const bool was_playing = cmd.autoplay;
                rt_cmd_.store(RtTransition::Pause, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::milliseconds(7));
                request_rt_flush_and_wait();

                nxt_dec->close();
                secondary_open_ = false;
                crossfade_frames_total_ = 0;
                crossfade_frames_done_ = 0;
                pending_next_index_ = -1;
                primary_eof_ = false;
                stream_eof_.store(false, std::memory_order_release);

                bool ok = false;
                if (cur_is_ram) {
                    std::lock_guard<std::mutex> lk(meta_mu_);
                    ram_pos_ = std::min<std::size_t>(static_cast<std::size_t>(cmd.seek_frame), ram_l_.size());
                    decoded_frames_cur_ = ram_pos_;
                    ok = true;
                } else {
                    ok = cur_dec->seek_frame(cmd.seek_frame, err);
                    if (ok) {
                        decoded_frames_cur_ = cmd.seek_frame;
                    }
                }
                if (ok) {
                    pos_frame_.store(cmd.seek_frame, std::memory_order_release);
                    stream_fault_.store(false, std::memory_order_release);
                    if (was_playing) {
                        rt_cmd_.store(RtTransition::Play, std::memory_order_release);
                    } else {
                        state_.store(static_cast<uint8_t>(DeckState::Cued), std::memory_order_release);
                    }
                } else {
                    set_fault("seek failed: " + err);
                }
                continue;
            }
        }

        // Handle Single/Cue auto-stop post-EOF: advance to next track and pre-cue!
        if (single_cue_stop_req_.exchange(false, std::memory_order_acq_rel)) {
            const int32_t next_idx = next_playlist_index();
            if (next_idx >= 0) {
                std::string next_path;
                {
                    std::lock_guard<std::mutex> lk(meta_mu_);
                    if (next_idx < static_cast<int32_t>(playlist_.size())) {
                        next_path = playlist_[static_cast<std::size_t>(next_idx)];
                        playlist_index_ = next_idx;
                    }
                }
                if (!next_path.empty()) {
                    std::lock_guard<std::mutex> lk(meta_mu_);
                    DecoderCmd cue_cmd;
                    cue_cmd.kind = CmdKind::LoadFile;
                    cue_cmd.path = next_path;
                    cue_cmd.playlist_index = next_idx;
                    cue_cmd.autoplay = false;
                    cmd_queue_.push_back(std::move(cue_cmd));
                    continue;
                }
            }
            // No next track: re-cue current track at 0 cleanly
            if (track_ready_.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lk(meta_mu_);
                DecoderCmd cue_cmd;
                cue_cmd.kind = CmdKind::SeekFrame;
                cue_cmd.seek_frame = 0;
                cue_cmd.autoplay = false;
                cmd_queue_.push_back(std::move(cue_cmd));
                continue;
            }
        }

        // Keep decoded RAM cushion full (2-4 s)
        const std::size_t readable = ring_l_.readable();
        cushion_frames_.store(readable, std::memory_order_relaxed);

        const bool has_source = cur_is_ram ? !ram_l_.empty() : cur_dec->is_open();
        if (!has_source || (primary_eof_ && !secondary_open_)) {
            std::unique_lock<std::mutex> lk(meta_mu_);
            cmd_cv_.wait_for(lk, std::chrono::milliseconds(10), [this]() {
                return stop_thread_.load(std::memory_order_acquire) ||
                       !cmd_queue_.empty() ||
                       single_cue_stop_req_.load(std::memory_order_acquire);
            });
            continue;
        }

        if (readable >= cushion_target_frames_) {
            std::unique_lock<std::mutex> lk(meta_mu_);
            cmd_cv_.wait_for(lk, std::chrono::milliseconds(5), [this]() {
                return stop_thread_.load(std::memory_order_acquire) ||
                       !cmd_queue_.empty() ||
                       single_cue_stop_req_.load(std::memory_order_acquire);
            });
            continue;
        }

        const std::size_t writable = std::min(ring_l_.writable(), ring_r_.writable());
        const std::size_t space = std::min({writable, cushion_target_frames_ - readable, kDecodeChunk});
        if (space == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        const PlayMode mode = static_cast<PlayMode>(mode_.load(std::memory_order_acquire));
        const uint32_t xf_ms = crossfade_ms_.load(std::memory_order_acquire);
        const uint64_t total_cur = total_frames_.load(std::memory_order_acquire);

        // Open secondary deck ahead of time when Continuous crossfade window approaches
        if (mode == PlayMode::Continuous && xf_ms > 0 && !secondary_open_ && !primary_eof_ && total_cur > 0) {
            const uint64_t xf_frames = (static_cast<uint64_t>(xf_ms) * sample_rate_) / 1000u;
            const uint64_t trigger = (total_cur > xf_frames) ? (total_cur - xf_frames) : 0;
            if (decoded_frames_cur_ >= trigger) {
                const int32_t next_idx = next_playlist_index();
                if (next_idx >= 0) {
                    std::string next_path;
                    {
                        std::lock_guard<std::mutex> lk(meta_mu_);
                        if (next_idx < static_cast<int32_t>(playlist_.size())) {
                            next_path = playlist_[static_cast<std::size_t>(next_idx)];
                        }
                    }
                    std::string xf_err;
                    if (!next_path.empty() && nxt_dec->open(next_path, sample_rate_, xf_err)) {
                        secondary_open_ = true;
                        pending_next_index_ = next_idx;
                        crossfade_frames_total_ = std::max<uint64_t>(1, xf_frames);
                        crossfade_frames_done_ = 0;
                    }
                }
            }
        }

        std::string err;
        std::size_t got_p = 0;
        DecodeStatus st_p = DecodeStatus::Eof;
        if (!primary_eof_) {
            read_source_frames(*cur_dec, cur_is_ram, ram_pos_,
                               dec_l_.data(), dec_r_.data(), space, got_p, st_p, err);
            if (st_p == DecodeStatus::Corrupt || st_p == DecodeStatus::IoError) {
                set_fault(st_p == DecodeStatus::IoError ? ("I/O error (USB unplugged?): " + err)
                                                        : ("corrupt audio stream: " + err));
                primary_eof_ = true;
            } else if (st_p == DecodeStatus::Eof) {
                primary_eof_ = true;
            }
        }

        // Handle Continuous crossfade mixing seamlessly before SPSC push
        if (secondary_open_ && crossfade_frames_total_ > 0) {
            std::size_t got_s = 0;
            const std::size_t xf_want = (got_p > 0) ? got_p : space;
            std::string s_err;
            const DecodeStatus st_s = nxt_dec->read_frames(xf_l_.data(), xf_r_.data(), xf_want, got_s, s_err);
            const std::size_t mix_n = std::max(got_p, got_s);

            for (std::size_t i = 0; i < mix_n; ++i) {
                const float t = static_cast<float>(
                    std::min<double>(1.0, static_cast<double>(crossfade_frames_done_) /
                                          static_cast<double>(crossfade_frames_total_)));
                const float g_out = std::cos(t * static_cast<float>(kHalfPi));
                const float g_in  = std::sin(t * static_cast<float>(kHalfPi));
                const float pl = (i < got_p) ? dec_l_[i] : 0.0f;
                const float pr = (i < got_p) ? dec_r_[i] : 0.0f;
                const float sl = (i < got_s) ? xf_l_[i] : 0.0f;
                const float sr = (i < got_s) ? xf_r_[i] : 0.0f;
                dec_l_[i] = pl * g_out + sl * g_in;
                dec_r_[i] = pr * g_out + sr * g_in;
                if (crossfade_frames_done_ < crossfade_frames_total_) {
                    ++crossfade_frames_done_;
                }
            }
            if (mix_n > 0) {
                ring_l_.push(dec_l_.data(), mix_n);
                ring_r_.push(dec_r_.data(), mix_n);
                decoded_frames_cur_ += mix_n;
            }
            if (primary_eof_ || crossfade_frames_done_ >= crossfade_frames_total_ || st_s == DecodeStatus::Eof) {
                // O(1) swap promotes secondary decoder to primary with ZERO gap
                cur_dec->close();
                std::swap(cur_dec, nxt_dec);
                cur_is_ram = false;
                secondary_open_ = false;
                primary_eof_ = (st_s == DecodeStatus::Eof);
                decoded_frames_cur_ = crossfade_frames_done_;
                crossfade_frames_total_ = 0;
                crossfade_frames_done_ = 0;
                {
                    std::lock_guard<std::mutex> lk(meta_mu_);
                    playlist_index_ = pending_next_index_;
                    primary_info_ = cur_dec->info();
                    ram_preloaded_ = false;
                }
                total_frames_.store(cur_dec->info().total_frames_out, std::memory_order_release);
                pos_frame_.store(decoded_frames_cur_, std::memory_order_release);
                pending_next_index_ = -1;
            }
            cushion_frames_.store(ring_l_.readable(), std::memory_order_relaxed);
            continue;
        }

        if (got_p > 0) {
            ring_l_.push(dec_l_.data(), got_p);
            ring_r_.push(dec_r_.data(), got_p);
            decoded_frames_cur_ += got_p;
            cushion_frames_.store(ring_l_.readable(), std::memory_order_relaxed);
        }

        // Gapless track advance in Continuous mode (crossfade == 0)
        if (primary_eof_ && !stream_fault_.load(std::memory_order_acquire)) {
            if (mode == PlayMode::Continuous) {
                const int32_t next_idx = next_playlist_index();
                if (next_idx >= 0) {
                    std::string next_path;
                    {
                        std::lock_guard<std::mutex> lk(meta_mu_);
                        if (next_idx < static_cast<int32_t>(playlist_.size())) {
                            next_path = playlist_[static_cast<std::size_t>(next_idx)];
                        }
                    }
                    std::string n_err;
                    if (!next_path.empty() && nxt_dec->open(next_path, sample_rate_, n_err)) {
                        cur_dec->close();
                        std::swap(cur_dec, nxt_dec);
                        cur_is_ram = false;
                        primary_eof_ = false;
                        decoded_frames_cur_ = 0;
                        {
                            std::lock_guard<std::mutex> lk(meta_mu_);
                            playlist_index_ = next_idx;
                            primary_info_ = cur_dec->info();
                            ram_preloaded_ = false;
                        }
                        total_frames_.store(cur_dec->info().total_frames_out, std::memory_order_release);
                        pos_frame_.store(0, std::memory_order_release);
                        stream_eof_.store(false, std::memory_order_release);
                        continue;
                    }
                }
            }
            stream_eof_.store(true, std::memory_order_release);
        }
    }
}

void DeckEngine::process_rt(float* out_l, float* out_r, uint32_t nframes) noexcept {
    rt_active_.store(true, std::memory_order_release);

    // 1. Honor consumer-side ring flush handshake (strict SPSC invariant)
    const uint64_t fgen = flush_gen_.load(std::memory_order_acquire);
    if (fgen != flush_ack_gen_.load(std::memory_order_relaxed)) {
        ring_l_.clear();
        ring_r_.clear();
        cushion_frames_.store(0, std::memory_order_relaxed);
        rt_phase_ = RtPhase::Silent;
        env_gain_ = 0.0f;
        env_step_ = 0.0f;
        env_rem_ = 0;
        last_l_ = 0.0f;
        last_r_ = 0.0f;
        flush_ack_gen_.store(fgen, std::memory_order_release);
    }

    // 2. Consume pending lock-free transport command (< 1 JACK cycle = 1.33 ms response)
    const uint8_t cmd = rt_cmd_.exchange(RtTransition::None, std::memory_order_acq_rel);
    if (cmd == RtTransition::Play) {
        env_step_ = (1.0f - env_gain_) / static_cast<float>(kMicroFadeSamples);
        env_rem_ = kMicroFadeSamples;
        rt_phase_ = RtPhase::FadeIn;
        state_.store(static_cast<uint8_t>(DeckState::Playing), std::memory_order_release);
    } else if (cmd == RtTransition::Pause) {
        if (rt_phase_ != RtPhase::Silent) {
            env_step_ = (0.0f - env_gain_) / static_cast<float>(kMicroFadeSamples);
            env_rem_ = kMicroFadeSamples;
            rt_phase_ = RtPhase::FadePause;
        } else {
            state_.store(static_cast<uint8_t>(DeckState::Paused), std::memory_order_release);
        }
    } else if (cmd == RtTransition::Stop || cmd == RtTransition::Cue) {
        if (rt_phase_ != RtPhase::Silent) {
            env_step_ = (0.0f - env_gain_) / static_cast<float>(kMicroFadeSamples);
            env_rem_ = kMicroFadeSamples;
            rt_phase_ = RtPhase::FadeStop;
        } else {
            state_.store(static_cast<uint8_t>(cmd == RtTransition::Cue ? DeckState::Cued : DeckState::Stopped),
                         std::memory_order_release);
        }
    } else if (cmd == RtTransition::FadeOut) {
        if (rt_phase_ != RtPhase::Silent) {
            const uint32_t ov = fadeout_override_ms_.load(std::memory_order_relaxed);
            const uint32_t ms = ov > 0 ? ov : fadeout_ms_.load(std::memory_order_relaxed);
            const uint32_t ramp = (static_cast<uint64_t>(ms) * sample_rate_) / 1000u;
            const uint32_t safe_ramp = ramp >= kMicroFadeSamples ? ramp : kMicroFadeSamples;
            env_step_ = (0.0f - env_gain_) / static_cast<float>(safe_ramp);
            env_rem_ = safe_ramp;
            rt_phase_ = RtPhase::FadeOut;
            state_.store(static_cast<uint8_t>(DeckState::Fading), std::memory_order_release);
        }
    }

    const float user_gain = target_gain_.load(std::memory_order_relaxed);
    float pk_l = 0.0f;
    float pk_r = 0.0f;

    uint32_t offset = 0;
    while (offset < nframes) {
        const uint32_t chunk = (nframes - offset > kMaxBlock) ? static_cast<uint32_t>(kMaxBlock) : (nframes - offset);
        float* dst_l = out_l + offset;
        float* dst_r = out_r + offset;

        if (rt_phase_ == RtPhase::Silent) {
            for (uint32_t i = 0; i < chunk; ++i) {
                dst_l[i] = 0.0f;
                dst_r[i] = 0.0f;
            }
            last_l_ = 0.0f;
            last_r_ = 0.0f;
            offset += chunk;
            continue;
        }

        if (rt_phase_ == RtPhase::FadeFault) {
            // Anti-pop ramp from last real sample to silence (never a click!)
            for (uint32_t i = 0; i < chunk; ++i) {
                if (env_rem_ > 0) {
                    env_gain_ += env_step_;
                    --env_rem_;
                    if (env_rem_ == 0) env_gain_ = 0.0f;
                }
                const float sl = last_l_ * env_gain_ * user_gain;
                const float sr = last_r_ * env_gain_ * user_gain;
                dst_l[i] = sl;
                dst_r[i] = sr;
                const float al = sl < 0.0f ? -sl : sl;
                const float ar = sr < 0.0f ? -sr : sr;
                if (al > pk_l) pk_l = al;
                if (ar > pk_r) pk_r = ar;
                if (env_rem_ == 0) {
                    rt_phase_ = RtPhase::Silent;
                    last_l_ = 0.0f;
                    last_r_ = 0.0f;
                    if (stream_fault_.load(std::memory_order_acquire)) {
                        state_.store(static_cast<uint8_t>(DeckState::Fault), std::memory_order_release);
                    } else if (stream_eof_.load(std::memory_order_acquire)) {
                        if (mode_.load(std::memory_order_acquire) == static_cast<uint8_t>(PlayMode::SingleCue)) {
                            single_cue_stop_req_.store(true, std::memory_order_release);
                            state_.store(static_cast<uint8_t>(DeckState::Cued), std::memory_order_release);
                        } else {
                            state_.store(static_cast<uint8_t>(DeckState::Stopped), std::memory_order_release);
                        }
                    } else {
                        state_.store(static_cast<uint8_t>(DeckState::Fault), std::memory_order_release);
                    }
                    for (uint32_t j = i + 1; j < chunk; ++j) {
                        dst_l[j] = 0.0f;
                        dst_r[j] = 0.0f;
                    }
                    break;
                }
            }
            offset += chunk;
            continue;
        }

        const std::size_t pop_l = ring_l_.pop(rt_tmp_l_, chunk);
        const std::size_t pop_r = ring_r_.pop(rt_tmp_r_, chunk);
        const uint32_t got = static_cast<uint32_t>(pop_l < pop_r ? pop_l : pop_r);
        if (got > 0) {
            pos_frame_.fetch_add(got, std::memory_order_relaxed);
        }

        // Check for fault, EOF, or unexpected underrun
        const bool fault_now = stream_fault_.load(std::memory_order_acquire);
        const bool eof_now = stream_eof_.load(std::memory_order_acquire);

        for (uint32_t i = 0; i < got; ++i) {
            if (env_rem_ > 0) {
                env_gain_ += env_step_;
                --env_rem_;
                if (env_rem_ == 0) {
                    if (rt_phase_ == RtPhase::FadeIn) {
                        env_gain_ = 1.0f;
                        rt_phase_ = RtPhase::Playing;
                    } else if (rt_phase_ == RtPhase::FadePause) {
                        env_gain_ = 0.0f;
                        rt_phase_ = RtPhase::Silent;
                        state_.store(static_cast<uint8_t>(DeckState::Paused), std::memory_order_release);
                    } else if (rt_phase_ == RtPhase::FadeStop || rt_phase_ == RtPhase::FadeOut) {
                        env_gain_ = 0.0f;
                        rt_phase_ = RtPhase::Silent;
                        state_.store(static_cast<uint8_t>(DeckState::Stopped), std::memory_order_release);
                    }
                }
            }
            last_l_ = rt_tmp_l_[i];
            last_r_ = rt_tmp_r_[i];
            const float sl = last_l_ * env_gain_ * user_gain;
            const float sr = last_r_ * env_gain_ * user_gain;
            dst_l[i] = sl;
            dst_r[i] = sr;
            const float al = sl < 0.0f ? -sl : sl;
            const float ar = sr < 0.0f ? -sr : sr;
            if (al > pk_l) pk_l = al;
            if (ar > pk_r) pk_r = ar;
        }

        if (got < chunk) {
            if (!eof_now && !fault_now && rt_phase_ != RtPhase::Silent) {
                underruns_.fetch_add(1, std::memory_order_relaxed);
            }
            // Start anti-pop micro-fade from last_l_/last_r_ down to 0
            if (env_gain_ > 0.0001f) {
                env_step_ = (0.0f - env_gain_) / static_cast<float>(kMicroFadeSamples);
                env_rem_ = kMicroFadeSamples;
                rt_phase_ = RtPhase::FadeFault;
                for (uint32_t i = got; i < chunk; ++i) {
                    if (env_rem_ > 0) {
                        env_gain_ += env_step_;
                        --env_rem_;
                        if (env_rem_ == 0) env_gain_ = 0.0f;
                    }
                    const float sl = last_l_ * env_gain_ * user_gain;
                    const float sr = last_r_ * env_gain_ * user_gain;
                    dst_l[i] = sl;
                    dst_r[i] = sr;
                    if (env_rem_ == 0) {
                        rt_phase_ = RtPhase::Silent;
                        last_l_ = 0.0f;
                        last_r_ = 0.0f;
                        if (fault_now) {
                            state_.store(static_cast<uint8_t>(DeckState::Fault), std::memory_order_release);
                        } else if (eof_now && mode_.load(std::memory_order_acquire) == static_cast<uint8_t>(PlayMode::SingleCue)) {
                            single_cue_stop_req_.store(true, std::memory_order_release);
                            state_.store(static_cast<uint8_t>(DeckState::Cued), std::memory_order_release);
                        } else {
                            state_.store(static_cast<uint8_t>(DeckState::Stopped), std::memory_order_release);
                        }
                        for (uint32_t j = i + 1; j < chunk; ++j) {
                            dst_l[j] = 0.0f;
                            dst_r[j] = 0.0f;
                        }
                        break;
                    }
                }
            } else {
                for (uint32_t i = got; i < chunk; ++i) {
                    dst_l[i] = 0.0f;
                    dst_r[i] = 0.0f;
                }
                rt_phase_ = RtPhase::Silent;
                last_l_ = 0.0f;
                last_r_ = 0.0f;
                if (fault_now) {
                    state_.store(static_cast<uint8_t>(DeckState::Fault), std::memory_order_release);
                } else if (eof_now && mode_.load(std::memory_order_acquire) == static_cast<uint8_t>(PlayMode::SingleCue)) {
                    single_cue_stop_req_.store(true, std::memory_order_release);
                    state_.store(static_cast<uint8_t>(DeckState::Cued), std::memory_order_release);
                } else {
                    state_.store(static_cast<uint8_t>(DeckState::Stopped), std::memory_order_release);
                }
            }
        } else if (fault_now && rt_phase_ == RtPhase::Playing) {
            // Immediate anti-pop fade when decoder flags fault even if ring still has data
            env_step_ = (0.0f - env_gain_) / static_cast<float>(kMicroFadeSamples);
            env_rem_ = kMicroFadeSamples;
            rt_phase_ = RtPhase::FadeFault;
        }

        offset += chunk;
    }

    peak_l_.store(pk_l, std::memory_order_relaxed);
    peak_r_.store(pk_r, std::memory_order_relaxed);
}

DeckStatus DeckEngine::snapshot() const {
    DeckStatus s;
    s.id = id_;
    s.state = static_cast<DeckState>(state_.load(std::memory_order_acquire));
    s.mode = static_cast<PlayMode>(mode_.load(std::memory_order_acquire));
    s.loop = loop_.load(std::memory_order_acquire);
    s.crossfade_ms = crossfade_ms_.load(std::memory_order_acquire);
    s.fadeout_ms = fadeout_ms_.load(std::memory_order_acquire);
    s.pos_frame = pos_frame_.load(std::memory_order_relaxed);
    s.total_frames = total_frames_.load(std::memory_order_relaxed);
    s.pos_sec = static_cast<double>(s.pos_frame) / static_cast<double>(sample_rate_);
    s.duration_sec = static_cast<double>(s.total_frames) / static_cast<double>(sample_rate_);
    s.cushion_ms = (static_cast<double>(cushion_frames_.load(std::memory_order_relaxed)) * 1000.0) /
                   static_cast<double>(sample_rate_);
    s.underruns = underruns_.load(std::memory_order_relaxed);
    s.peak_l = peak_l_.load(std::memory_order_relaxed);
    s.peak_r = peak_r_.load(std::memory_order_relaxed);

    std::lock_guard<std::mutex> lk(meta_mu_);
    s.ram_preloaded = ram_preloaded_;
    s.playlist_index = playlist_index_;
    s.playlist = playlist_;
    s.current_path = primary_info_.path;
    s.codec_name = primary_info_.codec_name;
    s.source_sample_rate = primary_info_.source_sample_rate;
    s.source_channels = primary_info_.source_channels;
    s.fault_active = fault_active_;
    s.fault_message = fault_message_;
    return s;
}

} // namespace olms::player

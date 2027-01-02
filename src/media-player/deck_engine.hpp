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

#ifndef OLMS_MEDIA_PLAYER_DECK_ENGINE_HPP
#define OLMS_MEDIA_PLAYER_DECK_ENGINE_HPP

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../media-gateway/spsc_ring.hpp"
#include "audio_decoder.hpp"

#if defined(__clang__) && defined(OLMS_ENABLE_RTSAN)
#define OLMS_NONBLOCKING [[clang::nonblocking]]
#else
#define OLMS_NONBLOCKING
#endif

namespace olms::player {

enum class DeckState : uint8_t {
    Empty   = 0,
    Stopped = 1,
    Cued    = 2,
    Playing = 3,
    Paused  = 4,
    Fading  = 5,
    Fault   = 6,
};

enum class PlayMode : uint8_t {
    SingleCue  = 0,
    Continuous = 1,
};

struct DeckConfig {
    std::string id{"a"};
    uint32_t sample_rate{48000};
    double cushion_sec{3.0};           // Target decoded RAM cushion (2.0..4.0 s)
    uint32_t fadeout_ms{3000};         // Default 3 s Fade-Out
    uint32_t crossfade_ms{0};          // Default 0 ms crossfade (0..10000 ms)
    std::size_t max_emergency_ram_mb{128};
    int decoder_nice{-10};
    int pin_core{0};                   // Strictly Core 0 (ADR-012)
};

struct DeckStatus {
    std::string id;
    DeckState state{DeckState::Empty};
    PlayMode mode{PlayMode::SingleCue};
    bool loop{false};
    bool ram_preloaded{false};
    uint32_t crossfade_ms{0};
    uint32_t fadeout_ms{3000};
    uint64_t pos_frame{0};
    uint64_t total_frames{0};
    double pos_sec{0.0};
    double duration_sec{0.0};
    double cushion_ms{0.0};
    uint64_t underruns{0};
    float peak_l{0.0f};
    float peak_r{0.0f};
    int32_t playlist_index{-1};
    std::vector<std::string> playlist;
    std::string current_path;
    std::string codec_name;
    uint32_t source_sample_rate{0};
    uint32_t source_channels{0};
    std::string fault_message;
    bool fault_active{false};
};

// Lock-free Core 0 stereo playback deck backed by olms::SpscRing (2-4 s RAM cushion).
// Threading model:
//   - JACK RT callback calls ONLY process_rt() (zero alloc, zero locks, zero syscalls).
//   - Single decoder thread (Nice=-10, Core 0) refills ring_l_/ring_r_ and handles
//     equal-power crossfade blending between consecutive playlist tracks off-RT.
//   - SPSC ownership is strictly preserved: only process_rt() calls ring.clear()
//     via flush_gen_ / flush_ack_gen_ handshake.
class DeckEngine {
public:
    static constexpr std::size_t kRingMinCapacity = 262144; // ~5.46 s @ 48 kHz (power of 2)
    static constexpr std::size_t kMaxBlock = 4096;
    static constexpr uint32_t kMicroFadeSamples = 240;      // 5 ms @ 48 kHz anti-pop ramp
    static constexpr std::size_t kDecodeChunk = 4096;

    explicit DeckEngine(const DeckConfig& cfg);
    ~DeckEngine();

    DeckEngine(const DeckEngine&) = delete;
    DeckEngine& operator=(const DeckEngine&) = delete;

    void start();
    void stop_thread();

    // Off-RT control operations (thread-safe)
    bool load_track(const std::string& path, bool autoplay, std::string& err_out);
    bool load_emergency_ram(const std::string& path, bool autoplay, std::string& err_out);
    bool set_playlist(const std::vector<std::string>& tracks,
                      int32_t start_index,
                      bool autoplay,
                      std::string& err_out);

    void cmd_play();
    void cmd_pause();
    void cmd_stop();
    void cmd_cue();
    void cmd_fadeout(uint32_t ms = 0);
    bool cmd_seek(double sec, std::string& err_out);
    bool cmd_next(bool autoplay, std::string& err_out);
    bool cmd_prev(bool autoplay, std::string& err_out);
    void set_mode(PlayMode mode);
    void set_loop(bool loop);
    void set_crossfade_ms(uint32_t ms);
    void set_fadeout_ms(uint32_t ms);
    void set_gain(float gain_linear);
    void clear_fault();

    // Strictly real-time JACK callback entry point (zero alloc, zero locks, zero syscalls).
    void process_rt(float* out_l, float* out_r, uint32_t nframes) noexcept OLMS_NONBLOCKING;

    DeckStatus snapshot() const;
    double cushion_target_sec() const noexcept { return cushion_target_sec_; }

private:
    enum class CmdKind : uint8_t {
        LoadFile,
        LoadRam,
        SeekFrame,
        CueTrack,
        NextTrack,
        PrevTrack,
    };

    struct DecoderCmd {
        CmdKind kind{CmdKind::LoadFile};
        std::string path;
        int32_t playlist_index{-1};
        uint64_t seek_frame{0};
        bool autoplay{false};
        bool is_ram{false};
    };

    struct RtTransition {
        enum : uint8_t {
            None    = 0,
            Play    = 1,
            Pause   = 2,
            Stop    = 3,
            FadeOut = 4,
            Cue     = 5,
        };
    };

    void decoder_loop();
    void request_rt_flush_and_wait();
    bool open_primary_file(const std::string& path, bool ram_mode, std::string& err_out);
    bool open_secondary_file(const std::string& path, std::string& err_out);
    void promote_secondary_to_primary();
    int32_t next_playlist_index() const noexcept;
    void set_fault(const std::string& msg);
    void clear_track_meta();
    void read_source_frames(AudioDecoder& dec,
                            bool use_ram,
                            std::size_t& ram_pos,
                            float* dst_l,
                            float* dst_r,
                            std::size_t max_frames,
                            std::size_t& got,
                            DecodeStatus& status,
                            std::string& err);

    const std::string id_;
    const uint32_t sample_rate_;
    double cushion_target_sec_;
    std::size_t cushion_target_frames_;
    std::size_t max_emergency_ram_bytes_;
    int decoder_nice_;
    int pin_core_;

    // Pre-allocated lock-free SPSC rings (strictly single-producer decoder, single-consumer RT)
    olms::SpscRing ring_l_{kRingMinCapacity};
    olms::SpscRing ring_r_{kRingMinCapacity};

    // Handshake so ONLY process_rt() calls ring.clear()
    alignas(64) std::atomic<uint64_t> flush_gen_{0};
    alignas(64) std::atomic<uint64_t> flush_ack_gen_{0};

    // Cross-thread control atomics (lock-free RT read)
    alignas(64) std::atomic<uint8_t> rt_cmd_{RtTransition::None};
    alignas(64) std::atomic<uint8_t> state_{static_cast<uint8_t>(DeckState::Empty)};
    alignas(64) std::atomic<uint8_t> mode_{static_cast<uint8_t>(PlayMode::SingleCue)};
    alignas(64) std::atomic<bool> loop_{false};
    alignas(64) std::atomic<bool> stream_eof_{false};
    alignas(64) std::atomic<bool> stream_fault_{false};
    alignas(64) std::atomic<bool> single_cue_stop_req_{false};
    alignas(64) std::atomic<bool> track_ready_{false};
    alignas(64) std::atomic<bool> rt_active_{false};
    alignas(64) std::atomic<uint32_t> fadeout_ms_{3000};
    alignas(64) std::atomic<uint32_t> fadeout_override_ms_{0};
    alignas(64) std::atomic<uint32_t> crossfade_ms_{0};
    alignas(64) std::atomic<float> target_gain_{1.0f};
    alignas(64) std::atomic<uint64_t> pos_frame_{0};
    alignas(64) std::atomic<uint64_t> total_frames_{0};
    alignas(64) std::atomic<uint64_t> underruns_{0};
    alignas(64) std::atomic<uint64_t> cushion_frames_{0};
    alignas(64) std::atomic<float> peak_l_{0.0f};
    alignas(64) std::atomic<float> peak_r_{0.0f};

    // RT-thread-private state (touched ONLY inside process_rt())
    enum class RtPhase : uint8_t {
        Silent     = 0,
        FadeIn     = 1,
        Playing    = 2,
        FadePause  = 3,
        FadeStop   = 4,
        FadeOut    = 5,
        FadeFault  = 6,
    };
    RtPhase rt_phase_{RtPhase::Silent};
    float env_gain_{0.0f};
    float env_step_{0.0f};
    uint32_t env_rem_{0};
    float last_l_{0.0f};
    float last_r_{0.0f};
    float rt_tmp_l_[kMaxBlock]{};
    float rt_tmp_r_[kMaxBlock]{};

    // Decoder thread state & synchronization (off-RT only)
    std::thread decoder_thread_;
    std::atomic<bool> stop_thread_{false};
    mutable std::mutex meta_mu_;
    std::condition_variable cmd_cv_;
    std::deque<DecoderCmd> cmd_queue_;

    std::vector<std::string> playlist_;
    int32_t playlist_index_{-1};
    TrackInfo primary_info_{};
    bool ram_preloaded_{false};
    bool fault_active_{false};
    std::string fault_message_;

    // Decoder-thread-owned FFmpeg decoders & RAM preload buffers
    AudioDecoder primary_dec_;
    AudioDecoder secondary_dec_;
    std::vector<float> ram_l_;
    std::vector<float> ram_r_;
    std::size_t ram_pos_{0};
    bool primary_eof_{false};
    bool secondary_open_{false};
    uint64_t decoded_frames_cur_{0};
    uint64_t crossfade_frames_total_{0};
    uint64_t crossfade_frames_done_{0};
    int32_t pending_next_index_{-1};

    // Pre-allocated decoder scratch buffers
    std::vector<float> dec_l_;
    std::vector<float> dec_r_;
    std::vector<float> xf_l_;
    std::vector<float> xf_r_;
};

} // namespace olms::player

#endif // OLMS_MEDIA_PLAYER_DECK_ENGINE_HPP

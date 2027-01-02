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

#ifndef OLMS_MEDIA_PLAYER_AUDIO_DECODER_HPP
#define OLMS_MEDIA_PLAYER_AUDIO_DECODER_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct AVFormatContext;
struct AVCodecContext;
struct AVPacket;
struct AVFrame;
struct SwrContext;

namespace olms::player {

enum class DecodeStatus : uint8_t {
    Ok = 0,
    Eof = 1,
    Corrupt = 2,
    IoError = 3,
};

struct TrackInfo {
    std::string path;
    std::string codec_name;
    std::string container_name;
    uint32_t source_sample_rate{0};
    uint32_t source_channels{0};
    uint64_t total_frames_out{0}; // Estimated frames at output sample rate
    double duration_sec{0.0};
    bool ram_preloaded{false};
};

// Returns true if file extension is in the producer-approved whitelist:
// .mp3, .wav, .flac, .ogg, .m4a, .aiff, .aif, .aifc, .opus
bool is_supported_extension(const std::string& path) noexcept;

// FFmpeg 9.1 (libavformat 63 / libavcodec 63 / libswresample 7) stereo float32 decoder.
// Uses modern AVChannelLayout and swr_alloc_set_opts2 APIs.
// Outputs planar stereo float32 resampled to target_sample_rate (default 48000 Hz).
class AudioDecoder {
public:
    AudioDecoder() = default;
    ~AudioDecoder();

    AudioDecoder(const AudioDecoder&) = delete;
    AudioDecoder& operator=(const AudioDecoder&) = delete;

    // Opens a file for streaming decode to target_sample_rate stereo float32.
    bool open(const std::string& path, uint32_t target_sample_rate, std::string& err_out);

    // Decodes an entire track into RAM and closes the file descriptor immediately.
    // Suitable for emergency USB single-track playback immune to sudden unplug.
    bool load_to_ram(const std::string& path,
                     uint32_t target_sample_rate,
                     std::size_t max_bytes,
                     std::vector<float>& out_l,
                     std::vector<float>& out_r,
                     TrackInfo& info_out,
                     std::string& err_out);

    void close() noexcept;

    bool is_open() const noexcept { return fmt_ctx_ != nullptr; }
    const TrackInfo& info() const noexcept { return info_; }

    // Decodes up to max_frames planar stereo float32 samples into out_l/out_r.
    // Sets frames_out to the exact number of decoded frames written.
    DecodeStatus read_frames(float* out_l,
                             float* out_r,
                             std::size_t max_frames,
                             std::size_t& frames_out,
                             std::string& err_out);

    // Seeks to frame index in output sample rate domain.
    bool seek_frame(uint64_t target_frame_out, std::string& err_out);

private:
    bool init_swr(uint32_t target_sr, std::string& err_out);
    DecodeStatus decode_more_into_pending(std::string& err_out);
    void flush_pending() noexcept;

    AVFormatContext* fmt_ctx_{nullptr};
    AVCodecContext* codec_ctx_{nullptr};
    AVPacket* pkt_{nullptr};
    AVFrame* frame_{nullptr};
    SwrContext* swr_{nullptr};
    int stream_idx_{-1};
    uint32_t target_sr_{48000};
    bool decoder_flushed_{false};
    int consecutive_corrupt_{0};

    // Leftover decoded stereo frames from previous read_frames() call
    std::vector<float> pending_l_;
    std::vector<float> pending_r_;
    std::size_t pending_pos_{0};
    std::vector<float> resample_tmp_;

    TrackInfo info_{};
};

} // namespace olms::player

#endif // OLMS_MEDIA_PLAYER_AUDIO_DECODER_HPP

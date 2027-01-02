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

#include "audio_decoder.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace olms::player {

namespace {

std::string av_err_str(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

std::string lower_ext(const std::string& path) {
    const auto dot = path.find_last_of('.');
    const auto slash = path.find_last_of('/');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
        return {};
    }
    std::string ext = path.substr(dot);
    for (char& c : ext) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return ext;
}

bool is_io_errnum(int err) noexcept {
    return err == AVERROR(EIO) ||
           err == AVERROR(ENODEV) ||
           err == AVERROR(ENXIO) ||
           err == AVERROR(EPIPE) ||
           err == AVERROR(ENOENT) ||
           err == AVERROR(ESTALE) ||
           err == AVERROR(EROFS) ||
           err == AVERROR(EBADF);
}

} // namespace

bool is_supported_extension(const std::string& path) noexcept {
    const std::string ext = lower_ext(path);
    return ext == ".mp3"  ||
           ext == ".wav"  ||
           ext == ".flac" ||
           ext == ".ogg"  ||
           ext == ".m4a"  ||
           ext == ".aiff" ||
           ext == ".aif"  ||
           ext == ".aifc" ||
           ext == ".opus";
}

AudioDecoder::~AudioDecoder() {
    close();
}

void AudioDecoder::close() noexcept {
    flush_pending();
    if (swr_) {
        swr_free(&swr_);
        swr_ = nullptr;
    }
    if (frame_) {
        av_frame_free(&frame_);
        frame_ = nullptr;
    }
    if (pkt_) {
        av_packet_free(&pkt_);
        pkt_ = nullptr;
    }
    if (codec_ctx_) {
        avcodec_free_context(&codec_ctx_);
        codec_ctx_ = nullptr;
    }
    if (fmt_ctx_) {
        avformat_close_input(&fmt_ctx_);
        fmt_ctx_ = nullptr;
    }
    stream_idx_ = -1;
    decoder_flushed_ = false;
    consecutive_corrupt_ = 0;
    info_ = TrackInfo{};
}

void AudioDecoder::flush_pending() noexcept {
    pending_l_.clear();
    pending_r_.clear();
    pending_pos_ = 0;
}

bool AudioDecoder::init_swr(uint32_t target_sr, std::string& err_out) {
    AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
    AVChannelLayout in_layout{};
    int rc = 0;

    if (codec_ctx_->ch_layout.nb_channels > 0 && codec_ctx_->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC) {
        rc = av_channel_layout_copy(&in_layout, &codec_ctx_->ch_layout);
    } else {
        const int nch = codec_ctx_->ch_layout.nb_channels > 0 ? codec_ctx_->ch_layout.nb_channels : 2;
        av_channel_layout_default(&in_layout, nch);
    }
    if (rc < 0) {
        err_out = "channel layout copy failed: " + av_err_str(rc);
        return false;
    }

    SwrContext* swr = nullptr;
    rc = swr_alloc_set_opts2(&swr,
                             &out_layout,
                             AV_SAMPLE_FMT_FLT,
                             static_cast<int>(target_sr),
                             &in_layout,
                             codec_ctx_->sample_fmt,
                             codec_ctx_->sample_rate,
                             0,
                             nullptr);
    av_channel_layout_uninit(&in_layout);
    if (rc < 0 || !swr) {
        err_out = "swr_alloc_set_opts2 failed: " + av_err_str(rc);
        return false;
    }

    // Duplicate mono cleanly to L+R at equal level
    if (codec_ctx_->ch_layout.nb_channels == 1) {
        double matrix[2] = {1.0, 1.0};
        swr_set_matrix(swr, matrix, 1);
    }

    rc = swr_init(swr);
    if (rc < 0) {
        swr_free(&swr);
        err_out = "swr_init failed: " + av_err_str(rc);
        return false;
    }

    swr_ = swr;
    return true;
}

bool AudioDecoder::open(const std::string& path, uint32_t target_sample_rate, std::string& err_out) {
    close();
    target_sr_ = target_sample_rate > 0 ? target_sample_rate : 48000;

    int rc = avformat_open_input(&fmt_ctx_, path.c_str(), nullptr, nullptr);
    if (rc < 0) {
        err_out = "open failed: " + av_err_str(rc);
        close();
        return false;
    }

    rc = avformat_find_stream_info(fmt_ctx_, nullptr);
    if (rc < 0) {
        err_out = "find_stream_info failed: " + av_err_str(rc);
        close();
        return false;
    }

    const AVCodec* decoder = nullptr;
    stream_idx_ = av_find_best_stream(fmt_ctx_, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    if (stream_idx_ < 0 || !decoder) {
        err_out = "no decodable audio stream found";
        close();
        return false;
    }

    AVStream* st = fmt_ctx_->streams[stream_idx_];
    codec_ctx_ = avcodec_alloc_context3(decoder);
    if (!codec_ctx_) {
        err_out = "avcodec_alloc_context3 failed";
        close();
        return false;
    }

    rc = avcodec_parameters_to_context(codec_ctx_, st->codecpar);
    if (rc < 0) {
        err_out = "parameters_to_context failed: " + av_err_str(rc);
        close();
        return false;
    }

    codec_ctx_->pkt_timebase = st->time_base;

    rc = avcodec_open2(codec_ctx_, decoder, nullptr);
    if (rc < 0) {
        err_out = "avcodec_open2 failed: " + av_err_str(rc);
        close();
        return false;
    }

    if (codec_ctx_->sample_rate <= 0 || codec_ctx_->ch_layout.nb_channels <= 0) {
        err_out = "invalid audio parameters (sample rate or channels <= 0)";
        close();
        return false;
    }

    if (!init_swr(target_sr_, err_out)) {
        close();
        return false;
    }

    pkt_ = av_packet_alloc();
    frame_ = av_frame_alloc();
    if (!pkt_ || !frame_) {
        err_out = "failed to allocate AVPacket/AVFrame";
        close();
        return false;
    }

    double dur = 0.0;
    if (st->duration > 0 && st->time_base.den > 0) {
        dur = static_cast<double>(st->duration) * av_q2d(st->time_base);
    } else if (fmt_ctx_->duration > 0) {
        dur = static_cast<double>(fmt_ctx_->duration) / static_cast<double>(AV_TIME_BASE);
    }
    if (!std::isfinite(dur) || dur < 0.0) {
        dur = 0.0;
    }

    info_.path = path;
    info_.codec_name = decoder->name ? decoder->name : "unknown";
    info_.container_name = (fmt_ctx_->iformat && fmt_ctx_->iformat->name) ? fmt_ctx_->iformat->name : "unknown";
    info_.source_sample_rate = static_cast<uint32_t>(codec_ctx_->sample_rate);
    info_.source_channels = static_cast<uint32_t>(codec_ctx_->ch_layout.nb_channels);
    info_.duration_sec = dur;
    info_.total_frames_out = static_cast<uint64_t>(std::llround(dur * static_cast<double>(target_sr_)));
    info_.ram_preloaded = false;
    return true;
}

DecodeStatus AudioDecoder::decode_more_into_pending(std::string& err_out) {
    if (!fmt_ctx_ || !codec_ctx_ || !swr_) {
        err_out = "decoder not open";
        return DecodeStatus::IoError;
    }

    flush_pending();

    auto append_converted = [&](const uint8_t* const* in_data, int in_samples) -> bool {
        const int64_t delay = swr_get_delay(swr_, codec_ctx_->sample_rate);
        const int out_cap = static_cast<int>(av_rescale_rnd(
            delay + static_cast<int64_t>(in_samples),
            static_cast<int64_t>(target_sr_),
            static_cast<int64_t>(codec_ctx_->sample_rate),
            AV_ROUND_UP)) + 64;
        if (out_cap <= 0) return true;

        const std::size_t needed_floats = static_cast<std::size_t>(out_cap) * 2u;
        if (resample_tmp_.size() < needed_floats) {
            resample_tmp_.resize(needed_floats);
        }

        uint8_t* out_planes[1] = {reinterpret_cast<uint8_t*>(resample_tmp_.data())};
        const int got = swr_convert(swr_, out_planes, out_cap, in_data, in_samples);
        if (got < 0) {
            err_out = "swr_convert failed: " + av_err_str(got);
            return false;
        }
        if (got > 0) {
            pending_l_.reserve(pending_l_.size() + static_cast<std::size_t>(got));
            pending_r_.reserve(pending_r_.size() + static_cast<std::size_t>(got));
            for (int i = 0; i < got; ++i) {
                float l = resample_tmp_[static_cast<std::size_t>(i) * 2u];
                float r = resample_tmp_[static_cast<std::size_t>(i) * 2u + 1u];
                if (!std::isfinite(l)) l = 0.0f;
                if (!std::isfinite(r)) r = 0.0f;
                pending_l_.push_back(l);
                pending_r_.push_back(r);
            }
        }
        return true;
    };

    while (pending_l_.empty()) {
        int rc = avcodec_receive_frame(codec_ctx_, frame_);
        if (rc == 0) {
            consecutive_corrupt_ = 0;
            if (!append_converted(const_cast<const uint8_t* const*>(frame_->extended_data),
                                  frame_->nb_samples)) {
                av_frame_unref(frame_);
                return DecodeStatus::Corrupt;
            }
            av_frame_unref(frame_);
            if (!pending_l_.empty()) {
                return DecodeStatus::Ok;
            }
            continue;
        }
        if (rc == AVERROR_EOF) {
            if (!append_converted(nullptr, 0)) {
                return DecodeStatus::Corrupt;
            }
            if (!pending_l_.empty()) {
                return DecodeStatus::Ok;
            }
            return DecodeStatus::Eof;
        }
        if (rc != AVERROR(EAGAIN)) {
            ++consecutive_corrupt_;
            err_out = "avcodec_receive_frame failed: " + av_err_str(rc);
            if (consecutive_corrupt_ >= 4) {
                return DecodeStatus::Corrupt;
            }
            continue;
        }

        if (decoder_flushed_) {
            if (!append_converted(nullptr, 0)) {
                return DecodeStatus::Corrupt;
            }
            return pending_l_.empty() ? DecodeStatus::Eof : DecodeStatus::Ok;
        }

        while (true) {
            rc = av_read_frame(fmt_ctx_, pkt_);
            if (rc == AVERROR_EOF) {
                decoder_flushed_ = true;
                avcodec_send_packet(codec_ctx_, nullptr);
                break;
            }
            if (rc < 0) {
                if (is_io_errnum(rc)) {
                    err_out = "I/O read error: " + av_err_str(rc);
                    return DecodeStatus::IoError;
                }
                ++consecutive_corrupt_;
                err_out = "corrupt packet/frame: " + av_err_str(rc);
                if (consecutive_corrupt_ >= 4) {
                    return DecodeStatus::Corrupt;
                }
                continue;
            }

            if (pkt_->stream_index != stream_idx_) {
                av_packet_unref(pkt_);
                continue;
            }

            rc = avcodec_send_packet(codec_ctx_, pkt_);
            av_packet_unref(pkt_);
            if (rc < 0 && rc != AVERROR(EAGAIN)) {
                if (rc == AVERROR_EOF) {
                    decoder_flushed_ = true;
                    break;
                }
                ++consecutive_corrupt_;
                err_out = "corrupt codec packet: " + av_err_str(rc);
                if (consecutive_corrupt_ >= 4) {
                    return DecodeStatus::Corrupt;
                }
                continue;
            }
            break;
        }
    }

    return DecodeStatus::Ok;
}

DecodeStatus AudioDecoder::read_frames(float* out_l,
                                       float* out_r,
                                       std::size_t max_frames,
                                       std::size_t& frames_out,
                                       std::string& err_out) {
    frames_out = 0;
    if (max_frames == 0) return DecodeStatus::Ok;

    while (frames_out < max_frames) {
        if (pending_pos_ < pending_l_.size()) {
            const std::size_t avail = pending_l_.size() - pending_pos_;
            const std::size_t n = std::min(avail, max_frames - frames_out);
            std::memcpy(out_l + frames_out, pending_l_.data() + pending_pos_, n * sizeof(float));
            std::memcpy(out_r + frames_out, pending_r_.data() + pending_pos_, n * sizeof(float));
            pending_pos_ += n;
            frames_out += n;
            continue;
        }
        const DecodeStatus st = decode_more_into_pending(err_out);
        if (st == DecodeStatus::Eof) {
            return frames_out > 0 ? DecodeStatus::Ok : DecodeStatus::Eof;
        }
        if (st != DecodeStatus::Ok) {
            return st;
        }
    }
    return DecodeStatus::Ok;
}

bool AudioDecoder::seek_frame(uint64_t target_frame_out, std::string& err_out) {
    if (!fmt_ctx_ || !codec_ctx_ || stream_idx_ < 0) {
        err_out = "decoder not open";
        return false;
    }

    AVStream* st = fmt_ctx_->streams[stream_idx_];
    const double sec = static_cast<double>(target_frame_out) / static_cast<double>(target_sr_);
    const int64_t ts = (st->time_base.num > 0 && st->time_base.den > 0)
        ? static_cast<int64_t>(std::llround(sec / av_q2d(st->time_base)))
        : static_cast<int64_t>(std::llround(sec * static_cast<double>(AV_TIME_BASE)));
    const int flags = AVSEEK_FLAG_BACKWARD;
    const int rc = av_seek_frame(fmt_ctx_, (st->time_base.num > 0) ? stream_idx_ : -1, ts, flags);
    if (rc < 0) {
        err_out = "seek failed: " + av_err_str(rc);
        return false;
    }
    avcodec_flush_buffers(codec_ctx_);
    if (swr_) {
        swr_free(&swr_);
        if (!init_swr(target_sr_, err_out)) {
            return false;
        }
    }
    flush_pending();
    decoder_flushed_ = false;
    consecutive_corrupt_ = 0;
    return true;
}

bool AudioDecoder::load_to_ram(const std::string& path,
                               uint32_t target_sample_rate,
                               std::size_t max_bytes,
                               std::vector<float>& out_l,
                               std::vector<float>& out_r,
                               TrackInfo& info_out,
                               std::string& err_out) {
    out_l.clear();
    out_r.clear();
    if (!open(path, target_sample_rate, err_out)) {
        return false;
    }

    const std::size_t max_frames = max_bytes / (2u * sizeof(float));
    if (info_.total_frames_out > max_frames && info_.total_frames_out > 0) {
        err_out = "track exceeds emergency RAM pre-load limit";
        close();
        return false;
    }

    if (info_.total_frames_out > 0 && info_.total_frames_out <= max_frames) {
        out_l.reserve(static_cast<std::size_t>(info_.total_frames_out));
        out_r.reserve(static_cast<std::size_t>(info_.total_frames_out));
    }

    constexpr std::size_t kChunk = 4096;
    std::vector<float> tmp_l(kChunk);
    std::vector<float> tmp_r(kChunk);

    while (true) {
        std::size_t got = 0;
        const DecodeStatus st = read_frames(tmp_l.data(), tmp_r.data(), kChunk, got, err_out);
        if (got > 0) {
            if (out_l.size() + got > max_frames) {
                out_l.clear();
                out_r.clear();
                err_out = "track exceeded emergency RAM pre-load limit during decode";
                close();
                return false;
            }
            out_l.insert(out_l.end(), tmp_l.begin(), tmp_l.begin() + static_cast<std::ptrdiff_t>(got));
            out_r.insert(out_r.end(), tmp_r.begin(), tmp_r.begin() + static_cast<std::ptrdiff_t>(got));
        }
        if (st == DecodeStatus::Eof) {
            break;
        }
        if (st != DecodeStatus::Ok) {
            out_l.clear();
            out_r.clear();
            close();
            return false;
        }
    }

    info_out = info_;
    info_out.total_frames_out = out_l.size();
    info_out.duration_sec = static_cast<double>(out_l.size()) / static_cast<double>(target_sr_);
    info_out.ram_preloaded = true;
    close();
    return !out_l.empty();
}

} // namespace olms::player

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

// OLMS Core v2.0 — Core 0 WebRTC + Opus + JACK Media Gateway daemon.
// Runs strictly on Core 0 (system.slice, SCHED_OTHER). Never enters olms-audio.slice.
// Streams:
//   - olms-monitor-out (2ch stereo, 48 kHz Opus VBR 64-128 kbps, 20 ms)
//   - olms-talkback-in (1ch mono, decoded to 48 kHz, 5 ms click-free gate ramp)
// Signaling: loopback-only HTTP on 127.0.0.1:${OLMS_MG_INTERNAL_PORT} (default 18081).
// Auth & optional :8443 TLS reverse proxy are enforced by media-gateway-proxy.cjs.

#include "spsc_ring.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <jack/jack.h>
#include <opus/opus.h>
#include <rtc/rtc.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kSampleRate = 48000;
constexpr int kFrameSamples = 960;           // 20 ms @ 48 kHz
constexpr int kMonitorChannels = 2;
constexpr int kMaxOpusPacketBytes = 1500;
constexpr int kGateRampSamples = 240;        // 5 ms @ 48 kHz
constexpr std::size_t kMonitorRingSamples = 16384 * 2; // ~340 ms stereo interleaved
constexpr std::size_t kTalkbackRingSamples = 16384;    // ~340 ms mono

std::atomic<bool> g_running{true};

void handle_signal(int) {
    g_running.store(false, std::memory_order_release);
}

std::string env_str(const char* name, const std::string& fallback) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : fallback;
}

int env_int(const char* name, int fallback, int min_v, int max_v) {
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    char* end = nullptr;
    long parsed = std::strtol(v, &end, 10);
    if (end == v || parsed < min_v || parsed > max_v) return fallback;
    return static_cast<int>(parsed);
}

uint32_t random_ssrc() {
    static thread_local std::mt19937 rng{std::random_device{}()};
    return rng();
}

// Minimal JSON string/bool helpers (internal loopback API only).
std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

bool json_get_string(const std::string& body, const std::string& key, std::string& out) {
    const std::string pat = "\"" + key + "\"";
    auto pos = body.find(pat);
    if (pos == std::string::npos) return false;
    pos = body.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    pos = body.find('"', pos + 1);
    if (pos == std::string::npos) return false;
    ++pos;
    std::string val;
    while (pos < body.size()) {
        char c = body[pos++];
        if (c == '"') {
            out = std::move(val);
            return true;
        }
        if (c == '\\' && pos < body.size()) {
            char e = body[pos++];
            switch (e) {
                case '"': val += '"'; break;
                case '\\': val += '\\'; break;
                case '/': val += '/'; break;
                case 'b': val += '\b'; break;
                case 'f': val += '\f'; break;
                case 'n': val += '\n'; break;
                case 'r': val += '\r'; break;
                case 't': val += '\t'; break;
                case 'u':
                    if (pos + 4 <= body.size()) {
                        unsigned int code = 0;
                        std::istringstream iss(body.substr(pos, 4));
                        iss >> std::hex >> code;
                        pos += 4;
                        if (code < 0x80) val += static_cast<char>(code);
                    }
                    break;
                default: val += e; break;
            }
        } else {
            val += c;
        }
    }
    return false;
}

bool json_get_bool(const std::string& body, const std::string& key, bool& out) {
    const std::string pat = "\"" + key + "\"";
    auto pos = body.find(pat);
    if (pos == std::string::npos) return false;
    pos = body.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < body.size() && std::isspace(static_cast<unsigned char>(body[pos]))) ++pos;
    if (body.compare(pos, 4, "true") == 0) {
        out = true;
        return true;
    }
    if (body.compare(pos, 5, "false") == 0) {
        out = false;
        return true;
    }
    return false;
}

struct AudioMediaSpec {
    std::string mid = "0";
    int opus_pt = 111;
    rtc::Description::Direction offer_dir = rtc::Description::Direction::SendRecv;
};

// Parse audio m-line sections from the browser SDP offer so our answer matches
// mid, direction, and negotiated Opus payload type accurately.
std::vector<AudioMediaSpec> parse_offer_audio_sections(const std::string& sdp) {
    std::vector<AudioMediaSpec> result;
    std::istringstream iss(sdp);
    std::string line;
    bool in_audio = false;
    AudioMediaSpec cur;
    bool found_mid = false;
    bool found_pt = false;

    auto flush = [&]() {
        if (in_audio) {
            if (!found_mid) cur.mid = std::to_string(result.size());
            if (!found_pt) cur.opus_pt = 111;
            result.push_back(cur);
        }
    };

    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("m=", 0) == 0) {
            flush();
            in_audio = (line.rfind("m=audio ", 0) == 0);
            cur = AudioMediaSpec{};
            found_mid = false;
            found_pt = false;
            continue;
        }
        if (!in_audio) continue;
        if (line.rfind("a=mid:", 0) == 0) {
            cur.mid = line.substr(6);
            found_mid = true;
        } else if (line == "a=sendrecv") {
            cur.offer_dir = rtc::Description::Direction::SendRecv;
        } else if (line == "a=sendonly") {
            cur.offer_dir = rtc::Description::Direction::SendOnly;
        } else if (line == "a=recvonly") {
            cur.offer_dir = rtc::Description::Direction::RecvOnly;
        } else if (line == "a=inactive") {
            cur.offer_dir = rtc::Description::Direction::Inactive;
        } else if (line.rfind("a=rtpmap:", 0) == 0 && !found_pt) {
            std::string rest = line.substr(9);
            std::string lower = rest;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (lower.find("opus/48000") != std::string::npos) {
                int pt = std::atoi(rest.c_str());
                if (pt >= 96 && pt <= 127) {
                    cur.opus_pt = pt;
                    found_pt = true;
                }
            }
        }
    }
    flush();
    return result;
}

class MediaGateway {
public:
    MediaGateway(int internal_port, std::string talkback_source, int monitor_bitrate, int talkback_bitrate)
        : internal_port_(internal_port),
          talkback_source_(std::move(talkback_source)),
          monitor_bitrate_(monitor_bitrate),
          talkback_bitrate_(talkback_bitrate),
          monitor_ring_(kMonitorRingSamples),
          talkback_ring_(kTalkbackRingSamples) {}

    ~MediaGateway() { stop(); }

    bool init_opus() {
        int err = 0;
        enc_ = opus_encoder_create(kSampleRate, kMonitorChannels, OPUS_APPLICATION_AUDIO, &err);
        if (err != OPUS_OK || !enc_) {
            std::cerr << "[olms-mg] opus_encoder_create failed: " << opus_strerror(err) << "\n";
            return false;
        }
        opus_encoder_ctl(enc_, OPUS_SET_BITRATE(monitor_bitrate_));
        opus_encoder_ctl(enc_, OPUS_SET_VBR(1));
        opus_encoder_ctl(enc_, OPUS_SET_COMPLEXITY(5));
        opus_encoder_ctl(enc_, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(enc_, OPUS_SET_PACKET_LOSS_PERC(5));
        opus_encoder_ctl(enc_, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));

        dec_ = opus_decoder_create(kSampleRate, 1, &err);
        if (err != OPUS_OK || !dec_) {
            std::cerr << "[olms-mg] opus_decoder_create failed: " << opus_strerror(err) << "\n";
            return false;
        }
        return true;
    }

    void start() {
        patch_thread_ = std::thread([this] { jack_supervisor_loop(); });
        opus_thread_ = std::thread([this] { opus_encode_loop(); });
        run_http_server();
    }

    void stop() {
        g_running.store(false, std::memory_order_release);
        if (server_fd_ >= 0) {
            shutdown(server_fd_, SHUT_RDWR);
            close(server_fd_);
            server_fd_ = -1;
        }
        {
            std::lock_guard<std::mutex> lk(peers_mtx_);
            for (auto& kv : peers_) {
                if (kv.second.pc) kv.second.pc->close();
            }
            peers_.clear();
        }
        if (opus_thread_.joinable()) opus_thread_.join();
        if (patch_thread_.joinable()) patch_thread_.join();
        close_jack();
        if (enc_) { opus_encoder_destroy(enc_); enc_ = nullptr; }
        if (dec_) { opus_decoder_destroy(dec_); dec_ = nullptr; }
    }

private:
    struct PeerEntry {
        std::shared_ptr<rtc::PeerConnection> pc;
        std::shared_ptr<rtc::Track> monitor_track;
        std::shared_ptr<rtc::RtpPacketizationConfig> rtp_cfg;
        bool open = false;
    };

    static int jack_monitor_process(jack_nframes_t nframes, void* arg) {
        auto* self = static_cast<MediaGateway*>(arg);
        const auto* in_l = static_cast<const float*>(jack_port_get_buffer(self->mon_in_l_, nframes));
        const auto* in_r = static_cast<const float*>(jack_port_get_buffer(self->mon_in_r_, nframes));
        if (!in_l || !in_r) return 0;

        // Interleave into a fixed stack chunk to avoid heap allocation in RT callback.
        constexpr jack_nframes_t kChunk = 256;
        float interleaved[kChunk * 2];
        jack_nframes_t done = 0;
        while (done < nframes) {
            jack_nframes_t n = std::min(kChunk, nframes - done);
            for (jack_nframes_t i = 0; i < n; ++i) {
                interleaved[i * 2] = in_l[done + i];
                interleaved[i * 2 + 1] = in_r[done + i];
            }
            // Drop on full ring (never block JACK RT thread).
            self->monitor_ring_.push(interleaved, static_cast<std::size_t>(n) * 2);
            done += n;
        }
        return 0;
    }

    static int jack_talkback_process(jack_nframes_t nframes, void* arg) {
        auto* self = static_cast<MediaGateway*>(arg);
        auto* out = static_cast<float*>(jack_port_get_buffer(self->tb_out_, nframes));
        if (!out) return 0;

        const bool active = self->talkback_active_.load(std::memory_order_relaxed);
        const float target = active ? 1.0f : 0.0f;
        const float step = 1.0f / static_cast<float>(kGateRampSamples);
        float gain = self->tb_gain_;

        // Pop available decoded mono samples; pad silence on underrun.
        std::size_t got = self->talkback_ring_.pop(out, nframes);
        if (got < nframes) {
            std::memset(out + got, 0, (nframes - got) * sizeof(float));
        }

        for (jack_nframes_t i = 0; i < nframes; ++i) {
            if (gain < target) {
                gain = std::min(target, gain + step);
            } else if (gain > target) {
                gain = std::max(target, gain - step);
            }
            out[i] *= gain;
        }
        self->tb_gain_ = gain;
        return 0;
    }

    static void jack_on_shutdown_cb(void* arg) {
        auto* self = static_cast<MediaGateway*>(arg);
        self->jack_connected_.store(false, std::memory_order_release);
    }

    bool open_jack() {
        jack_status_t st = static_cast<jack_status_t>(0);
        const char* srv = std::getenv("JACK_DEFAULT_SERVER");
        jack_options_t opts = static_cast<jack_options_t>(JackNoStartServer | (srv && *srv ? JackServerName : 0));

        mon_client_ = (opts & JackServerName)
            ? jack_client_open("olms-monitor-out", opts, &st, srv)
            : jack_client_open("olms-monitor-out", opts, &st);
        if (!mon_client_) return false;

        mon_in_l_ = jack_port_register(mon_client_, "in_1", JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
        mon_in_r_ = jack_port_register(mon_client_, "in_2", JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
        jack_set_process_callback(mon_client_, &MediaGateway::jack_monitor_process, this);
        ::jack_on_shutdown(mon_client_, &MediaGateway::jack_on_shutdown_cb, this);

        st = static_cast<jack_status_t>(0);
        tb_client_ = (opts & JackServerName)
            ? jack_client_open("olms-talkback-in", opts, &st, srv)
            : jack_client_open("olms-talkback-in", opts, &st);
        if (!tb_client_) {
            jack_client_close(mon_client_);
            mon_client_ = nullptr;
            return false;
        }

        tb_out_ = jack_port_register(tb_client_, "out_1", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        jack_set_process_callback(tb_client_, &MediaGateway::jack_talkback_process, this);
        ::jack_on_shutdown(tb_client_, &MediaGateway::jack_on_shutdown_cb, this);

        if (jack_activate(mon_client_) != 0 || jack_activate(tb_client_) != 0) {
            close_jack();
            return false;
        }

        jack_connected_.store(true, std::memory_order_release);
        std::cout << "[olms-mg] Connected to JACK server '" << (srv ? srv : "default")
                  << "' (sr=" << jack_get_sample_rate(mon_client_) << ")\n" << std::flush;
        return true;
    }

    void close_jack() {
        jack_connected_.store(false, std::memory_order_release);
        if (mon_client_) {
            jack_deactivate(mon_client_);
            jack_client_close(mon_client_);
            mon_client_ = nullptr;
            mon_in_l_ = nullptr;
            mon_in_r_ = nullptr;
        }
        if (tb_client_) {
            jack_deactivate(tb_client_);
            jack_client_close(tb_client_);
            tb_client_ = nullptr;
            tb_out_ = nullptr;
        }
    }

    void ensure_connected(jack_client_t* client, const char* src, const char* dst) {
        jack_port_t* sp = jack_port_by_name(client, src);
        jack_port_t* dp = jack_port_by_name(client, dst);
        if (!sp || !dp) return;
        if (!jack_port_connected_to(sp, dst)) {
            int rc = jack_connect(client, src, dst);
            if (rc == 0) {
                std::cout << "[olms-mg] Patched " << src << " -> " << dst << "\n" << std::flush;
            }
        }
    }

    void ensure_disconnected(jack_client_t* client, const char* src, const char* dst) {
        jack_port_t* sp = jack_port_by_name(client, src);
        if (!sp) return;
        if (jack_port_connected_to(sp, dst)) {
            jack_disconnect(client, src, dst);
            std::cout << "[olms-mg] Unpatched " << src << " -> " << dst << "\n" << std::flush;
        }
    }

    static const char* pick_existing_port(jack_client_t* client, const char* primary, const char* fallback) {
        if (jack_port_by_name(client, primary)) return primary;
        if (jack_port_by_name(client, fallback)) return fallback;
        return nullptr;
    }

    void jack_supervisor_loop() {
        while (g_running.load(std::memory_order_acquire)) {
            if (!jack_connected_.load(std::memory_order_acquire)) {
                close_jack();
                open_jack();
            }
            if (jack_connected_.load(std::memory_order_acquire) && mon_client_ && tb_client_) {
                const char* mon_l = pick_existing_port(mon_client_, "olms-engine:monitor_L", "ardour:Monitor/audio_out 1");
                const char* mon_r = pick_existing_port(mon_client_, "olms-engine:monitor_R", "ardour:Monitor/audio_out 2");
                const char* tb_in = pick_existing_port(tb_client_, "olms-engine:talkback_in", "ardour:TalkBack/audio_in 1");
                if (mon_l) ensure_connected(mon_client_, mon_l, "olms-monitor-out:in_1");
                if (mon_r) ensure_connected(mon_client_, mon_r, "olms-monitor-out:in_2");

                if (tb_in) {
                    if (talkback_source_.rfind("capture:", 0) == 0) {
                        const std::string cap = "system:capture_" + talkback_source_.substr(8);
                        ensure_disconnected(tb_client_, "olms-talkback-in:out_1", tb_in);
                        ensure_connected(tb_client_, cap.c_str(), tb_in);
                    } else {
                        ensure_connected(tb_client_, "olms-talkback-in:out_1", tb_in);
                    }
                }
            }
            for (int i = 0; i < 20 && g_running.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    }

    void opus_encode_loop() {
        std::vector<float> pcm(kFrameSamples * kMonitorChannels, 0.0f);
        std::vector<unsigned char> encoded(kMaxOpusPacketBytes, 0);
        uint32_t ts = random_ssrc();

        while (g_running.load(std::memory_order_acquire)) {
            const std::size_t need = static_cast<std::size_t>(kFrameSamples * kMonitorChannels);
            if (monitor_ring_.readable() < need) {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }
            monitor_ring_.pop(pcm.data(), need);

            // Skip Opus encoding work when no WebRTC peers are open.
            bool any_open = false;
            {
                std::lock_guard<std::mutex> lk(peers_mtx_);
                for (const auto& kv : peers_) {
                    if (kv.second.open && kv.second.monitor_track && kv.second.monitor_track->isOpen()) {
                        any_open = true;
                        break;
                    }
                }
            }
            if (!any_open) {
                ts += kFrameSamples;
                continue;
            }

            int nbytes = opus_encode_float(enc_, pcm.data(), kFrameSamples, encoded.data(), kMaxOpusPacketBytes);
            if (nbytes > 0) {
                rtc::binary frame(nbytes);
                std::memcpy(frame.data(), encoded.data(), static_cast<std::size_t>(nbytes));
                std::lock_guard<std::mutex> lk(peers_mtx_);
                for (auto& kv : peers_) {
                    if (kv.second.open && kv.second.monitor_track && kv.second.monitor_track->isOpen()) {
                        try {
                            kv.second.monitor_track->sendFrame(frame, rtc::FrameInfo(ts));
                        } catch (...) {
                            // Ignore transient send error on closing peer; never impact JACK.
                        }
                    }
                }
            }
            ts += kFrameSamples;
        }
    }

    void handle_incoming_rtp(const rtc::binary& pkt) {
        if (pkt.size() < 12 || rtc::IsRtcp(pkt)) return;
        const auto* hdr = reinterpret_cast<const rtc::RtpHeader*>(pkt.data());
        if (hdr->version() != 2) return;

        std::size_t hdr_size = hdr->getSize();
        if (hdr->extension()) {
            if (pkt.size() < hdr_size + 4) return;
            hdr_size += hdr->getExtensionHeaderSize();
        }
        std::size_t payload_end = pkt.size();
        if (hdr->padding() && payload_end > hdr_size) {
            std::size_t pad = static_cast<std::size_t>(pkt[payload_end - 1]);
            if (pad <= payload_end - hdr_size) payload_end -= pad;
        }
        if (hdr_size >= payload_end) return;

        const auto* opus_data = reinterpret_cast<const unsigned char*>(pkt.data() + hdr_size);
        const int opus_len = static_cast<int>(payload_end - hdr_size);

        // Decode up to 120 ms @ 48 kHz mono (libopus accepts 16/24/48 kHz Opus natively).
        float decoded[5760];
        std::lock_guard<std::mutex> lk(dec_mtx_);
        if (!dec_) return;
        int nsamples = opus_decode_float(dec_, opus_data, opus_len, decoded, 5760, 0);
        if (nsamples > 0 && talkback_active_.load(std::memory_order_relaxed)) {
            talkback_ring_.push(decoded, static_cast<std::size_t>(nsamples));
        }
    }

    std::string handle_offer(const std::string& body) {
        std::string sdp;
        std::string session_id;
        if (!json_get_string(body, "sdp", sdp) || sdp.empty()) {
            return http_response(400, "application/json", "{\"error\":\"missing sdp\"}");
        }
        if (!json_get_string(body, "session_id", session_id) || session_id.empty()) {
            session_id = "default";
        }

        // Enforce strictly local host ICE candidates (zero STUN/TURN, offline-first).
        rtc::Configuration cfg;
        cfg.iceServers.clear();
        cfg.disableAutoNegotiation = true;

        auto pc = std::make_shared<rtc::PeerConnection>(cfg);

        auto done_flag = std::make_shared<std::atomic<bool>>(false);
        auto gather_mtx = std::make_shared<std::mutex>();
        auto answer_sdp = std::make_shared<std::string>();

        pc->onGatheringStateChange([pc, done_flag, gather_mtx, answer_sdp](rtc::PeerConnection::GatheringState st) {
            if (st == rtc::PeerConnection::GatheringState::Complete) {
                if (auto desc = pc->localDescription()) {
                    std::lock_guard<std::mutex> lk(*gather_mtx);
                    *answer_sdp = std::string(*desc);
                }
                done_flag->store(true, std::memory_order_release);
            }
        });

        pc->onStateChange([this, session_id](rtc::PeerConnection::State st) {
            if (st == rtc::PeerConnection::State::Disconnected ||
                st == rtc::PeerConnection::State::Failed ||
                st == rtc::PeerConnection::State::Closed) {
                std::lock_guard<std::mutex> lk(peers_mtx_);
                auto it = peers_.find(session_id);
                if (it != peers_.end()) {
                    it->second.open = false;
                }
                if (st == rtc::PeerConnection::State::Closed) {
                    peers_.erase(session_id);
                }
            }
        });

        const auto audio_specs = parse_offer_audio_sections(sdp);
        const std::string opus_fmtp =
            "minptime=10;maxaveragebitrate=" + std::to_string(monitor_bitrate_) +
            ";stereo=1;sprop-stereo=1;useinbandfec=1";

        std::shared_ptr<rtc::Track> monitor_track;
        std::shared_ptr<rtc::RtpPacketizationConfig> rtp_cfg;

        for (const auto& spec : audio_specs) {
            rtc::Description::Direction answer_dir = rtc::Description::Direction::SendRecv;
            bool will_send = true;
            bool will_recv = true;
            if (spec.offer_dir == rtc::Description::Direction::RecvOnly) {
                answer_dir = rtc::Description::Direction::SendOnly;
                will_recv = false;
            } else if (spec.offer_dir == rtc::Description::Direction::SendOnly) {
                answer_dir = rtc::Description::Direction::RecvOnly;
                will_send = false;
            } else if (spec.offer_dir == rtc::Description::Direction::Inactive) {
                answer_dir = rtc::Description::Direction::Inactive;
                will_send = false;
                will_recv = false;
            }

            rtc::Description::Audio media(spec.mid, answer_dir);
            media.addOpusCodec(spec.opus_pt, opus_fmtp);

            const uint32_t ssrc = random_ssrc();
            if (will_send) {
                media.addSSRC(ssrc, "olms-monitor", "olms-stream", "olms-monitor");
            }
            auto track = pc->addTrack(media);

            if (will_send && !monitor_track) {
                auto pcfg = std::make_shared<rtc::RtpPacketizationConfig>(
                    ssrc, "olms-monitor", static_cast<uint8_t>(spec.opus_pt), kSampleRate);
                auto packetizer = std::make_shared<rtc::OpusRtpPacketizer>(pcfg);
                auto sr = std::make_shared<rtc::RtcpSrReporter>(pcfg);
                packetizer->addToChain(sr);
                track->setMediaHandler(packetizer);
                monitor_track = track;
                rtp_cfg = pcfg;
            }

            if (will_recv) {
                track->onMessage([this](rtc::binary msg) { handle_incoming_rtp(msg); }, nullptr);
            }

            track->onOpen([this, session_id]() {
                std::lock_guard<std::mutex> lk(peers_mtx_);
                auto it = peers_.find(session_id);
                if (it != peers_.end()) it->second.open = true;
            });
            track->onClosed([this, session_id]() {
                std::lock_guard<std::mutex> lk(peers_mtx_);
                auto it = peers_.find(session_id);
                if (it != peers_.end()) it->second.open = false;
            });
        }

        // Also handle any dynamically received track callbacks.
        pc->onTrack([this](std::shared_ptr<rtc::Track> tr) {
            if (tr->description().type() == "audio") {
                tr->onMessage([this](rtc::binary msg) { handle_incoming_rtp(msg); }, nullptr);
            }
        });

        try {
            pc->setRemoteDescription(rtc::Description(sdp, rtc::Description::Type::Offer));
            pc->setLocalDescription(rtc::Description::Type::Answer);
        } catch (const std::exception& e) {
            return http_response(400, "application/json",
                                 std::string("{\"error\":\"") + json_escape(e.what()) + "\"}");
        }

        // Wait up to 3 s for local host ICE gathering to complete.
        for (int i = 0; i < 60 && !done_flag->load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        std::string final_sdp;
        {
            std::lock_guard<std::mutex> lk(*gather_mtx);
            final_sdp = *answer_sdp;
        }
        if (final_sdp.empty()) {
            if (auto desc = pc->localDescription()) final_sdp = std::string(*desc);
        }
        if (final_sdp.empty()) {
            pc->close();
            return http_response(500, "application/json", "{\"error\":\"failed to generate answer\"}");
        }

        {
            std::lock_guard<std::mutex> lk(peers_mtx_);
            auto old = peers_.find(session_id);
            if (old != peers_.end() && old->second.pc) {
                old->second.pc->close();
            }
            PeerEntry pe;
            pe.pc = pc;
            pe.monitor_track = monitor_track;
            pe.rtp_cfg = rtp_cfg;
            pe.open = (monitor_track && monitor_track->isOpen());
            peers_[session_id] = std::move(pe);
        }

        std::ostringstream oss;
        oss << "{\"type\":\"answer\",\"session_id\":\"" << json_escape(session_id)
            << "\",\"sdp\":\"" << json_escape(final_sdp) << "\"}";
        return http_response(200, "application/json", oss.str());
    }

    std::string handle_talkback(const std::string& body) {
        bool active = false;
        if (!json_get_bool(body, "active", active)) {
            return http_response(400, "application/json", "{\"error\":\"missing active bool\"}");
        }
        talkback_active_.store(active, std::memory_order_release);
        if (!active) {
            talkback_ring_.clear();
        }
        std::ostringstream oss;
        oss << "{\"ok\":true,\"talkback_active\":" << (active ? "true" : "false") << "}";
        return http_response(200, "application/json", oss.str());
    }

    std::string handle_hangup(const std::string& body) {
        std::string session_id;
        json_get_string(body, "session_id", session_id);
        std::lock_guard<std::mutex> lk(peers_mtx_);
        if (session_id.empty()) {
            for (auto& kv : peers_) {
                if (kv.second.pc) kv.second.pc->close();
            }
            peers_.clear();
        } else {
            auto it = peers_.find(session_id);
            if (it != peers_.end()) {
                if (it->second.pc) it->second.pc->close();
                peers_.erase(it);
            }
        }
        talkback_active_.store(false, std::memory_order_release);
        talkback_ring_.clear();
        return http_response(200, "application/json", "{\"ok\":true}");
    }

    std::string handle_status() {
        std::size_t peer_count = 0;
        {
            std::lock_guard<std::mutex> lk(peers_mtx_);
            peer_count = peers_.size();
        }
        std::ostringstream oss;
        oss << "{\"jack_connected\":" << (jack_connected_.load(std::memory_order_acquire) ? "true" : "false")
            << ",\"peers\":" << peer_count
            << ",\"talkback_source\":\"" << json_escape(talkback_source_) << "\""
            << ",\"talkback_active\":" << (talkback_active_.load(std::memory_order_acquire) ? "true" : "false")
            << ",\"monitor_bitrate\":" << monitor_bitrate_
            << ",\"talkback_bitrate\":" << talkback_bitrate_
            << "}";
        return http_response(200, "application/json", oss.str());
    }

    static std::string http_response(int code, const std::string& content_type, const std::string& body) {
        const char* status = "OK";
        if (code == 400) status = "Bad Request";
        else if (code == 404) status = "Not Found";
        else if (code == 405) status = "Method Not Allowed";
        else if (code == 500) status = "Internal Server Error";
        std::ostringstream oss;
        oss << "HTTP/1.1 " << code << " " << status << "\r\n"
            << "Content-Type: " << content_type << "\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Connection: close\r\n"
            << "\r\n"
            << body;
        return oss.str();
    }

    void handle_client(int fd) {
        std::string req;
        char buf[4096];
        std::size_t content_len = 0;
        std::size_t header_end = std::string::npos;

        while (req.size() < 262144) {
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<std::size_t>(n));
            if (header_end == std::string::npos) {
                header_end = req.find("\r\n\r\n");
                if (header_end != std::string::npos) {
                    std::string headers = req.substr(0, header_end);
                    std::string lower = headers;
                    std::transform(lower.begin(), lower.end(), lower.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    auto cl_pos = lower.find("content-length:");
                    if (cl_pos != std::string::npos) {
                        content_len = static_cast<std::size_t>(std::strtoul(lower.c_str() + cl_pos + 15, nullptr, 10));
                    }
                }
            }
            if (header_end != std::string::npos && req.size() >= header_end + 4 + content_len) {
                break;
            }
        }

        if (header_end == std::string::npos) {
            close(fd);
            return;
        }

        std::string request_line = req.substr(0, req.find("\r\n"));
        std::istringstream rls(request_line);
        std::string method, path;
        rls >> method >> path;
        auto qpos = path.find('?');
        if (qpos != std::string::npos) path = path.substr(0, qpos);
        std::string body = req.substr(header_end + 4, content_len);

        std::string resp;
        if (method == "GET" && path == "/status") {
            resp = handle_status();
        } else if (method == "POST" && path == "/offer") {
            resp = handle_offer(body);
        } else if (method == "POST" && path == "/talkback") {
            resp = handle_talkback(body);
        } else if (method == "POST" && path == "/hangup") {
            resp = handle_hangup(body);
        } else {
            resp = http_response(404, "application/json", "{\"error\":\"not found\"}");
        }

        send(fd, resp.data(), resp.size(), MSG_NOSIGNAL);
        close(fd);
    }

    void run_http_server() {
        server_fd_ = socket(AF_INET, SOCK_STREAM, 0);
        if (server_fd_ < 0) {
            std::cerr << "[olms-mg] Failed to create signaling socket\n";
            return;
        }
        int opt = 1;
        setsockopt(server_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(internal_port_));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        if (bind(server_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            std::cerr << "[olms-mg] bind 127.0.0.1:" << internal_port_ << " failed\n";
            close(server_fd_);
            server_fd_ = -1;
            return;
        }
        if (listen(server_fd_, 16) != 0) {
            std::cerr << "[olms-mg] listen failed\n";
            close(server_fd_);
            server_fd_ = -1;
            return;
        }

        std::cout << "[olms-mg] Internal loopback signaling listening on 127.0.0.1:"
                  << internal_port_ << " (host ICE only, zero STUN/TURN)\n" << std::flush;

        while (g_running.load(std::memory_order_acquire)) {
            int cfd = accept(server_fd_, nullptr, nullptr);
            if (cfd < 0) {
                if (!g_running.load(std::memory_order_acquire)) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            handle_client(cfd);
        }
    }

    int internal_port_;
    std::string talkback_source_;
    int monitor_bitrate_;
    int talkback_bitrate_;

    olms::SpscRing monitor_ring_;
    olms::SpscRing talkback_ring_;

    std::atomic<bool> jack_connected_{false};
    std::atomic<bool> talkback_active_{false};
    float tb_gain_{0.0f};

    jack_client_t* mon_client_{nullptr};
    jack_client_t* tb_client_{nullptr};
    jack_port_t* mon_in_l_{nullptr};
    jack_port_t* mon_in_r_{nullptr};
    jack_port_t* tb_out_{nullptr};

    OpusEncoder* enc_{nullptr};
    OpusDecoder* dec_{nullptr};
    std::mutex dec_mtx_;

    std::mutex peers_mtx_;
    std::map<std::string, PeerEntry> peers_;

    std::thread patch_thread_;
    std::thread opus_thread_;
    int server_fd_{-1};
};

} // namespace

int main() {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    std::signal(SIGPIPE, SIG_IGN);

    const int internal_port = env_int("OLMS_MG_INTERNAL_PORT", 18081, 1024, 65535);
    const std::string talkback_source = env_str("OLMS_TALKBACK_SOURCE", "webrtc");
    const int monitor_bitrate = env_int("OLMS_MONITOR_BITRATE", 96000, 32000, 256000);
    const int talkback_bitrate = env_int("OLMS_TALKBACK_BITRATE", 24000, 12000, 64000);

    rtc::InitLogger(rtc::LogLevel::Warning);
    MediaGateway gw(internal_port, talkback_source, monitor_bitrate, talkback_bitrate);
    if (!gw.init_opus()) return 1;
    gw.start();
    return 0;
}

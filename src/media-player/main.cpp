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

// OLMS Core 0 Dual-Deck Stereo Media Player Daemon (ADR-012, P2-06).
// - Runs strictly on Core 0 (system.slice, Nice=-10 decoder, LimitRTPRIO=75 JACK callback).
// - Registers JACK client "olms-player-out" with 4 output ports:
//     out_a_L, out_a_R -> olms-engine:media_a_in_L, olms-engine:media_a_in_R
//     out_b_L, out_b_R -> olms-engine:media_b_in_L, olms-engine:media_b_in_R
// - Decodes MP3, WAV, FLAC, OGG, M4A, AIFF, Opus via FFmpeg -> 48 kHz stereo float32
//   with 2-4 s lock-free SPSC RAM cushion and anti-pop micro-fades.

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <pthread.h>
#include <sched.h>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>

#include <jack/jack.h>

#include "control_server.hpp"
#include "deck_engine.hpp"

namespace {

std::atomic<bool> g_shutdown{false};

void sig_handler(int) {
    g_shutdown.store(true, std::memory_order_release);
}

int env_int(const char* name, int fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    char* end = nullptr;
    long n = std::strtol(v, &end, 10);
    return (end != v) ? static_cast<int>(n) : fallback;
}

double env_double(const char* name, double fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    char* end = nullptr;
    double d = std::strtod(v, &end);
    return (end != v) ? d : fallback;
}

class OlmsPlayerApp {
public:
    OlmsPlayerApp()
        : internal_port_(static_cast<uint16_t>(env_int("OLMS_PLAYER_INTERNAL_PORT", 18082))),
          cushion_sec_(env_double("OLMS_PLAYER_CUSHION_SEC", 3.0)),
          fadeout_ms_(static_cast<uint32_t>(env_int("OLMS_PLAYER_FADEOUT_MS", 3000))),
          crossfade_ms_(static_cast<uint32_t>(env_int("OLMS_PLAYER_CROSSFADE_MS", 0))),
          max_ram_mb_(static_cast<std::size_t>(env_int("OLMS_PLAYER_MAX_RAM_PRELOAD_MB", 128))),
          decoder_nice_(env_int("OLMS_PLAYER_DECODER_NICE", -10)) {}

    ~OlmsPlayerApp() {
        stop();
    }

    int run() {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(0, &cpuset);
        pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset);
        setpriority(PRIO_PROCESS, 0, decoder_nice_);

        uint32_t sr = 48000;
        if (open_jack()) {
            sr = jack_get_sample_rate(client_);
            sample_rate_ = sr;
            patch_ports();
        } else {
            std::cerr << "[olms-player] JACK not ready yet; starting control server & retry loop.\n" << std::flush;
        }

        olms::player::DeckConfig cfg_a;
        cfg_a.id = "a";
        cfg_a.sample_rate = sr;
        cfg_a.cushion_sec = cushion_sec_;
        cfg_a.fadeout_ms = fadeout_ms_;
        cfg_a.crossfade_ms = crossfade_ms_;
        cfg_a.max_emergency_ram_mb = max_ram_mb_;
        cfg_a.decoder_nice = decoder_nice_;
        cfg_a.pin_core = 0;

        olms::player::DeckConfig cfg_b = cfg_a;
        cfg_b.id = "b";

        deck_a_ = std::make_unique<olms::player::DeckEngine>(cfg_a);
        deck_b_ = std::make_unique<olms::player::DeckEngine>(cfg_b);
        deck_a_->start();
        deck_b_->start();

        ctrl_ = std::make_unique<olms::player::ControlServer>(
            internal_port_, *deck_a_, *deck_b_, jack_connected_, engine_patched_, sample_rate_);
        if (!ctrl_->start()) {
            std::cerr << "[olms-player] Failed to bind loopback control server 127.0.0.1:"
                      << internal_port_ << "\n" << std::flush;
            return 1;
        }
        std::cout << "[olms-player] Ready on Core 0 (internal 127.0.0.1:" << internal_port_
                  << ", cushion=" << cushion_sec_ << "s, sr=" << sample_rate_ << " Hz)\n" << std::flush;

        while (!g_shutdown.load(std::memory_order_acquire)) {
            if (!jack_connected_.load(std::memory_order_acquire)) {
                close_jack();
                if (open_jack()) {
                    patch_ports();
                }
            } else {
                patch_ports();
            }
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }

        stop();
        return 0;
    }

private:
    static int jack_process_cb(jack_nframes_t nframes, void* arg) noexcept {
        auto* self = static_cast<OlmsPlayerApp*>(arg);
        auto* a_l = static_cast<float*>(jack_port_get_buffer(self->out_a_l_, nframes));
        auto* a_r = static_cast<float*>(jack_port_get_buffer(self->out_a_r_, nframes));
        auto* b_l = static_cast<float*>(jack_port_get_buffer(self->out_b_l_, nframes));
        auto* b_r = static_cast<float*>(jack_port_get_buffer(self->out_b_r_, nframes));
        if (self->deck_a_) {
            self->deck_a_->process_rt(a_l, a_r, nframes);
        } else {
            std::memset(a_l, 0, nframes * sizeof(float));
            std::memset(a_r, 0, nframes * sizeof(float));
        }
        if (self->deck_b_) {
            self->deck_b_->process_rt(b_l, b_r, nframes);
        } else {
            std::memset(b_l, 0, nframes * sizeof(float));
            std::memset(b_r, 0, nframes * sizeof(float));
        }
        return 0;
    }

    static void jack_shutdown_cb(void* arg) {
        auto* self = static_cast<OlmsPlayerApp*>(arg);
        self->jack_connected_.store(false, std::memory_order_release);
        self->engine_patched_.store(false, std::memory_order_release);
    }

    bool open_jack() {
        jack_status_t st = static_cast<jack_status_t>(0);
        const char* srv = std::getenv("JACK_DEFAULT_SERVER");
        jack_options_t opts = static_cast<jack_options_t>(
            JackNoStartServer | (srv && *srv ? JackServerName : 0));

        client_ = (opts & JackServerName)
            ? jack_client_open("olms-player-out", opts, &st, srv)
            : jack_client_open("olms-player-out", opts, &st);
        if (!client_) return false;

        out_a_l_ = jack_port_register(client_, "out_a_L", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        out_a_r_ = jack_port_register(client_, "out_a_R", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        out_b_l_ = jack_port_register(client_, "out_b_L", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        out_b_r_ = jack_port_register(client_, "out_b_R", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        if (!out_a_l_ || !out_a_r_ || !out_b_l_ || !out_b_r_) {
            close_jack();
            return false;
        }

        jack_set_process_callback(client_, &OlmsPlayerApp::jack_process_cb, this);
        ::jack_on_shutdown(client_, &OlmsPlayerApp::jack_shutdown_cb, this);

        if (jack_activate(client_) != 0) {
            close_jack();
            return false;
        }
        jack_connected_.store(true, std::memory_order_release);
        std::cout << "[olms-player] Connected JACK client olms-player-out to server '"
                  << (srv ? srv : "default") << "' (sr=" << jack_get_sample_rate(client_) << ")\n"
                  << std::flush;
        return true;
    }

    void close_jack() {
        jack_connected_.store(false, std::memory_order_release);
        engine_patched_.store(false, std::memory_order_release);
        if (client_) {
            jack_deactivate(client_);
            jack_client_close(client_);
            client_ = nullptr;
            out_a_l_ = out_a_r_ = out_b_l_ = out_b_r_ = nullptr;
        }
    }

    bool ensure_connected(const char* src, const char* dst) {
        if (!client_) return false;
        jack_port_t* sp = jack_port_by_name(client_, src);
        jack_port_t* dp = jack_port_by_name(client_, dst);
        if (!sp || !dp) return false;
        if (jack_port_connected_to(sp, dst)) return true;
        int rc = jack_connect(client_, src, dst);
        if (rc == 0) {
            std::cout << "[olms-player] Patched " << src << " -> " << dst << "\n" << std::flush;
            return true;
        }
        return false;
    }

    void patch_ports() {
        if (!client_) return;
        const bool ok_al = ensure_connected("olms-player-out:out_a_L", "olms-engine:media_a_in_L");
        const bool ok_ar = ensure_connected("olms-player-out:out_a_R", "olms-engine:media_a_in_R");
        const bool ok_bl = ensure_connected("olms-player-out:out_b_L", "olms-engine:media_b_in_L");
        const bool ok_br = ensure_connected("olms-player-out:out_b_R", "olms-engine:media_b_in_R");
        engine_patched_.store(ok_al && ok_ar && ok_bl && ok_br, std::memory_order_release);
    }

    void stop() {
        if (ctrl_) {
            ctrl_->stop();
            ctrl_.reset();
        }
        close_jack();
        if (deck_a_) {
            deck_a_->stop_thread();
            deck_a_.reset();
        }
        if (deck_b_) {
            deck_b_->stop_thread();
            deck_b_.reset();
        }
    }

    uint16_t internal_port_;
    double cushion_sec_;
    uint32_t fadeout_ms_;
    uint32_t crossfade_ms_;
    std::size_t max_ram_mb_;
    int decoder_nice_;
    uint32_t sample_rate_{48000};

    jack_client_t* client_{nullptr};
    jack_port_t* out_a_l_{nullptr};
    jack_port_t* out_a_r_{nullptr};
    jack_port_t* out_b_l_{nullptr};
    jack_port_t* out_b_r_{nullptr};

    std::atomic<bool> jack_connected_{false};
    std::atomic<bool> engine_patched_{false};
    std::unique_ptr<olms::player::DeckEngine> deck_a_;
    std::unique_ptr<olms::player::DeckEngine> deck_b_;
    std::unique_ptr<olms::player::ControlServer> ctrl_;
};

} // namespace

int main() {
    std::signal(SIGTERM, sig_handler);
    std::signal(SIGINT, sig_handler);
    OlmsPlayerApp app;
    return app.run();
}

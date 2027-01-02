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

#ifndef OLMS_ENGINE_OSC_ADAPTER_HPP
#define OLMS_ENGINE_OSC_ADAPTER_HPP

#include <array>
#include <atomic>
#include <cstdint>
#include <string>

#include <lo/lo.h>

namespace olms::graph {
class MixerEngine;
}

namespace olms::control {

class InsertManager;

// Built-in lightweight liblo OSC adapter (Core 0, non-RT) providing Ardour 9
// surface compatibility for Open Stage Control, olms-auth, olms-controllers,
// and mode-state.sh without requiring a rewrite.
class OscAdapter {
public:
    static constexpr size_t kMaxClients = 8;
    static constexpr uint32_t kTotalStrips = 114; // 48ch+16aux+16grp+8fx+8mtx+6sys+12vca

    OscAdapter(graph::MixerEngine& engine, InsertManager& inserts) noexcept;
    ~OscAdapter();

    OscAdapter(const OscAdapter&) = delete;
    OscAdapter& operator=(const OscAdapter&) = delete;

    bool start(uint16_t udp_port) noexcept;
    void stop() noexcept;

    bool is_running() const noexcept { return server_ != nullptr; }
    int socket_fd() const noexcept;
    uint16_t port() const noexcept { return port_; }
    uint32_t msgs_handled() const noexcept {
        return msgs_handled_.load(std::memory_order_relaxed);
    }

    // Driven by ControlHubServer Core 0 poll() loop (single-threaded scene staging).
    void poll_recv() noexcept;
    void push_meters() noexcept;

    static float fader_to_gain(float pos) noexcept;
    static float gain_to_fader(float gain) noexcept;

private:
    struct Client {
        bool active{false};
        std::string host{};
        std::string port{};
        int feedback{0};
        lo_address addr{nullptr};
    };

    static int osc_generic_cb(const char* path,
                              const char* types,
                              lo_arg** argv,
                              int argc,
                              lo_message msg,
                              void* user_data) noexcept;

    void handle_message(const char* path,
                        const char* types,
                        lo_arg** argv,
                        int argc,
                        lo_message msg) noexcept;

    void register_client(lo_message msg, int reply_port, int feedback) noexcept;
    void send_surface_dump(Client& c) noexcept;
    void send_strip_info(Client& c, uint32_t ssid) noexcept;
    void reply_all_or_sender(lo_message msg, const char* path, const char* types, ...) noexcept;
    static std::string ssid_name(uint32_t ssid) noexcept;

    graph::MixerEngine& engine_;
    InsertManager& inserts_;
    lo_server server_{nullptr};
    uint16_t port_{0};
    std::array<Client, kMaxClients> clients_{};
    std::atomic<uint32_t> msgs_handled_{0};
};

} // namespace olms::control

#endif // OLMS_ENGINE_OSC_ADAPTER_HPP

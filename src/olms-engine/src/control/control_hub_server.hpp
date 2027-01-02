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

#ifndef OLMS_ENGINE_CONTROL_HUB_SERVER_HPP
#define OLMS_ENGINE_CONTROL_HUB_SERVER_HPP

#include <atomic>
#include <cstdint>
#include <pthread.h>
#include <string>
#include <vector>

#include "control/control_protocol.hpp"
#include "control/osc_adapter.hpp"

namespace olms::graph {
class MixerEngine;
}

namespace olms::control {

class InsertManager;

struct ControlServerConfig {
    uint16_t osc_port{0};          // 0 = disabled
    std::string unix_sock_path{};  // empty = disabled
    uint32_t meter_hz{20};         // throttled OSC meter push rate
    int core_id{0};                // Core 0 isolation
};

// Single Core 0 event-loop server driving BOTH:
//   - Built-in liblo OSC adapter (Ardour 9 compatibility)
//   - Versioned binary AF_UNIX control socket (Phase B olms-control-hub)
// Single-threaded mutation of MixerEngine::stage_scene() eliminates lock contention.
class ControlHubServer {
public:
    static constexpr size_t kMaxUnixClients = 32;

    ControlHubServer(graph::MixerEngine& engine, InsertManager& inserts) noexcept;
    ~ControlHubServer();

    ControlHubServer(const ControlHubServer&) = delete;
    ControlHubServer& operator=(const ControlHubServer&) = delete;

    bool start(const ControlServerConfig& cfg) noexcept;
    void stop() noexcept;

    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    uint16_t osc_port() const noexcept { return osc_.port(); }
    uint32_t osc_msgs_handled() const noexcept { return osc_.msgs_handled(); }
    uint32_t ctrl_msgs_handled() const noexcept {
        return ctrl_msgs_handled_.load(std::memory_order_relaxed);
    }

private:
    struct UnixClient {
        int fd{-1};
        std::vector<uint8_t> rx{};
    };

    static void* thread_entry(void* arg) noexcept;
    void event_loop() noexcept;

    bool open_unix_socket(const std::string& path) noexcept;
    void close_unix_socket() noexcept;
    void accept_unix_clients() noexcept;
    void handle_unix_client(UnixClient& c) noexcept;
    void dispatch_frame(int fd, const CtrlHeader& hdr, const uint8_t* payload) noexcept;
    void send_reply(int fd, CtrlOpcode op, uint32_t seq, const void* payload, uint32_t len) noexcept;
    bool apply_param(uint32_t param_id, float value) noexcept;

    graph::MixerEngine& engine_;
    InsertManager& inserts_;
    OscAdapter osc_;
    ControlServerConfig cfg_{};

    int listen_fd_{-1};
    std::vector<UnixClient> clients_{};
    pthread_t thread_{};
    bool thread_started_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_req_{false};
    std::atomic<uint32_t> ctrl_msgs_handled_{0};
};

} // namespace olms::control

#endif // OLMS_ENGINE_CONTROL_HUB_SERVER_HPP

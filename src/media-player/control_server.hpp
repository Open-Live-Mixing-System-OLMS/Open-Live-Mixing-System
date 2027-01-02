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

#ifndef OLMS_MEDIA_PLAYER_CONTROL_SERVER_HPP
#define OLMS_MEDIA_PLAYER_CONTROL_SERVER_HPP

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

#include "deck_engine.hpp"

namespace olms::player {

// Lightweight loopback-only HTTP/1.1 JSON control server (127.0.0.1:18082).
// Consumed exclusively by lib/olms/player-bridge.cjs (master-only external gate).
// Endpoints:
//   GET  /internal/status
//   POST /internal/cmd
class ControlServer {
public:
    ControlServer(uint16_t port,
                  DeckEngine& deck_a,
                  DeckEngine& deck_b,
                  std::atomic<bool>& jack_connected,
                  std::atomic<bool>& engine_patched,
                  uint32_t sample_rate);
    ~ControlServer();

    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;

    bool start();
    void stop();

private:
    void serve_loop();
    void handle_client(int client_fd);
    std::string build_status_json() const;
    std::string handle_cmd_json(const std::string& body, int& http_status);

    uint16_t port_;
    DeckEngine& deck_a_;
    DeckEngine& deck_b_;
    std::atomic<bool>& jack_connected_;
    std::atomic<bool>& engine_patched_;
    uint32_t sample_rate_;

    int listen_fd_{-1};
    std::atomic<bool> stop_req_{false};
    std::thread server_thread_;
};

} // namespace olms::player

#endif // OLMS_MEDIA_PLAYER_CONTROL_SERVER_HPP

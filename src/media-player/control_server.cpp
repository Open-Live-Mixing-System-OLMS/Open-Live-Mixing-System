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

#include "control_server.hpp"

#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace olms::player {

namespace {

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

const char* state_name(DeckState st) noexcept {
    switch (st) {
        case DeckState::Empty:   return "empty";
        case DeckState::Stopped: return "stopped";
        case DeckState::Cued:    return "cued";
        case DeckState::Playing: return "playing";
        case DeckState::Paused:  return "paused";
        case DeckState::Fading:  return "fading";
        case DeckState::Fault:   return "fault";
    }
    return "unknown";
}

const char* mode_name(PlayMode m) noexcept {
    return (m == PlayMode::Continuous) ? "continuous" : "single_cue";
}

std::size_t find_key(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    std::size_t pos = 0;
    while ((pos = json.find(needle, pos)) != std::string::npos) {
        std::size_t p = pos + needle.size();
        while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
        if (p < json.size() && json[p] == ':') {
            ++p;
            while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
            return p;
        }
        pos += needle.size();
    }
    return std::string::npos;
}

bool parse_json_string_at(const std::string& json, std::size_t& p, std::string& out) {
    if (p >= json.size() || json[p] != '"') return false;
    ++p;
    out.clear();
    while (p < json.size()) {
        char c = json[p++];
        if (c == '"') return true;
        if (c == '\\' && p < json.size()) {
            char e = json[p++];
            switch (e) {
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/');  break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                default:   out.push_back(e);    break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

bool json_get_string(const std::string& json, const std::string& key, std::string& out) {
    std::size_t p = find_key(json, key);
    if (p == std::string::npos) return false;
    return parse_json_string_at(json, p, out);
}

bool json_get_bool(const std::string& json, const std::string& key, bool& out) {
    std::size_t p = find_key(json, key);
    if (p == std::string::npos) return false;
    if (json.compare(p, 4, "true") == 0) { out = true; return true; }
    if (json.compare(p, 5, "false") == 0) { out = false; return true; }
    return false;
}

bool json_get_number(const std::string& json, const std::string& key, double& out) {
    std::size_t p = find_key(json, key);
    if (p == std::string::npos) return false;
    char* end = nullptr;
    const char* start = json.c_str() + p;
    double val = std::strtod(start, &end);
    if (end == start || !std::isfinite(val)) return false;
    out = val;
    return true;
}

bool json_get_string_array(const std::string& json, const std::string& key, std::vector<std::string>& out) {
    std::size_t p = find_key(json, key);
    if (p == std::string::npos || p >= json.size() || json[p] != '[') return false;
    ++p;
    out.clear();
    while (p < json.size()) {
        while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
        if (p < json.size() && json[p] == ']') return true;
        std::string item;
        if (!parse_json_string_at(json, p, item)) return false;
        out.push_back(std::move(item));
        while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
        if (p < json.size() && json[p] == ',') { ++p; continue; }
        if (p < json.size() && json[p] == ']') return true;
        return false;
    }
    return false;
}

void send_http(int fd, int status, const std::string& body) {
    const char* reason = (status == 200) ? "OK" :
                         (status == 400) ? "Bad Request" :
                         (status == 404) ? "Not Found" : "Internal Server Error";
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << status << " " << reason << "\r\n"
        << "Content-Type: application/json; charset=utf-8\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "Connection: close\r\n\r\n";
    const std::string h = hdr.str();
    send(fd, h.data(), h.size(), MSG_NOSIGNAL);
    send(fd, body.data(), body.size(), MSG_NOSIGNAL);
}

std::string format_deck_json(const DeckStatus& s) {
    std::ostringstream os;
    os << "{"
       << "\"id\":\"" << json_escape(s.id) << "\","
       << "\"state\":\"" << state_name(s.state) << "\","
       << "\"mode\":\"" << mode_name(s.mode) << "\","
       << "\"loop\":" << (s.loop ? "true" : "false") << ","
       << "\"ram_preloaded\":" << (s.ram_preloaded ? "true" : "false") << ","
       << "\"crossfade_ms\":" << s.crossfade_ms << ","
       << "\"fadeout_ms\":" << s.fadeout_ms << ","
       << "\"pos_frame\":" << s.pos_frame << ","
       << "\"total_frames\":" << s.total_frames << ","
       << "\"pos_sec\":" << s.pos_sec << ","
       << "\"duration_sec\":" << s.duration_sec << ","
       << "\"cushion_ms\":" << s.cushion_ms << ","
       << "\"underruns\":" << s.underruns << ","
       << "\"peak_l\":" << s.peak_l << ","
       << "\"peak_r\":" << s.peak_r << ","
       << "\"playlist_index\":" << s.playlist_index << ","
       << "\"playlist_count\":" << s.playlist.size() << ","
       << "\"current_path\":\"" << json_escape(s.current_path) << "\","
       << "\"codec_name\":\"" << json_escape(s.codec_name) << "\","
       << "\"source_sample_rate\":" << s.source_sample_rate << ","
       << "\"source_channels\":" << s.source_channels << ","
       << "\"fault_active\":" << (s.fault_active ? "true" : "false") << ","
       << "\"fault_message\":\"" << json_escape(s.fault_message) << "\","
       << "\"playlist\":[";
    for (std::size_t i = 0; i < s.playlist.size(); ++i) {
        if (i > 0) os << ",";
        os << "\"" << json_escape(s.playlist[i]) << "\"";
    }
    os << "]}";
    return os.str();
}

} // namespace

ControlServer::ControlServer(uint16_t port,
                             DeckEngine& deck_a,
                             DeckEngine& deck_b,
                             std::atomic<bool>& jack_connected,
                             std::atomic<bool>& engine_patched,
                             uint32_t sample_rate)
    : port_(port),
      deck_a_(deck_a),
      deck_b_(deck_b),
      jack_connected_(jack_connected),
      engine_patched_(engine_patched),
      sample_rate_(sample_rate) {}

ControlServer::~ControlServer() {
    stop();
}

bool ControlServer::start() {
    listen_fd_ = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) return false;

    int reuse = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    if (listen(listen_fd_, 16) != 0) {
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    stop_req_.store(false, std::memory_order_release);
    server_thread_ = std::thread(&ControlServer::serve_loop, this);
    return true;
}

void ControlServer::stop() {
    stop_req_.store(true, std::memory_order_release);
    if (listen_fd_ >= 0) {
        shutdown(listen_fd_, SHUT_RDWR);
        close(listen_fd_);
        listen_fd_ = -1;
    }
    if (server_thread_.joinable()) {
        server_thread_.join();
    }
}

void ControlServer::serve_loop() {
    pthread_setname_np(pthread_self(), "olms-player-ctl");
    while (!stop_req_.load(std::memory_order_acquire)) {
        pollfd pfd{};
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        int rc = poll(&pfd, 1, 200);
        if (rc <= 0) continue;
        if (!(pfd.revents & POLLIN)) continue;

        int cfd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) continue;
        handle_client(cfd);
        close(cfd);
    }
}

void ControlServer::handle_client(int client_fd) {
    timeval tv{};
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string req;
    req.reserve(4096);
    char buf[4096];
    std::size_t header_end = std::string::npos;
    std::size_t content_len = 0;

    while (req.size() < 256 * 1024) {
        const ssize_t n = recv(client_fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<std::size_t>(n));
        if (header_end == std::string::npos) {
            header_end = req.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                std::size_t cl_pos = req.find("Content-Length:");
                if (cl_pos == std::string::npos) cl_pos = req.find("content-length:");
                if (cl_pos != std::string::npos && cl_pos < header_end) {
                    content_len = static_cast<std::size_t>(
                        std::strtoul(req.c_str() + cl_pos + 15, nullptr, 10));
                }
            }
        }
        if (header_end != std::string::npos && req.size() >= header_end + 4 + content_len) {
            break;
        }
    }

    if (header_end == std::string::npos) {
        send_http(client_fd, 400, "{\"ok\":false,\"error\":\"malformed request\"}");
        return;
    }

    const std::size_t line_end = req.find("\r\n");
    const std::string req_line = req.substr(0, line_end);
    const std::string body = req.substr(header_end + 4, content_len);

    if (req_line.rfind("GET /internal/status", 0) == 0) {
        send_http(client_fd, 200, build_status_json());
        return;
    }
    if (req_line.rfind("POST /internal/cmd", 0) == 0) {
        int status = 200;
        const std::string resp = handle_cmd_json(body, status);
        send_http(client_fd, status, resp);
        return;
    }
    send_http(client_fd, 404, "{\"ok\":false,\"error\":\"not found\"}");
}

std::string ControlServer::build_status_json() const {
    const DeckStatus sa = deck_a_.snapshot();
    const DeckStatus sb = deck_b_.snapshot();
    std::ostringstream os;
    os << "{"
       << "\"ok\":true,"
       << "\"jack_connected\":" << (jack_connected_.load(std::memory_order_acquire) ? "true" : "false") << ","
       << "\"engine_patched\":" << (engine_patched_.load(std::memory_order_acquire) ? "true" : "false") << ","
       << "\"sample_rate\":" << sample_rate_ << ","
       << "\"formats\":[\"mp3\",\"wav\",\"flac\",\"ogg\",\"m4a\",\"aiff\",\"aif\",\"aifc\",\"opus\"],"
       << "\"decks\":{"
       << "\"a\":" << format_deck_json(sa) << ","
       << "\"b\":" << format_deck_json(sb)
       << "}}";
    return os.str();
}

std::string ControlServer::handle_cmd_json(const std::string& body, int& http_status) {
    std::string deck_id;
    std::string action;
    if (!json_get_string(body, "deck", deck_id) || !json_get_string(body, "action", action)) {
        http_status = 400;
        return "{\"ok\":false,\"error\":\"deck and action required\"}";
    }
    DeckEngine* deck = (deck_id == "a" || deck_id == "A") ? &deck_a_
                     : (deck_id == "b" || deck_id == "B") ? &deck_b_
                     : nullptr;
    if (!deck) {
        http_status = 400;
        return "{\"ok\":false,\"error\":\"invalid deck (expected a or b)\"}";
    }

    std::string err;
    bool ok = true;
    if (action == "load") {
        std::string path;
        bool autoplay = false;
        json_get_bool(body, "autoplay", autoplay);
        if (!json_get_string(body, "path", path) || path.empty()) {
            http_status = 400;
            return "{\"ok\":false,\"error\":\"path required\"}";
        }
        ok = deck->load_track(path, autoplay, err);
    } else if (action == "emergency_preload") {
        std::string path;
        bool autoplay = false;
        json_get_bool(body, "autoplay", autoplay);
        if (!json_get_string(body, "path", path) || path.empty()) {
            http_status = 400;
            return "{\"ok\":false,\"error\":\"path required\"}";
        }
        ok = deck->load_emergency_ram(path, autoplay, err);
    } else if (action == "playlist") {
        std::vector<std::string> tracks;
        double start_idx = 0;
        bool autoplay = false;
        json_get_number(body, "start_index", start_idx);
        json_get_bool(body, "autoplay", autoplay);
        if (!json_get_string_array(body, "tracks", tracks)) {
            http_status = 400;
            return "{\"ok\":false,\"error\":\"tracks array required\"}";
        }
        ok = deck->set_playlist(tracks, static_cast<int32_t>(start_idx), autoplay, err);
    } else if (action == "play") {
        deck->cmd_play();
    } else if (action == "pause") {
        deck->cmd_pause();
    } else if (action == "stop") {
        deck->cmd_stop();
    } else if (action == "cue") {
        deck->cmd_cue();
    } else if (action == "fadeout") {
        double ms = 0;
        json_get_number(body, "ms", ms);
        deck->cmd_fadeout(ms > 0 ? static_cast<uint32_t>(ms) : 0);
    } else if (action == "seek") {
        double sec = 0;
        if (!json_get_number(body, "sec", sec)) {
            http_status = 400;
            return "{\"ok\":false,\"error\":\"sec required\"}";
        }
        ok = deck->cmd_seek(sec, err);
    } else if (action == "next") {
        bool autoplay = true;
        json_get_bool(body, "autoplay", autoplay);
        ok = deck->cmd_next(autoplay, err);
    } else if (action == "prev") {
        bool autoplay = true;
        json_get_bool(body, "autoplay", autoplay);
        ok = deck->cmd_prev(autoplay, err);
    } else if (action == "mode") {
        std::string mode;
        if (json_get_string(body, "mode", mode)) {
            deck->set_mode(mode == "continuous" ? PlayMode::Continuous : PlayMode::SingleCue);
        }
        bool loop = false;
        if (json_get_bool(body, "loop", loop)) {
            deck->set_loop(loop);
        }
        double xf = 0;
        if (json_get_number(body, "crossfade_ms", xf)) {
            deck->set_crossfade_ms(xf >= 0 ? static_cast<uint32_t>(xf) : 0);
        }
        double fo = 0;
        if (json_get_number(body, "fadeout_ms", fo)) {
            deck->set_fadeout_ms(static_cast<uint32_t>(fo));
        }
        double gain = 1.0;
        if (json_get_number(body, "gain", gain)) {
            deck->set_gain(static_cast<float>(gain));
        }
    } else if (action == "clear_fault") {
        deck->clear_fault();
    } else {
        http_status = 400;
        return "{\"ok\":false,\"error\":\"unknown action\"}";
    }

    if (!ok) {
        http_status = 400;
        return "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}";
    }
    http_status = 200;
    return build_status_json();
}

} // namespace olms::player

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

#include "control/control_hub_server.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "control/insert_manager.hpp"
#include "graph/mixer_engine.hpp"
#include "rt/rt_utils.hpp"

namespace olms::control {

ControlHubServer::ControlHubServer(graph::MixerEngine& engine, InsertManager& inserts) noexcept
    : engine_(engine), inserts_(inserts), osc_(engine, inserts) {}

ControlHubServer::~ControlHubServer() {
    stop();
}

bool ControlHubServer::open_unix_socket(const std::string& path) noexcept {
    close_unix_socket();
    if (path.empty()) return true;
    if (path.size() >= sizeof(sockaddr_un::sun_path)) {
        std::fprintf(stderr, "ControlHubServer: socket path too long: %s\n", path.c_str());
        return false;
    }

    unlink(path.c_str());
    listen_fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
        std::fprintf(stderr, "ControlHubServer: socket() failed: %s\n", std::strerror(errno));
        return false;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::fprintf(stderr, "ControlHubServer: bind(%s) failed: %s\n", path.c_str(), std::strerror(errno));
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    ::chmod(path.c_str(), 0660);
    if (listen(listen_fd_, 16) != 0) {
        std::fprintf(stderr, "ControlHubServer: listen(%s) failed: %s\n", path.c_str(), std::strerror(errno));
        close(listen_fd_);
        listen_fd_ = -1;
        unlink(path.c_str());
        return false;
    }
    return true;
}

void ControlHubServer::close_unix_socket() noexcept {
    for (auto& c : clients_) {
        if (c.fd >= 0) close(c.fd);
    }
    clients_.clear();
    if (listen_fd_ >= 0) {
        close(listen_fd_);
        listen_fd_ = -1;
    }
    if (!cfg_.unix_sock_path.empty()) {
        unlink(cfg_.unix_sock_path.c_str());
    }
}

bool ControlHubServer::start(const ControlServerConfig& cfg) noexcept {
    stop();
    cfg_ = cfg;

    if (cfg_.osc_port > 0) {
        if (!osc_.start(cfg_.osc_port)) return false;
    }
    if (!cfg_.unix_sock_path.empty()) {
        if (!open_unix_socket(cfg_.unix_sock_path)) {
            osc_.stop();
            return false;
        }
    }

    if (!osc_.is_running() && listen_fd_ < 0) {
        return true; // nothing enabled
    }

    stop_req_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    if (pthread_create(&thread_, nullptr, &ControlHubServer::thread_entry, this) != 0) {
        stop();
        return false;
    }
    thread_started_ = true;
    return true;
}

void ControlHubServer::stop() noexcept {
    stop_req_.store(true, std::memory_order_release);
    if (thread_started_) {
        pthread_join(thread_, nullptr);
        thread_started_ = false;
    }
    running_.store(false, std::memory_order_release);
    osc_.stop();
    close_unix_socket();
}

void* ControlHubServer::thread_entry(void* arg) noexcept {
    static_cast<ControlHubServer*>(arg)->event_loop();
    return nullptr;
}

void ControlHubServer::event_loop() noexcept {
    rt::pin_thread_to_core(cfg_.core_id);

    const uint64_t meter_period_ns =
        (cfg_.meter_hz > 0) ? (1000000000ULL / static_cast<uint64_t>(cfg_.meter_hz)) : 50000000ULL;
    uint64_t next_meter_ns = rt::monotonic_ns() + meter_period_ns;

    std::vector<struct pollfd> pfds;
    while (!stop_req_.load(std::memory_order_acquire)) {
        pfds.clear();
        const int osc_fd = osc_.socket_fd();
        if (osc_fd >= 0) pfds.push_back({osc_fd, POLLIN, 0});
        if (listen_fd_ >= 0) pfds.push_back({listen_fd_, POLLIN, 0});
        const size_t client_base = pfds.size();
        for (const auto& c : clients_) {
            pfds.push_back({c.fd, POLLIN, 0});
        }

        const int pr = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 15);
        if (pr > 0) {
            size_t idx = 0;
            if (osc_fd >= 0) {
                if (pfds[idx].revents & POLLIN) osc_.poll_recv();
                ++idx;
            }
            if (listen_fd_ >= 0) {
                if (pfds[idx].revents & POLLIN) accept_unix_clients();
                ++idx;
            }
            for (size_t ci = 0; ci < clients_.size() && (client_base + ci) < pfds.size(); ++ci) {
                if (pfds[client_base + ci].revents & (POLLIN | POLLHUP | POLLERR)) {
                    handle_unix_client(clients_[ci]);
                }
            }
            // Reap disconnected clients.
            clients_.erase(std::remove_if(clients_.begin(), clients_.end(),
                                          [](const UnixClient& c) { return c.fd < 0; }),
                           clients_.end());
        }

        const uint64_t now = rt::monotonic_ns();
        if (osc_.is_running() && now >= next_meter_ns) {
            osc_.push_meters();
            next_meter_ns = now + meter_period_ns;
        }
    }
}

void ControlHubServer::accept_unix_clients() noexcept {
    while (clients_.size() < kMaxUnixClients) {
        const int cfd = accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) break;
        UnixClient uc{};
        uc.fd = cfd;
        uc.rx.reserve(4096);
        clients_.push_back(std::move(uc));
    }
}

void ControlHubServer::handle_unix_client(UnixClient& c) noexcept {
    uint8_t tmp[2048]{};
    while (true) {
        const ssize_t n = recv(c.fd, tmp, sizeof(tmp), 0);
        if (n > 0) {
            c.rx.insert(c.rx.end(), tmp, tmp + n);
            if (c.rx.size() > 65536) {
                // Guard against runaway invalid framing.
                close(c.fd);
                c.fd = -1;
                return;
            }
        } else if (n == 0) {
            close(c.fd);
            c.fd = -1;
            return;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            close(c.fd);
            c.fd = -1;
            return;
        }
    }

    size_t off = 0;
    while (c.rx.size() - off >= sizeof(CtrlHeader)) {
        CtrlHeader hdr{};
        std::memcpy(&hdr, c.rx.data() + off, sizeof(hdr));
        if (hdr.magic != kCtrlMagic || hdr.version != kCtrlVersion || hdr.payload_len > kCtrlMaxPayload) {
            send_reply(c.fd, CtrlOpcode::ReplyErr, hdr.seq, nullptr, 0);
            close(c.fd);
            c.fd = -1;
            return;
        }
        if (c.rx.size() - off < sizeof(CtrlHeader) + hdr.payload_len) break;
        dispatch_frame(c.fd, hdr, c.rx.data() + off + sizeof(CtrlHeader));
        off += sizeof(CtrlHeader) + hdr.payload_len;
    }
    if (off > 0) {
        c.rx.erase(c.rx.begin(), c.rx.begin() + static_cast<std::ptrdiff_t>(off));
    }
}

void ControlHubServer::send_reply(int fd,
                                  CtrlOpcode op,
                                  uint32_t seq,
                                  const void* payload,
                                  uint32_t len) noexcept {
    CtrlHeader rh{};
    rh.magic = kCtrlMagic;
    rh.version = kCtrlVersion;
    rh.opcode = static_cast<uint16_t>(op);
    rh.seq = seq;
    rh.payload_len = len;
    send(fd, &rh, sizeof(rh), MSG_NOSIGNAL);
    if (payload && len > 0) {
        send(fd, payload, len, MSG_NOSIGNAL);
    }
}

bool ControlHubServer::apply_param(uint32_t param_id, float value) noexcept {
    auto& sc = engine_.stage_scene();
    const ParamDomain dom = param_domain(param_id);
    const uint8_t idx = param_strip(param_id);
    const ParamField field = param_field(param_id);

    auto apply_bus = [&](BusConfig& b) -> bool {
        switch (field) {
            case ParamField::FaderGain: b.fader_gain = value; return true;
            case ParamField::TrimGain:  b.trim_gain = value; return true;
            case ParamField::Pan:       b.pan = std::clamp(value, -1.0f, 1.0f); return true;
            case ParamField::Mute:      b.mute = (value >= 0.5f); return true;
            case ParamField::SoloPfl:   b.solo_pfl = (value >= 0.5f); return true;
            case ParamField::SoloAfl:   b.solo_afl = (value >= 0.5f); return true;
            case ParamField::Active:    b.active = (value >= 0.5f); return true;
            default: return false;
        }
    };

    switch (dom) {
        case ParamDomain::Channel:
            if (idx >= kNumChannels) return false;
            switch (field) {
                case ParamField::FaderGain:   sc.ch[idx].fader_gain = value; return true;
                case ParamField::TrimGain:    sc.ch[idx].trim_gain = value; return true;
                case ParamField::Pan:         sc.ch[idx].pan = std::clamp(value, -1.0f, 1.0f); return true;
                case ParamField::Mute:        sc.ch[idx].mute = (value >= 0.5f); return true;
                case ParamField::SoloPfl:     sc.ch[idx].solo_pfl = (value >= 0.5f); return true;
                case ParamField::SoloAfl:     sc.ch[idx].solo_afl = (value >= 0.5f); return true;
                case ParamField::Polarity:    sc.ch[idx].polarity_invert = (value >= 0.5f); return true;
                case ParamField::VscPlayback: sc.ch[idx].vsc_playback = (value >= 0.5f); return true;
                case ParamField::StripOrder:
                    sc.ch[idx].order = static_cast<StripOrder>(std::clamp<int>(static_cast<int>(value), 0, 5));
                    return true;
                default: return false;
            }
        case ParamDomain::Aux:      return (idx < kNumAux) ? apply_bus(sc.aux[idx]) : false;
        case ParamDomain::Group:    return (idx < kNumGroups) ? apply_bus(sc.grp[idx]) : false;
        case ParamDomain::Matrix:   return (idx < kNumMatrix) ? apply_bus(sc.mtx[idx]) : false;
        case ParamDomain::MainMix:  return apply_bus(sc.main_mix);
        case ParamDomain::Master:   return apply_bus(sc.master);
        case ParamDomain::MediaA:   return apply_bus(sc.media_a);
        case ParamDomain::MediaB:   return apply_bus(sc.media_b);
        case ParamDomain::Talkback: return apply_bus(sc.talkback);
        case ParamDomain::Monitor:
            if (field == ParamField::FaderGain) { sc.monitor.level_gain = value; return true; }
            if (field == ParamField::Mute) { sc.monitor.mute = (value >= 0.5f); return true; }
            if (field == ParamField::Dim) { sc.monitor.dim = (value >= 0.5f); return true; }
            return false;
        case ParamDomain::Vca:
            if (idx >= kNumVca) return false;
            if (field == ParamField::FaderGain) { sc.vca[idx].gain = value; return true; }
            if (field == ParamField::Mute) { sc.vca[idx].mute = (value >= 0.5f); return true; }
            return false;
        case ParamDomain::MuteGrp:
            if (idx >= kNumMuteGroups) return false;
            if (value >= 0.5f) sc.active_mute_groups |= static_cast<uint16_t>(1u << idx);
            else sc.active_mute_groups &= static_cast<uint16_t>(~(1u << idx));
            return true;
        default:
            return false;
    }
}

void ControlHubServer::dispatch_frame(int fd,
                                      const CtrlHeader& hdr,
                                      const uint8_t* payload) noexcept {
    ctrl_msgs_handled_.fetch_add(1, std::memory_order_relaxed);
    const auto op = static_cast<CtrlOpcode>(hdr.opcode);

    switch (op) {
        case CtrlOpcode::Hello:
        case CtrlOpcode::Ping:
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            break;
        case CtrlOpcode::SetParam: {
            if (hdr.payload_len < sizeof(SetParamPayload)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            SetParamPayload p{};
            std::memcpy(&p, payload, sizeof(p));
            if (apply_param(p.param_id, p.value)) {
                send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            } else {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
            }
            break;
        }
        case CtrlOpcode::BatchParams: {
            const size_t count = hdr.payload_len / sizeof(SetParamPayload);
            bool ok = true;
            for (size_t i = 0; i < count; ++i) {
                SetParamPayload p{};
                std::memcpy(&p, payload + i * sizeof(SetParamPayload), sizeof(p));
                if (!apply_param(p.param_id, p.value)) ok = false;
            }
            if (ok) {
                send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            } else {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
            }
            break;
        }
        case CtrlOpcode::CommitScene: {
            bool apply_mx = false;
            if (hdr.payload_len >= sizeof(CommitScenePayload)) {
                CommitScenePayload cp{};
                std::memcpy(&cp, payload, sizeof(cp));
                apply_mx = (cp.apply_matrix_gains != 0);
            }
            const uint64_t gen = engine_.commit_scene(apply_mx);
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, &gen, sizeof(gen));
            break;
        }
        case CtrlOpcode::SetMode: {
            if (hdr.payload_len < sizeof(SetModePayload)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            SetModePayload mp{};
            std::memcpy(&mp, payload, sizeof(mp));
            engine_.set_mode(mp.mode == 1 ? EngineMode::CONFIG : EngineMode::SHOW);
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            break;
        }
        case CtrlOpcode::AttachInsert: {
            if (hdr.payload_len < sizeof(AttachInsertPayload)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            AttachInsertPayload ap{};
            std::memcpy(&ap, payload, sizeof(ap));
            ap.path_or_uri[sizeof(ap.path_or_uri) - 1] = 0;
            InsertAttachRequest req{};
            req.id = static_cast<dsp::InsertPointId>(ap.insert_id);
            req.index = ap.index;
            req.format = static_cast<plugins::PluginFormat>(ap.format);
            req.sandboxed = (ap.sandboxed != 0);
            req.sandbox_mode = ap.sandbox_mode == 1 ? sandbox::SandboxMode::OneBlockDoubleBuf
                                                    : sandbox::SandboxMode::ZeroBlockSync;
            req.plugin_index = ap.plugin_index;
            req.path_or_uri = ap.path_or_uri;
            const ErrorCode rc = inserts_.attach(req);
            if (rc == ErrorCode::Ok) {
                send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            } else {
                ReplyErrPayload e{static_cast<uint32_t>(rc)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
            }
            break;
        }
        case CtrlOpcode::DetachInsert: {
            if (hdr.payload_len < sizeof(DetachInsertPayload)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            DetachInsertPayload dp{};
            std::memcpy(&dp, payload, sizeof(dp));
            const ErrorCode rc = inserts_.detach(static_cast<dsp::InsertPointId>(dp.insert_id), dp.index);
            if (rc == ErrorCode::Ok) {
                send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            } else {
                ReplyErrPayload e{static_cast<uint32_t>(rc)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
            }
            break;
        }
        case CtrlOpcode::GetStateSummary: {
            StateSummaryPayload sp{};
            sp.scene_generation = engine_.committed_scene_generation();
            sp.xrun_count = engine_.xrun_count();
            sp.engine_mode = static_cast<uint32_t>(engine_.mode());
            sp.active_tier_ch = engine_.active_tier_channels();
            sp.attached_inserts = inserts_.attached_count();
            sp.sandbox_fault_mask = inserts_.fault_mask();
            sp.osc_msgs_handled = osc_.msgs_handled();
            sp.ctrl_msgs_handled = ctrl_msgs_handled_.load(std::memory_order_relaxed);
            sp.cpu_load_pct = engine_.cpu_load_pct();
            sp.master_fader_gain = engine_.stage_scene().master.fader_gain;
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, &sp, sizeof(sp));
            break;
        }
        default: {
            ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
            send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
            break;
        }
    }
}

} // namespace olms::control

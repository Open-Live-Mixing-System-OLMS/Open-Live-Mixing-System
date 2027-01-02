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
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "control/insert_manager.hpp"
#include "graph/mixer_engine.hpp"
#include "matrix/sparse_matrix.hpp"
#include "rt/rt_utils.hpp"

namespace olms::control {

namespace {

bool is_path_on_usb_block(const std::string& raw_path) noexcept {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p = fs::path(raw_path);
    while (!fs::exists(p, ec) && p.has_parent_path() && p != p.parent_path()) {
        p = p.parent_path();
    }
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return false;
    const unsigned maj = major(st.st_dev);
    const unsigned min = minor(st.st_dev);
    char sys_dev[128]{};
    std::snprintf(sys_dev, sizeof(sys_dev), "/sys/dev/block/%u:%u", maj, min);
    const fs::path resolved = fs::canonical(sys_dev, ec);
    if (ec) return false;
    const std::string s = resolved.string();
    return s.find("/usb") != std::string::npos;
}

bool is_allowed_multitrack_path(const std::string& raw_path) noexcept {
    if (raw_path.empty() || raw_path[0] != '/') return false;
    if (raw_path.find("..") != std::string::npos) return false;
    const bool in_rec = (raw_path.rfind("/mnt/olms-rec/", 0) == 0 || raw_path == "/mnt/olms-rec");
    const char* allow_tmp = std::getenv("OLMS_ALLOW_TMP_REC");
    const bool in_tmp = (allow_tmp && allow_tmp[0] == '1' && raw_path.rfind("/tmp/", 0) == 0);
    if (!in_rec && !in_tmp) return false;
    if (!in_tmp && is_path_on_usb_block(raw_path)) return false;
    return true;
}

} // namespace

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
    uint64_t next_sbx_telem_ns = rt::monotonic_ns();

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
        if (now >= next_sbx_telem_ns) {
            engine_.set_sandbox_telemetry(inserts_.fault_mask(),
                                          inserts_.total_sandbox_faults(),
                                          inserts_.total_sandbox_restarts());
            next_sbx_telem_ns = now + 500000000ULL;
        }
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
    const uint8_t sub = param_sub(param_id);
    const ParamField field = param_field(param_id);

    auto apply_sc_field = [&](GateSidechainConfig& gsc, CompSidechainConfig& csc) -> bool {
        switch (field) {
            case ParamField::GateScFilterMode:
                gsc.filter_mode = static_cast<ScFilterMode>(std::clamp<int>(static_cast<int>(value), 0, 3));
                return true;
            case ParamField::GateScFilterFreq:
                gsc.freq_hz = std::clamp(value, 20.0f, 20000.0f);
                return true;
            case ParamField::GateScFilterQ:
                gsc.q = std::clamp(value, 0.3f, 10.0f);
                return true;
            case ParamField::GateScListen:
                gsc.listen = (value >= 0.5f);
                return true;
            case ParamField::GateScDuck:
                gsc.duck = (value >= 0.5f);
                return true;
            case ParamField::GateScSource: {
                const int raw = static_cast<int>(value + (value >= 0.0f ? 0.5f : -0.5f));
                if (raw < 0 || raw > 255 || !is_valid_sc_source(static_cast<uint8_t>(raw))) return false;
                gsc.source = static_cast<uint8_t>(raw);
                return true;
            }
            case ParamField::GateScTap:
                gsc.tap = (value >= 0.5f) ? ScTapMode::PostDsp : ScTapMode::PreDsp;
                return true;
            case ParamField::CompScFilterMode:
                csc.filter_mode = static_cast<ScFilterMode>(std::clamp<int>(static_cast<int>(value), 0, 3));
                return true;
            case ParamField::CompScFilterFreq:
                csc.freq_hz = std::clamp(value, 20.0f, 20000.0f);
                return true;
            case ParamField::CompScFilterQ:
                csc.q = std::clamp(value, 0.3f, 10.0f);
                return true;
            case ParamField::CompScListen:
                csc.listen = (value >= 0.5f);
                return true;
            case ParamField::CompScRangeDb:
                csc.range_db = std::clamp(value, -60.0f, 0.0f);
                return true;
            case ParamField::CompScSource: {
                const int raw = static_cast<int>(value + (value >= 0.0f ? 0.5f : -0.5f));
                if (raw < 0 || raw > 255 || !is_valid_sc_source(static_cast<uint8_t>(raw))) return false;
                csc.source = static_cast<uint8_t>(raw);
                return true;
            }
            case ParamField::CompScTap:
                csc.tap = (value >= 0.5f) ? ScTapMode::PostDsp : ScTapMode::PreDsp;
                return true;
            default:
                return false;
        }
    };

    auto apply_dsp_field = [&](HpfLpfConfig& hp, StripDspConfig& dsp) -> bool {
        switch (field) {
            case ParamField::HpfEnabled:      hp.hpf_enabled = (value >= 0.5f); return true;
            case ParamField::HpfFreq:         hp.hpf_freq = std::clamp(value, 20.0f, 2000.0f); return true;
            case ParamField::HpfSlope:        hp.hpf_slope = (value >= 1.5f) ? 2 : 1; return true;
            case ParamField::LpfEnabled:      hp.lpf_enabled = (value >= 0.5f); return true;
            case ParamField::LpfFreq:         hp.lpf_freq = std::clamp(value, 1000.0f, 22000.0f); return true;
            case ParamField::LpfSlope:        hp.lpf_slope = (value >= 1.5f) ? 2 : 1; return true;
            case ParamField::GateOpenDb:      dsp.gate.open_db = std::clamp(value, -90.0f, 0.0f); return true;
            case ParamField::GateCloseDb:     dsp.gate.close_db = std::clamp(value, -96.0f, 0.0f); return true;
            case ParamField::GateReductionDb: dsp.gate.reduction_db = std::clamp(value, -90.0f, 0.0f); return true;
            case ParamField::GateAttackMs:    dsp.gate.attack_ms = std::clamp(value, 0.05f, 200.0f); return true;
            case ParamField::GateHoldMs:      dsp.gate.hold_ms = std::clamp(value, 0.0f, 2000.0f); return true;
            case ParamField::GateReleaseMs:   dsp.gate.release_ms = std::clamp(value, 1.0f, 5000.0f); return true;
            case ParamField::EqBandEnabled:
                if (sub >= 8) return false;
                dsp.eq[sub].enabled = (value >= 0.5f); return true;
            case ParamField::EqBandType:
                if (sub >= 8) return false;
                dsp.eq[sub].mode = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(value), 0, 7)); return true;
            case ParamField::EqBandFreq:
                if (sub >= 8) return false;
                dsp.eq[sub].freq = std::clamp(value, 20.0f, 22000.0f); return true;
            case ParamField::EqBandGainDb:
                if (sub >= 8) return false;
                dsp.eq[sub].gain_db = std::clamp(value, -24.0f, 24.0f); return true;
            case ParamField::EqBandQ:
                if (sub >= 8) return false;
                dsp.eq[sub].q = std::clamp(value, 0.1f, 20.0f); return true;
            case ParamField::CompThreshDb:    dsp.comp.thresh_db = std::clamp(value, -60.0f, 0.0f); return true;
            case ParamField::CompKneeDb:      dsp.comp.knee_db = std::clamp(value, 0.0f, 24.0f); return true;
            case ParamField::CompRatio:       dsp.comp.ratio = std::clamp(value, 1.0f, 20.0f); return true;
            case ParamField::CompAttackMs:    dsp.comp.attack_ms = std::clamp(value, 0.05f, 200.0f); return true;
            case ParamField::CompReleaseMs:   dsp.comp.release_ms = std::clamp(value, 1.0f, 5000.0f); return true;
            case ParamField::CompHoldMs:      dsp.comp.hold_ms = std::clamp(value, 0.0f, 2000.0f); return true;
            default: return false;
        }
    };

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
                case ParamField::MonSplit:
                    sc.ch[idx].mon_split_enabled = (value >= 0.5f);
                    if (sc.ch[idx].mon_split_enabled) {
                        sc.ch[idx].aux_tap = AuxTapPoint::MonBranch;
                    } else if (sc.ch[idx].aux_tap == AuxTapPoint::MonBranch) {
                        sc.ch[idx].aux_tap = AuxTapPoint::PostInsert;
                    }
                    return true;
                case ParamField::MonMuteLinked:
                    sc.ch[idx].mon_mute_linked = (value >= 0.5f);
                    return true;
                case ParamField::AuxTapPoint:
                    sc.ch[idx].aux_tap = static_cast<AuxTapPoint>(std::clamp<int>(static_cast<int>(value), 0, 2));
                    return true;
                case ParamField::SlaveTapPoint:
                    sc.ch[idx].slave_tap = (value >= 0.5f) ? SlaveTapPoint::PostInstrumentFx : SlaveTapPoint::PreDsp;
                    return true;
                default:
                    if (apply_sc_field(sc.ch[idx].gate_sc, sc.ch[idx].comp_sc)) return true;
                    return apply_dsp_field(sc.ch[idx].hpf_lpf, sc.ch[idx].dsp);
            }
        case ParamDomain::MonChannel:
            if (idx >= kNumChannels) return false;
            switch (field) {
                case ParamField::FaderGain:     sc.ch[idx].mon.fader_gain = value; return true;
                case ParamField::TrimGain:      sc.ch[idx].mon.trim_gain = value; return true;
                case ParamField::Mute:          sc.ch[idx].mon.mute = (value >= 0.5f); return true;
                case ParamField::SoloPfl:       sc.ch[idx].mon.solo_pfl = (value >= 0.5f); return true;
                case ParamField::Polarity:      sc.ch[idx].mon.polarity_invert = (value >= 0.5f); return true;
                case ParamField::StripOrder:
                    sc.ch[idx].mon.order = static_cast<StripOrder>(std::clamp<int>(static_cast<int>(value), 0, 5));
                    return true;
                case ParamField::MonSplit:
                    sc.ch[idx].mon_split_enabled = (value >= 0.5f);
                    if (sc.ch[idx].mon_split_enabled) {
                        sc.ch[idx].aux_tap = AuxTapPoint::MonBranch;
                    } else if (sc.ch[idx].aux_tap == AuxTapPoint::MonBranch) {
                        sc.ch[idx].aux_tap = AuxTapPoint::PostInsert;
                    }
                    return true;
                case ParamField::MonMuteLinked: sc.ch[idx].mon_mute_linked = (value >= 0.5f); return true;
                case ParamField::AuxTapPoint:
                    sc.ch[idx].aux_tap = static_cast<AuxTapPoint>(std::clamp<int>(static_cast<int>(value), 0, 2));
                    return true;
                default:
                    if (apply_sc_field(sc.ch[idx].mon.gate_sc, sc.ch[idx].mon.comp_sc)) return true;
                    return apply_dsp_field(sc.ch[idx].mon.hpf_lpf, sc.ch[idx].mon.dsp);
            }
        case ParamDomain::Aux:      return (idx < kNumAux) ? apply_bus(sc.aux[idx]) : false;
        case ParamDomain::Group:    return (idx < kNumGroups) ? apply_bus(sc.grp[idx]) : false;
        case ParamDomain::Matrix:   return (idx < kNumMatrix) ? apply_bus(sc.mtx[idx]) : false;
        case ParamDomain::MainMix:
            if (field == ParamField::PanLaw) {
                sc.global_pan_law = static_cast<PanLaw>(std::clamp<int>(static_cast<int>(value), 0, 2));
                return true;
            }
            return apply_bus(sc.main_mix);
        case ParamDomain::Master:
            if (field == ParamField::PanLaw) {
                sc.global_pan_law = static_cast<PanLaw>(std::clamp<int>(static_cast<int>(value), 0, 2));
                return true;
            }
            return apply_bus(sc.master);
        case ParamDomain::MediaA:
        case ParamDomain::MediaB: {
            const bool is_a = (dom == ParamDomain::MediaA);
            BusConfig& bus = is_a ? sc.media_a : sc.media_b;
            if (field == ParamField::EqBypass) {
                const bool byp = (value >= 0.5f);
                if (is_a) engine_.media_a_strip().set_eq_bypass(byp);
                else engine_.media_b_strip().set_eq_bypass(byp);
                return true;
            }
            if (field == ParamField::SendGain) {
                const uint8_t sub = param_sub(param_id);
                const float g = (value < 0.0f) ? 0.0f : value;
                const uint32_t src_l = is_a ? matrix::layout::kSrcMediaAL : matrix::layout::kSrcMediaBL;
                const uint32_t src_r = is_a ? matrix::layout::kSrcMediaAR : matrix::layout::kSrcMediaBR;
                auto set_pair = [&](uint32_t dst_l, uint32_t dst_r, float gain) -> bool {
                    const uint32_t ml = engine_.matrix().find_send_index(src_l, dst_l);
                    const uint32_t mr = engine_.matrix().find_send_index(src_r, dst_r);
                    if (ml == matrix::SparseMatrix::kInvalidIndex || ml >= kMaxMatrixSends ||
                        mr == matrix::SparseMatrix::kInvalidIndex || mr >= kMaxMatrixSends) {
                        return false;
                    }
                    sc.matrix_gains[ml] = gain;
                    sc.matrix_gains[mr] = gain;
                    return true;
                };
                if (sub == 255) {
                    return set_pair(matrix::layout::kDstMainL, matrix::layout::kDstMainR, g);
                }
                if (sub < kNumAux) {
                    return set_pair(matrix::layout::kDstAuxBase + sub,
                                    matrix::layout::kDstAuxBase + sub, g);
                }
                if (sub >= 16 && sub < 16 + kNumMatrix) {
                    const uint32_t m = sub - 16u;
                    return set_pair(matrix::layout::kDstMatrixBase + m * 2u,
                                    matrix::layout::kDstMatrixBase + m * 2u + 1u, g);
                }
                return false;
            }
            return apply_bus(bus);
        }
        case ParamDomain::Talkback: return apply_bus(sc.talkback);
        case ParamDomain::TalkbackB: return apply_bus(sc.talkback_b);
        case ParamDomain::Monitor:
            if (field == ParamField::FaderGain) { sc.monitor.level_gain = value; return true; }
            if (field == ParamField::Mute) { sc.monitor.mute = (value >= 0.5f); return true; }
            if (field == ParamField::Dim) { sc.monitor.dim = (value >= 0.5f); return true; }
            return false;
        case ParamDomain::MonitorB:
            if (field == ParamField::FaderGain) { sc.monitor_b.level_gain = value; return true; }
            if (field == ParamField::Mute) { sc.monitor_b.mute = (value >= 0.5f); return true; }
            if (field == ParamField::Dim) { sc.monitor_b.dim = (value >= 0.5f); return true; }
            if (field == ParamField::Active) { sc.monitor_b_active = (value >= 0.5f); return true; }
            return false;
        case ParamDomain::Console:
            switch (field) {
                case ParamField::ConsoleMode: {
                    const bool dual = (value >= 0.5f);
                    sc.console_mode = dual ? ConsoleMode::DualEngineer : ConsoleMode::SingleEngineer;
                    if (dual) {
                        sc.monitor_b_active = true;
                        sc.talkback_b.active = true;
                    } else {
                        sc.monitor_b_active = false;
                        sc.talkback_b.active = false;
                    }
                    return true;
                }
                case ParamField::FxAssignMon:
                    if (idx >= kNumFx) return false;
                    if (value >= 0.5f) sc.fx_mon_mask |= static_cast<uint8_t>(1u << idx);
                    else sc.fx_mon_mask &= static_cast<uint8_t>(~(1u << idx));
                    return true;
                case ParamField::AuxAssignMon:
                    if (idx >= kNumAux) return false;
                    if (value >= 0.5f) sc.aux_mon_mask |= static_cast<uint16_t>(1u << idx);
                    else sc.aux_mon_mask &= static_cast<uint16_t>(~(1u << idx));
                    return true;
                case ParamField::IntercomFohToMon:
                    sc.intercom_foh_to_mon = (value >= 0.5f);
                    return true;
                case ParamField::IntercomMonToFoh:
                    sc.intercom_mon_to_foh = (value >= 0.5f);
                    return true;
                case ParamField::GlobalBpm:
                    sc.global_bpm = std::clamp(value, 30.0f, 300.0f);
                    return true;
                case ParamField::FxAuxSend: {
                    const uint8_t sub = param_sub(param_id);
                    if (idx >= kNumFx || sub >= kNumAux) return false;
                    const float g = (value < 0.0f) ? 0.0f : value;
                    const uint32_t ml = engine_.matrix().find_send_index(
                        matrix::layout::kSrcFxBase + idx * 2u,
                        matrix::layout::kDstAuxBase + sub);
                    const uint32_t mr = engine_.matrix().find_send_index(
                        matrix::layout::kSrcFxBase + idx * 2u + 1u,
                        matrix::layout::kDstAuxBase + sub);
                    if (ml == matrix::SparseMatrix::kInvalidIndex || ml >= kMaxMatrixSends ||
                        mr == matrix::SparseMatrix::kInvalidIndex || mr >= kMaxMatrixSends) {
                        return false;
                    }
                    sc.matrix_gains[ml] = g;
                    sc.matrix_gains[mr] = g;
                    return true;
                }
                default: return false;
            }
        case ParamDomain::Vca:
            if (idx >= kNumVca) return false;
            if (field == ParamField::FaderGain) { sc.vca[idx].gain = value; return true; }
            if (field == ParamField::Mute) { sc.vca[idx].mute = (value >= 0.5f); return true; }
            return false;
        case ParamDomain::Fx:
            if (idx >= kNumFx) return false;
            switch (field) {
                case ParamField::FxTempoSync:
                    sc.fx_tempo[idx].tempo_sync = (value >= 0.5f);
                    return true;
                case ParamField::FxSubdivision:
                    sc.fx_tempo[idx].subdiv = static_cast<FxSubdivision>(std::clamp<int>(static_cast<int>(value), 0, 4));
                    return true;
                case ParamField::FxDelayTimeMs:
                    sc.fx_tempo[idx].delay_ms = std::clamp(value, 10.0f, 2500.0f);
                    return true;
                case ParamField::FxDelayFeedback:
                    sc.fx_tempo[idx].feedback = std::clamp(value, 0.0f, 0.95f);
                    return true;
                default:
                    return false;
            }
        case ParamDomain::MuteGrp:
            if (idx >= kNumMuteGroups) return false;
            if (value >= 0.5f) sc.active_mute_groups |= static_cast<uint16_t>(1u << idx);
            else sc.active_mute_groups &= static_cast<uint16_t>(~(1u << idx));
            return true;
        case ParamDomain::Send: {
            if (field != ParamField::SendGain) return false;
            const uint8_t sub = param_sub(param_id);
            if (idx >= kNumChannels || sub >= kNumAux) return false;
            const uint32_t m_idx = engine_.matrix().find_send_index(
                matrix::layout::kSrcChPostBase + idx,
                matrix::layout::kDstAuxBase + sub);
            if (m_idx == matrix::SparseMatrix::kInvalidIndex || m_idx >= kMaxMatrixSends) {
                return false;
            }
            sc.matrix_gains[m_idx] = (value < 0.0f) ? 0.0f : value;
            return true;
        }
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
        case CtrlOpcode::GetSceneChunk: {
            if (hdr.payload_len < sizeof(GetSceneChunkReq)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            GetSceneChunkReq req{};
            std::memcpy(&req, payload, sizeof(req));
            const auto& sc = engine_.stage_scene();
            uint8_t buf[kCtrlMaxPayload]{};
            GetSceneChunkReplyHeader rh{};
            rh.kind = req.kind;
            rh.scene_generation = engine_.committed_scene_generation();
            size_t body_bytes = 0;

            auto pack_bus = [](const BusConfig& b) noexcept -> BusStateItem {
                BusStateItem it{};
                it.fader_gain = b.fader_gain;
                it.trim_gain = b.trim_gain;
                it.pan = b.pan;
                it.vca_mask = b.vca_mask;
                it.mg_mask = b.mg_mask;
                uint8_t fl = 0;
                if (b.active) fl |= static_cast<uint8_t>(kSceneFlagBusActive);
                if (b.mute) fl |= static_cast<uint8_t>(kSceneFlagBusMute);
                if (b.solo_pfl) fl |= static_cast<uint8_t>(kSceneFlagBusSoloPfl);
                if (b.solo_afl) fl |= static_cast<uint8_t>(kSceneFlagBusSoloAfl);
                if (b.limiter_enabled) fl |= static_cast<uint8_t>(kSceneFlagBusLimiter);
                it.flags = fl;
                return it;
            };

            const auto kind = static_cast<SceneChunkKind>(req.kind);
            if (kind == SceneChunkKind::Channels) {
                const uint32_t total = kNumChannels;
                const uint32_t start = std::min(req.start_idx, total);
                const uint32_t max_items = static_cast<uint32_t>(
                    (kCtrlMaxPayload - sizeof(GetSceneChunkReplyHeader)) / sizeof(ChannelStateItem));
                const uint32_t req_cnt = (req.count == 0) ? total : req.count;
                const uint32_t cnt = std::min({req_cnt, total - start, max_items});
                rh.start_idx = start;
                rh.count = cnt;
                rh.total = total;
                for (uint32_t i = 0; i < cnt; ++i) {
                    const auto& ch = sc.ch[start + i];
                    ChannelStateItem it{};
                    it.fader_gain = ch.fader_gain;
                    it.trim_gain = ch.trim_gain;
                    it.pan = ch.pan;
                    it.vca_mask = ch.vca_mask;
                    it.mg_mask = ch.mg_mask;
                    it.order = static_cast<uint8_t>(ch.order);
                    uint8_t fl = 0;
                    if (ch.mute) fl |= static_cast<uint8_t>(kSceneFlagChMute);
                    if (ch.solo_pfl) fl |= static_cast<uint8_t>(kSceneFlagChSoloPfl);
                    if (ch.solo_afl) fl |= static_cast<uint8_t>(kSceneFlagChSoloAfl);
                    if (ch.polarity_invert) fl |= static_cast<uint8_t>(kSceneFlagChPolarity);
                    if (ch.vsc_playback) fl |= static_cast<uint8_t>(kSceneFlagChVsc);
                    if (ch.mon_split_enabled) fl |= static_cast<uint8_t>(kSceneFlagChMonSplit);
                    if (ch.mon_mute_linked) fl |= static_cast<uint8_t>(kSceneFlagChMonMuteLinked);
                    if (ch.mon.mute) fl |= static_cast<uint8_t>(kSceneFlagChMonMute);
                    it.flags = fl;
                    it.aux_tap = static_cast<uint8_t>(ch.aux_tap);
                    it.mon_flags = (ch.mon.polarity_invert ? 1u : 0u) | (ch.mon.solo_pfl ? 2u : 0u);
                    std::memcpy(buf + sizeof(rh) + i * sizeof(it), &it, sizeof(it));
                }
                body_bytes = cnt * sizeof(ChannelStateItem);
            } else if (kind == SceneChunkKind::Buses) {
                constexpr uint32_t kTotalBuses = kNumAux + kNumGroups + kNumMatrix + 5u;
                const uint32_t start = std::min(req.start_idx, kTotalBuses);
                const uint32_t max_items = static_cast<uint32_t>(
                    (kCtrlMaxPayload - sizeof(GetSceneChunkReplyHeader)) / sizeof(BusStateItem));
                const uint32_t req_cnt = (req.count == 0) ? kTotalBuses : req.count;
                const uint32_t cnt = std::min({req_cnt, kTotalBuses - start, max_items});
                rh.start_idx = start;
                rh.count = cnt;
                rh.total = kTotalBuses;
                for (uint32_t i = 0; i < cnt; ++i) {
                    const uint32_t bi = start + i;
                    BusStateItem it{};
                    if (bi < kNumAux) it = pack_bus(sc.aux[bi]);
                    else if (bi < kNumAux + kNumGroups) it = pack_bus(sc.grp[bi - kNumAux]);
                    else if (bi < kNumAux + kNumGroups + kNumMatrix) it = pack_bus(sc.mtx[bi - kNumAux - kNumGroups]);
                    else {
                        const uint32_t tail = bi - (kNumAux + kNumGroups + kNumMatrix);
                        if (tail == 0) it = pack_bus(sc.main_mix);
                        else if (tail == 1) it = pack_bus(sc.master);
                        else if (tail == 2) it = pack_bus(sc.media_a);
                        else if (tail == 3) it = pack_bus(sc.media_b);
                        else it = pack_bus(sc.talkback);
                    }
                    std::memcpy(buf + sizeof(rh) + i * sizeof(it), &it, sizeof(it));
                }
                body_bytes = cnt * sizeof(BusStateItem);
            } else if (kind == SceneChunkKind::Global) {
                GlobalSceneState gs{};
                gs.monitor_level_gain = sc.monitor.level_gain;
                gs.monitor_dim = sc.monitor.dim ? 1u : 0u;
                gs.monitor_mute = sc.monitor.mute ? 1u : 0u;
                gs.global_pan_law = static_cast<uint8_t>(sc.global_pan_law);
                gs.console_mode = static_cast<uint8_t>(sc.console_mode);
                gs.active_mute_groups = sc.active_mute_groups;
                gs.fx_mon_mask = static_cast<uint16_t>(sc.fx_mon_mask);
                gs.ch_stereo_link = sc.ch_stereo_link;
                gs.aux_stereo_link = static_cast<uint32_t>(sc.aux_stereo_link);
                gs.ramp_samples = sc.ramp_samples;
                gs.matrix_send_count = sc.matrix_send_count;
                for (uint32_t v = 0; v < kNumVca; ++v) {
                    gs.vca_gain[v] = sc.vca[v].gain;
                    gs.vca_mute[v] = sc.vca[v].mute ? 1u : 0u;
                }
                gs.dual_desk_flags =
                    (sc.monitor_b_active ? kDualFlagMonitorBActive : 0u) |
                    (sc.talkback_b.active ? kDualFlagTalkbackBActive : 0u) |
                    (sc.intercom_foh_to_mon ? kDualFlagIntercomFohToMon : 0u) |
                    (sc.intercom_mon_to_foh ? kDualFlagIntercomMonToFoh : 0u);
                rh.start_idx = 0;
                rh.count = 1;
                rh.total = 1;
                std::memcpy(buf + sizeof(rh), &gs, sizeof(gs));
                body_bytes = sizeof(gs);
            } else if (kind == SceneChunkKind::MatrixGains) {
                const uint32_t total = std::min(sc.matrix_send_count, kMaxMatrixSends);
                const uint32_t start = std::min(req.start_idx, total);
                const uint32_t max_items = static_cast<uint32_t>(
                    (kCtrlMaxPayload - sizeof(GetSceneChunkReplyHeader)) / sizeof(float));
                const uint32_t req_cnt = (req.count == 0) ? max_items : req.count;
                const uint32_t cnt = std::min({req_cnt, total - start, max_items});
                rh.start_idx = start;
                rh.count = cnt;
                rh.total = total;
                if (cnt > 0) {
                    std::memcpy(buf + sizeof(rh), sc.matrix_gains + start, cnt * sizeof(float));
                }
                body_bytes = cnt * sizeof(float);
            } else if (kind == SceneChunkKind::ChAuxSends) {
                constexpr uint32_t kTotalSends = kNumChannels * kNumAux;
                const uint32_t start = std::min(req.start_idx, kTotalSends);
                const uint32_t max_items = static_cast<uint32_t>(
                    (kCtrlMaxPayload - sizeof(GetSceneChunkReplyHeader)) / sizeof(float));
                const uint32_t req_cnt = (req.count == 0) ? max_items : req.count;
                const uint32_t cnt = std::min({req_cnt, kTotalSends - start, max_items});
                rh.start_idx = start;
                rh.count = cnt;
                rh.total = kTotalSends;
                for (uint32_t i = 0; i < cnt; ++i) {
                    const uint32_t flat = start + i;
                    const uint32_t ch = flat / kNumAux;
                    const uint32_t aux = flat % kNumAux;
                    const uint32_t m_idx = engine_.matrix().find_send_index(
                        matrix::layout::kSrcChPostBase + ch,
                        matrix::layout::kDstAuxBase + aux);
                    float g = 0.0f;
                    if (m_idx != matrix::SparseMatrix::kInvalidIndex && m_idx < kMaxMatrixSends) {
                        g = sc.matrix_gains[m_idx];
                    }
                    std::memcpy(buf + sizeof(rh) + i * sizeof(float), &g, sizeof(float));
                }
                body_bytes = cnt * sizeof(float);
            } else if (kind == SceneChunkKind::MonChannels) {
                const uint32_t total = kNumChannels;
                const uint32_t start = std::min(req.start_idx, total);
                const uint32_t max_items = static_cast<uint32_t>(
                    (kCtrlMaxPayload - sizeof(GetSceneChunkReplyHeader)) / sizeof(MonChannelStateItem));
                const uint32_t req_cnt = (req.count == 0) ? total : req.count;
                const uint32_t cnt = std::min({req_cnt, total - start, max_items});
                rh.start_idx = start;
                rh.count = cnt;
                rh.total = total;
                for (uint32_t i = 0; i < cnt; ++i) {
                    const auto& ch = sc.ch[start + i];
                    MonChannelStateItem it{};
                    it.fader_gain = ch.mon.fader_gain;
                    it.trim_gain = ch.mon.trim_gain;
                    it.order = static_cast<uint8_t>(ch.mon.order);
                    uint8_t fl = 0;
                    if (ch.mon.polarity_invert) fl |= 1u << 0;
                    if (ch.mon.mute) fl |= 1u << 1;
                    if (ch.mon.solo_pfl) fl |= 1u << 2;
                    if (ch.mon_split_enabled) fl |= 1u << 3;
                    if (ch.mon_mute_linked) fl |= 1u << 4;
                    it.flags = fl;
                    it.aux_tap = static_cast<uint8_t>(ch.aux_tap);
                    std::memcpy(buf + sizeof(rh) + i * sizeof(it), &it, sizeof(it));
                }
                body_bytes = cnt * sizeof(MonChannelStateItem);
            } else if (kind == SceneChunkKind::DualDeskAux) {
                DualDeskAuxState ds{};
                ds.talkback_b_fader_gain = sc.talkback_b.fader_gain;
                ds.talkback_b_trim_gain = sc.talkback_b.trim_gain;
                ds.monitor_b_level_gain = sc.monitor_b.level_gain;
                ds.console_mode = static_cast<uint8_t>(sc.console_mode);
                ds.fx_mon_mask = sc.fx_mon_mask;
                ds.monitor_b_dim = sc.monitor_b.dim ? 1u : 0u;
                ds.monitor_b_mute = sc.monitor_b.mute ? 1u : 0u;
                ds.talkback_b_mute = sc.talkback_b.mute ? 1u : 0u;
                ds.dual_desk_flags = static_cast<uint8_t>(
                    (sc.monitor_b_active ? kDualFlagMonitorBActive : 0u) |
                    (sc.talkback_b.active ? kDualFlagTalkbackBActive : 0u) |
                    (sc.intercom_foh_to_mon ? kDualFlagIntercomFohToMon : 0u) |
                    (sc.intercom_mon_to_foh ? kDualFlagIntercomMonToFoh : 0u));
                ds.aux_mon_mask = sc.aux_mon_mask;
                rh.start_idx = 0;
                rh.count = 1;
                rh.total = 1;
                std::memcpy(buf + sizeof(rh), &ds, sizeof(ds));
                body_bytes = sizeof(ds);
            } else {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            std::memcpy(buf, &rh, sizeof(rh));
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, buf, static_cast<uint32_t>(sizeof(rh) + body_bytes));
            break;
        }
        case CtrlOpcode::RecStart: {
            if (hdr.payload_len < sizeof(PathPayload)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            PathPayload pp{};
            std::memcpy(&pp, payload, sizeof(pp));
            pp.path[sizeof(pp.path) - 1] = 0;
            const std::string path(pp.path);
            if (!is_allowed_multitrack_path(path)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            if (engine_.start_recording(path)) {
                send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            } else {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::IoError)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
            }
            break;
        }
        case CtrlOpcode::RecStop: {
            engine_.stop_recording();
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            break;
        }
        case CtrlOpcode::VscOpen: {
            if (hdr.payload_len < sizeof(PathPayload)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            PathPayload pp{};
            std::memcpy(&pp, payload, sizeof(pp));
            pp.path[sizeof(pp.path) - 1] = 0;
            const std::string path(pp.path);
            if (!is_allowed_multitrack_path(path)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            if (engine_.open_vsc(path, (pp.flags & 1u) != 0)) {
                send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            } else {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::IoError)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
            }
            break;
        }
        case CtrlOpcode::VscPlay:
            engine_.play_vsc();
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            break;
        case CtrlOpcode::VscPause:
            engine_.pause_vsc();
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            break;
        case CtrlOpcode::VscClose:
            engine_.close_vsc();
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            break;
        case CtrlOpcode::VscSeek: {
            if (hdr.payload_len < sizeof(SeekPayload)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            SeekPayload sp{};
            std::memcpy(&sp, payload, sizeof(sp));
            if (engine_.seek_vsc(sp.frame)) {
                send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, nullptr, 0);
            } else {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
            }
            break;
        }
        case CtrlOpcode::GetMultitrackStatus: {
            const auto& sc = engine_.stage_scene();
            uint64_t mask = 0;
            for (uint32_t c = 0; c < kNumChannels; ++c) {
                if (sc.ch[c].vsc_playback) mask |= (1ULL << c);
            }
            MultitrackStatusPayload ms{};
            ms.rec_frames = engine_.recorder_frames_written();
            ms.rec_dropped = engine_.recorder_dropped_blocks();
            ms.vsc_pos_frame = engine_.vsc_position_frame();
            ms.vsc_total_frames = engine_.vsc_total_frames();
            ms.vsc_underruns = engine_.vsc_underrun_blocks();
            ms.vsc_ch_mask = mask;
            ms.sample_rate = engine_.sample_rate();
            ms.recording = engine_.is_recording() ? 1u : 0u;
            ms.vsc_open = engine_.vsc_is_open() ? 1u : 0u;
            ms.vsc_playing = engine_.vsc_is_playing() ? 1u : 0u;
            ms.vsc_eof = engine_.vsc_eof() ? 1u : 0u;
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, &ms, sizeof(ms));
            break;
        }
        case CtrlOpcode::CloneFohToMon: {
            if (hdr.payload_len < sizeof(CloneFohToMonPayload)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            CloneFohToMonPayload cp{};
            std::memcpy(&cp, payload, sizeof(cp));
            if (cp.clone_all != 0) {
                engine_.clone_all_foh_to_mon();
            } else if (cp.channel < kNumChannels) {
                engine_.clone_foh_to_mon(cp.channel);
            } else {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            const uint64_t gen = engine_.commit_scene(false);
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, &gen, sizeof(gen));
            break;
        }
        case CtrlOpcode::GetInsertLatency: {
            if (hdr.payload_len < sizeof(InsertLatencyReq)) {
                ReplyErrPayload e{static_cast<uint32_t>(ErrorCode::InvalidArgument)};
                send_reply(fd, CtrlOpcode::ReplyErr, hdr.seq, &e, sizeof(e));
                return;
            }
            InsertLatencyReq ir{};
            std::memcpy(&ir, payload, sizeof(ir));
            const auto id = static_cast<dsp::InsertPointId>(ir.insert_id);
            const uint32_t samples = engine_.get_insert_latency_samples(id, ir.index);
            const uint32_t sr = engine_.sample_rate() > 0 ? engine_.sample_rate() : 48000u;
            InsertLatencyReply rep{};
            rep.latency_samples = samples;
            rep.latency_ms = (static_cast<float>(samples) * 1000.0f) / static_cast<float>(sr);
            rep.aux_unprotected = (dsp::insert_point_is_foh_channel(id) &&
                                   ir.index < kNumChannels &&
                                   engine_.is_channel_aux_unprotected(ir.index)) ? 1u : 0u;
            rep.allows_nonzero = (dsp::insert_point_allows_nonzero_latency(id) ||
                                  (dsp::insert_point_is_foh_channel(id) && !rep.aux_unprotected)) ? 1u : 0u;
            send_reply(fd, CtrlOpcode::ReplyOk, hdr.seq, &rep, sizeof(rep));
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

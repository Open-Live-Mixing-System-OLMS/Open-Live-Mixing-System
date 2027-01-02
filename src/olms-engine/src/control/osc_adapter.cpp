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

#include "control/osc_adapter.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "control/insert_manager.hpp"
#include "graph/mixer_engine.hpp"

namespace olms::control {

namespace {

constexpr uint32_t kSsidChBase   = 1;   // 1..48
constexpr uint32_t kSsidAuxBase  = 49;  // 49..64
constexpr uint32_t kSsidGrpBase  = 65;  // 65..80
constexpr uint32_t kSsidFxBase   = 81;  // 81..88
constexpr uint32_t kSsidMtxBase  = 89;  // 89..96
constexpr uint32_t kSsidMainMix  = 97;
constexpr uint32_t kSsidMaster   = 98;
constexpr uint32_t kSsidTalkback = 99;
constexpr uint32_t kSsidMonitor  = 100;
constexpr uint32_t kSsidMediaA   = 101;
constexpr uint32_t kSsidMediaB   = 102;
constexpr uint32_t kSsidVcaBase  = 103; // 103..114

// liblo wire buffers align 32-bit args on 4-byte boundaries while lo_arg requires 8-byte alignment.
// Use memcpy to avoid UB under UBSan.
float arg_as_float(const char* types, lo_arg** argv, int idx, float def_v = 0.0f) noexcept {
    if (!types || !argv || idx < 0 || !argv[idx]) return def_v;
    switch (types[idx]) {
        case 'f': { float v = 0.0f; std::memcpy(&v, argv[idx], sizeof(v)); return v; }
        case 'd': { double v = 0.0; std::memcpy(&v, argv[idx], sizeof(v)); return static_cast<float>(v); }
        case 'i': { int32_t v = 0; std::memcpy(&v, argv[idx], sizeof(v)); return static_cast<float>(v); }
        case 'h': { int64_t v = 0; std::memcpy(&v, argv[idx], sizeof(v)); return static_cast<float>(v); }
        default: return def_v;
    }
}

int arg_as_int(const char* types, lo_arg** argv, int idx, int def_v = 0) noexcept {
    if (!types || !argv || idx < 0 || !argv[idx]) return def_v;
    switch (types[idx]) {
        case 'i': { int32_t v = 0; std::memcpy(&v, argv[idx], sizeof(v)); return static_cast<int>(v); }
        case 'h': { int64_t v = 0; std::memcpy(&v, argv[idx], sizeof(v)); return static_cast<int>(v); }
        case 'f': { float v = 0.0f; std::memcpy(&v, argv[idx], sizeof(v)); return static_cast<int>(v + (v >= 0.0f ? 0.5f : -0.5f)); }
        case 'd': { double v = 0.0; std::memcpy(&v, argv[idx], sizeof(v)); return static_cast<int>(v + (v >= 0.0 ? 0.5 : -0.5)); }
        default: return def_v;
    }
}

void lo_err_cb(int num, const char* msg, const char* path) noexcept {
    std::fprintf(stderr, "OscAdapter: liblo error %d (%s) at %s\n",
                 num, msg ? msg : "", path ? path : "");
}

float db_to_lin(float db) noexcept {
    if (db <= -90.0f) return 0.0f;
    return std::pow(10.0f, db / 20.0f);
}

} // namespace

OscAdapter::OscAdapter(graph::MixerEngine& engine, InsertManager& inserts) noexcept
    : engine_(engine), inserts_(inserts) {}

OscAdapter::~OscAdapter() {
    stop();
}

float OscAdapter::fader_to_gain(float pos) noexcept {
    if (pos <= 0.0f) return 0.0f;
    pos = std::min(pos, 1.0f);
    // Ardour-style unity near 0.7817 (0 dB), 1.0 -> +6 dB (~2.0)
    if (pos <= 0.7817f) {
        const float t = pos / 0.7817f;
        return t * t;
    }
    const float t = (pos - 0.7817f) / (1.0f - 0.7817f);
    return 1.0f + t * 1.0f;
}

float OscAdapter::gain_to_fader(float gain) noexcept {
    if (gain <= 0.0f) return 0.0f;
    if (gain <= 1.0f) {
        return std::sqrt(gain) * 0.7817f;
    }
    return std::min(1.0f, 0.7817f + (gain - 1.0f) * (1.0f - 0.7817f));
}

bool OscAdapter::start(uint16_t udp_port) noexcept {
    stop();
    char port_str[16]{};
    std::snprintf(port_str, sizeof(port_str), "%u", static_cast<unsigned>(udp_port));
    server_ = lo_server_new_with_proto(port_str, LO_UDP, &lo_err_cb);
    if (!server_) {
        std::fprintf(stderr, "OscAdapter: failed to bind UDP %s\n", port_str);
        return false;
    }
    lo_server_add_method(server_, nullptr, nullptr, &OscAdapter::osc_generic_cb, this);
    port_ = static_cast<uint16_t>(lo_server_get_port(server_));
    return true;
}

void OscAdapter::stop() noexcept {
    for (auto& c : clients_) {
        if (c.addr) {
            lo_address_free(c.addr);
            c.addr = nullptr;
        }
        c.active = false;
    }
    if (server_) {
        lo_server_free(server_);
        server_ = nullptr;
    }
    port_ = 0;
}

int OscAdapter::socket_fd() const noexcept {
    return server_ ? lo_server_get_socket_fd(server_) : -1;
}

void OscAdapter::poll_recv() noexcept {
    if (!server_) return;
    while (lo_server_recv_noblock(server_, 0) > 0) {
    }
}

int OscAdapter::osc_generic_cb(const char* path,
                               const char* types,
                               lo_arg** argv,
                               int argc,
                               lo_message msg,
                               void* user_data) noexcept {
    if (!user_data || !path) return 1;
    static_cast<OscAdapter*>(user_data)->handle_message(path, types ? types : "", argv, argc, msg);
    return 0;
}

std::string OscAdapter::ssid_name(uint32_t ssid) noexcept {
    char buf[32]{};
    if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
        std::snprintf(buf, sizeof(buf), "Ch %02u", ssid - kSsidChBase + 1);
    } else if (ssid >= kSsidAuxBase && ssid < kSsidAuxBase + 16) {
        std::snprintf(buf, sizeof(buf), "Aux %02u", ssid - kSsidAuxBase + 1);
    } else if (ssid >= kSsidGrpBase && ssid < kSsidGrpBase + 16) {
        std::snprintf(buf, sizeof(buf), "Group %02u", ssid - kSsidGrpBase + 1);
    } else if (ssid >= kSsidFxBase && ssid < kSsidFxBase + 8) {
        std::snprintf(buf, sizeof(buf), "FX %02u", ssid - kSsidFxBase + 1);
    } else if (ssid >= kSsidMtxBase && ssid < kSsidMtxBase + 8) {
        std::snprintf(buf, sizeof(buf), "Matrix %02u", ssid - kSsidMtxBase + 1);
    } else if (ssid == kSsidMainMix) {
        return "Main Mix";
    } else if (ssid == kSsidMaster) {
        return "Master";
    } else if (ssid == kSsidTalkback) {
        return "TalkBack";
    } else if (ssid == kSsidMonitor) {
        return "Monitor";
    } else if (ssid == kSsidMediaA) {
        return "Media A";
    } else if (ssid == kSsidMediaB) {
        return "Media B";
    } else if (ssid >= kSsidVcaBase && ssid < kSsidVcaBase + 12) {
        std::snprintf(buf, sizeof(buf), "VCA %02u", ssid - kSsidVcaBase + 1);
    }
    return buf;
}

void OscAdapter::register_client(lo_message msg, int reply_port, int feedback) noexcept {
    lo_address src = lo_message_get_source(msg);
    if (!src) return;
    const char* host = lo_address_get_hostname(src);
    const char* src_port = lo_address_get_port(src);
    if (!host) return;

    char port_buf[16]{};
    if (reply_port > 0 && reply_port < 65536) {
        std::snprintf(port_buf, sizeof(port_buf), "%d", reply_port);
    } else if (src_port) {
        std::snprintf(port_buf, sizeof(port_buf), "%s", src_port);
    } else {
        return;
    }

    Client* slot = nullptr;
    for (auto& c : clients_) {
        if (c.active && c.host == host && c.port == port_buf) {
            slot = &c;
            break;
        }
    }
    if (!slot) {
        for (auto& c : clients_) {
            if (!c.active) {
                slot = &c;
                break;
            }
        }
    }
    if (!slot) slot = &clients_[0];

    if (slot->addr) lo_address_free(slot->addr);
    slot->addr = lo_address_new_with_proto(LO_UDP, (host && host[0]) ? host : "127.0.0.1", port_buf);
    slot->host = host;
    slot->port = port_buf;
    slot->feedback = feedback;
    slot->active = (slot->addr != nullptr);
    if (slot->active) {
        send_surface_dump(*slot);
    }
}

void OscAdapter::send_strip_info(Client& c, uint32_t ssid) noexcept {
    if (!c.active || !c.addr) return;
    const std::string name = ssid_name(ssid);
    char npath[64]{};
    std::snprintf(npath, sizeof(npath), "/strip/name/%u", ssid);
    lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, npath, "s", name.c_str());

    const auto& sc = engine_.stage_scene();
    if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
        const auto& ch = sc.ch[ssid - kSsidChBase];
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/fader", "if", static_cast<int>(ssid), gain_to_fader(ch.fader_gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/mute", "ii", static_cast<int>(ssid), ch.mute ? 1 : 0);
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/solo", "ii", static_cast<int>(ssid), (ch.solo_pfl || ch.solo_afl) ? 1 : 0);
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/pan_stereo_position", "if", static_cast<int>(ssid), ch.pan * 0.5f + 0.5f);
    } else if (ssid == kSsidMaster) {
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/master/fader", "f", gain_to_fader(sc.master.fader_gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/master/mute", "i", sc.master.mute ? 1 : 0);
    }
}

void OscAdapter::send_surface_dump(Client& c) noexcept {
    const uint32_t tier = engine_.active_tier_channels();
    for (uint32_t i = 0; i < tier; ++i) send_strip_info(c, kSsidChBase + i);
    for (uint32_t ssid = kSsidAuxBase; ssid <= kSsidVcaBase + 11; ++ssid) {
        send_strip_info(c, ssid);
    }
}

void OscAdapter::handle_message(const char* path,
                                const char* types,
                                lo_arg** argv,
                                int argc,
                                lo_message msg) noexcept {
    msgs_handled_.fetch_add(1, std::memory_order_relaxed);
    auto& sc = engine_.stage_scene();

    if (std::strcmp(path, "/set_surface") == 0) {
        int fb = (argc >= 2) ? arg_as_int(types, argv, 1, 159) : 159;
        int rport = (argc >= 7) ? arg_as_int(types, argv, 6, 0) : 0;
        register_client(msg, rport, fb);
        return;
    }
    if (std::strcmp(path, "/set_surface/feedback") == 0) {
        if (argc >= 1) {
            const int fb = arg_as_int(types, argv, 0, 159);
            for (auto& c : clients_) {
                if (c.active) c.feedback = fb;
            }
        }
        return;
    }
    if (std::strcmp(path, "/strip/list") == 0) {
        for (auto& c : clients_) {
            if (c.active) send_surface_dump(c);
        }
        return;
    }
    if (std::strcmp(path, "/master/fader") == 0 && argc >= 1) {
        sc.master.fader_gain = fader_to_gain(arg_as_float(types, argv, 0));
        engine_.commit_scene(false);
        return;
    }
    if (std::strcmp(path, "/master/mute") == 0 && argc >= 1) {
        sc.master.mute = (arg_as_int(types, argv, 0) != 0);
        engine_.commit_scene(false);
        return;
    }
    if (std::strcmp(path, "/monitor/fader") == 0 && argc >= 1) {
        sc.monitor.level_gain = fader_to_gain(arg_as_float(types, argv, 0));
        engine_.commit_scene(false);
        return;
    }
    if (std::strcmp(path, "/monitor/mute") == 0 && argc >= 1) {
        sc.monitor.mute = (arg_as_int(types, argv, 0) != 0);
        engine_.commit_scene(false);
        return;
    }
    if (std::strcmp(path, "/monitor/dim") == 0 && argc >= 1) {
        sc.monitor.dim = (arg_as_int(types, argv, 0) != 0);
        engine_.commit_scene(false);
        return;
    }
    if (std::strcmp(path, "/vca/fader") == 0 && argc >= 2) {
        const int idx = arg_as_int(types, argv, 0) - 1;
        if (idx >= 0 && idx < static_cast<int>(kNumVca)) {
            sc.vca[idx].gain = fader_to_gain(arg_as_float(types, argv, 1));
            engine_.commit_scene(false);
        }
        return;
    }
    if (std::strcmp(path, "/vca/mute") == 0 && argc >= 2) {
        const int idx = arg_as_int(types, argv, 0) - 1;
        if (idx >= 0 && idx < static_cast<int>(kNumVca)) {
            sc.vca[idx].mute = (arg_as_int(types, argv, 1) != 0);
            engine_.commit_scene(false);
        }
        return;
    }
    if (std::strcmp(path, "/strip/fader") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const float g = fader_to_gain(arg_as_float(types, argv, 1));
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
            sc.ch[ssid - kSsidChBase].fader_gain = g;
        } else if (ssid >= kSsidAuxBase && ssid < kSsidAuxBase + 16) {
            sc.aux[ssid - kSsidAuxBase].fader_gain = g;
        } else if (ssid >= kSsidGrpBase && ssid < kSsidGrpBase + 16) {
            sc.grp[ssid - kSsidGrpBase].fader_gain = g;
        } else if (ssid >= kSsidMtxBase && ssid < kSsidMtxBase + 8) {
            sc.mtx[ssid - kSsidMtxBase].fader_gain = g;
        } else if (ssid == kSsidMainMix) {
            sc.main_mix.fader_gain = g;
        } else if (ssid == kSsidMaster) {
            sc.master.fader_gain = g;
        } else if (ssid == kSsidTalkback) {
            sc.talkback.fader_gain = g;
        } else if (ssid == kSsidMediaA) {
            sc.media_a.fader_gain = g;
        } else if (ssid == kSsidMediaB) {
            sc.media_b.fader_gain = g;
        } else {
            return;
        }
        engine_.commit_scene(false);
        return;
    }
    if (std::strcmp(path, "/strip/gain") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const float g = std::max(0.0f, arg_as_float(types, argv, 1));
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
            sc.ch[ssid - kSsidChBase].fader_gain = g;
            engine_.commit_scene(false);
        }
        return;
    }
    if (std::strcmp(path, "/strip/trimdB") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const float g = db_to_lin(arg_as_float(types, argv, 1));
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
            sc.ch[ssid - kSsidChBase].trim_gain = g;
            engine_.commit_scene(false);
        }
        return;
    }
    if (std::strcmp(path, "/strip/mute") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const bool m = (arg_as_int(types, argv, 1) != 0);
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
            sc.ch[ssid - kSsidChBase].mute = m;
        } else if (ssid >= kSsidAuxBase && ssid < kSsidAuxBase + 16) {
            sc.aux[ssid - kSsidAuxBase].mute = m;
        } else if (ssid >= kSsidGrpBase && ssid < kSsidGrpBase + 16) {
            sc.grp[ssid - kSsidGrpBase].mute = m;
        } else if (ssid >= kSsidMtxBase && ssid < kSsidMtxBase + 8) {
            sc.mtx[ssid - kSsidMtxBase].mute = m;
        } else if (ssid == kSsidMainMix) {
            sc.main_mix.mute = m;
        } else if (ssid == kSsidMaster) {
            sc.master.mute = m;
        } else if (ssid == kSsidTalkback) {
            sc.talkback.mute = m;
        } else if (ssid == kSsidMediaA) {
            sc.media_a.mute = m;
        } else if (ssid == kSsidMediaB) {
            sc.media_b.mute = m;
        } else {
            return;
        }
        engine_.commit_scene(false);
        return;
    }
    if (std::strcmp(path, "/strip/solo") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const bool s = (arg_as_int(types, argv, 1) != 0);
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
            sc.ch[ssid - kSsidChBase].solo_pfl = s;
            engine_.commit_scene(false);
        }
        return;
    }
    if (std::strcmp(path, "/strip/pan_stereo_position") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const float pos = std::clamp(arg_as_float(types, argv, 1), 0.0f, 1.0f);
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
            sc.ch[ssid - kSsidChBase].pan = pos * 2.0f - 1.0f;
            engine_.commit_scene(false);
        }
        return;
    }
    if (std::strcmp(path, "/strip/send/fader") == 0 && argc >= 3) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const int send_idx = arg_as_int(types, argv, 1) - 1;
        const float g = fader_to_gain(arg_as_float(types, argv, 2));
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48 && send_idx >= 0 && send_idx < 16) {
            const uint32_t ch = ssid - kSsidChBase;
            const uint32_t m_idx = ch * 16u + static_cast<uint32_t>(send_idx);
            if (m_idx < kMaxMatrixSends) {
                sc.matrix_gains[m_idx] = g;
                engine_.commit_scene(true);
            }
        }
        return;
    }
    if (std::strcmp(path, "/strip/plugin/parameter") == 0 && argc >= 4) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const uint32_t param_id = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 2)));
        const float val = arg_as_float(types, argv, 3);
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
            inserts_.set_plugin_param(dsp::InsertPointId::CH_05, ssid - kSsidChBase, param_id, val);
        }
        return;
    }
    if (std::strcmp(path, "/strip/sends") == 0 && argc >= 1) {
        lo_address src = lo_message_get_source(msg);
        if (src) {
            const int ssid = arg_as_int(types, argv, 0);
            lo_send_from(src, server_, LO_TT_IMMEDIATE, "/strip/sends", "ii", ssid, 16);
        }
        return;
    }
    if (std::strcmp(path, "/strip/plugin/list") == 0 && argc >= 1) {
        lo_address src = lo_message_get_source(msg);
        if (src) {
            const int ssid = arg_as_int(types, argv, 0);
            lo_send_from(src, server_, LO_TT_IMMEDIATE, "/strip/plugin/list", "iis", ssid, 1, "olms-strip");
        }
        return;
    }
    if (std::strcmp(path, "/strip/plugin/descriptor") == 0 && argc >= 2) {
        lo_address src = lo_message_get_source(msg);
        if (src) {
            const int ssid = arg_as_int(types, argv, 0);
            const int piid = arg_as_int(types, argv, 1);
            lo_send_from(src, server_, LO_TT_IMMEDIATE, "/strip/plugin/descriptor", "iis", ssid, piid, "OLMS Built-in DSP");
        }
        return;
    }
    if (std::strcmp(path, "/strip/plugin/activate") == 0 ||
        std::strcmp(path, "/strip/plugin/deactivate") == 0) {
        return;
    }
}

void OscAdapter::push_meters() noexcept {
    bool any_client = false;
    for (const auto& c : clients_) {
        if (c.active && c.addr) {
            any_client = true;
            break;
        }
    }
    if (!any_client) return;

    graph::MeterSnapshot snap{};
    if (!engine_.try_read_meters(snap)) return;

    const uint32_t tier = std::min<uint32_t>(engine_.active_tier_channels(), 48);
    for (const auto& c : clients_) {
        if (!c.active || !c.addr) continue;
        for (uint32_t ch = 0; ch < tier; ++ch) {
            lo_send_from(c.addr, server_, LO_TT_IMMEDIATE,
                         "/strip/meter", "if", static_cast<int>(kSsidChBase + ch), snap.ch_peak[ch]);
        }
        const float master_pk = std::max(snap.master_l_peak, snap.master_r_peak);
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE,
                     "/strip/meter", "if", static_cast<int>(kSsidMaster), master_pk);
    }
}

} // namespace olms::control

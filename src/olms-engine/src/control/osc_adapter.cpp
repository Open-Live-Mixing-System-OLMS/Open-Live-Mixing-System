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
#include <cstdarg>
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

float lin_to_db(float lin) noexcept {
    if (lin <= 1e-5f) return -20.0f;
    return std::clamp(20.0f * std::log10(lin), -20.0f, 20.0f);
}

} // namespace

OscAdapter::TierCounts OscAdapter::tier_counts_for(uint32_t ch_tier) noexcept {
    switch (ch_tier) {
        case 8:  return {8,  4,  4,  2, 2, 8,  12};
        case 16: return {16, 8,  8,  4, 4, 12, 24};
        case 24: return {24, 8,  8,  4, 4, 12, 24};
        case 32: return {32, 12, 12, 6, 6, 12, 36};
        case 40: return {40, 16, 16, 8, 8, 12, 48};
        default: return {48, 16, 16, 8, 8, 12, 48};
    }
}

std::string OscAdapter::session_name_str() const noexcept {
    const TierCounts tc = tier_counts_for(engine_.active_tier_channels());
    char buf[48]{};
    std::snprintf(buf, sizeof(buf), "OLMS_%uch_%ubus", tc.ch, tc.total_bus);
    return std::string(buf);
}

OscAdapter::OscAdapter(graph::MixerEngine& engine, InsertManager& inserts) noexcept
    : engine_(engine), inserts_(inserts) {
    for (auto& row : send_fader_cache_) row.fill(0.0f);
    for (auto& row : send_enabled_) row.fill(true);
    for (auto& row : main_mtx_cache_) row.fill(0.0f);
    for (auto& row : main_mtx_enabled_) row.fill(true);
    for (auto& row : tb_aux_cache_) row.fill(0.0f);
    for (auto& row : tb_aux_enabled_) row.fill(true);
}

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

void OscAdapter::broadcast_strip_float(const char* field, uint32_t ssid, float val) noexcept {
    if (!server_) return;
    char path[64]{};
    std::snprintf(path, sizeof(path), "/strip/%s/%u", field, ssid);
    for (const auto& c : clients_) {
        if (c.active && c.addr) {
            lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, path, "f", val);
        }
    }
}

void OscAdapter::broadcast_strip_int(const char* field, uint32_t ssid, int val) noexcept {
    if (!server_) return;
    char path[64]{};
    std::snprintf(path, sizeof(path), "/strip/%s/%u", field, ssid);
    for (const auto& c : clients_) {
        if (c.active && c.addr) {
            lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, path, "i", val);
        }
    }
}

void OscAdapter::broadcast_all(const char* path, const char* types, ...) noexcept {
    if (!server_ || !path || !types) return;
    lo_message msg = lo_message_new();
    if (!msg) return;
    va_list ap;
    va_start(ap, types);
    for (const char* t = types; *t; ++t) {
        switch (*t) {
            case 'i': lo_message_add_int32(msg, va_arg(ap, int)); break;
            case 'f': lo_message_add_float(msg, static_cast<float>(va_arg(ap, double))); break;
            case 's': lo_message_add_string(msg, va_arg(ap, const char*)); break;
            default: break;
        }
    }
    va_end(ap);
    for (const auto& c : clients_) {
        if (c.active && c.addr) {
            lo_send_message_from(c.addr, server_, path, msg);
        }
    }
    lo_message_free(msg);
}

void OscAdapter::send_msg_to_clients_or_src(lo_message src_msg,
                                            const char* path,
                                            lo_message reply_msg,
                                            bool broadcast_only) noexcept {
    if (!server_ || !path || !reply_msg) return;
    bool sent_any = false;
    for (const auto& c : clients_) {
        if (c.active && c.addr) {
            lo_send_message_from(c.addr, server_, path, reply_msg);
            sent_any = true;
        }
    }
    if (!sent_any && !broadcast_only && src_msg) {
        lo_address src = lo_message_get_source(src_msg);
        if (src) {
            lo_send_message_from(src, server_, path, reply_msg);
        }
    }
}

void OscAdapter::send_sends_reply(lo_message src_msg, uint32_t ssid, bool broadcast_only) noexcept {
    lo_message reply = lo_message_new();
    if (!reply) return;
    const TierCounts tc = tier_counts_for(engine_.active_tier_channels());
    lo_message_add_int32(reply, static_cast<int32_t>(ssid));

    if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
        const uint32_t ch = ssid - kSsidChBase;
        for (uint32_t a = 0; a < tc.aux; ++a) {
            char tname[16]{};
            std::snprintf(tname, sizeof(tname), "Aux %02u", a + 1);
            lo_message_add_int32(reply, static_cast<int32_t>(kSsidAuxBase + a));
            lo_message_add_string(reply, tname);
            lo_message_add_int32(reply, static_cast<int32_t>(a + 1));
            lo_message_add_float(reply, gain_to_fader(send_fader_cache_[ch][a]));
            lo_message_add_int32(reply, send_enabled_[ch][a] ? 1 : 0);
        }
    } else if (ssid == kSsidMainMix) {
        for (uint32_t m = 0; m < tc.mtx; ++m) {
            char tname[16]{};
            std::snprintf(tname, sizeof(tname), "Matrix %02u", m + 1);
            lo_message_add_int32(reply, static_cast<int32_t>(kSsidMtxBase + m));
            lo_message_add_string(reply, tname);
            lo_message_add_int32(reply, static_cast<int32_t>(m + 1));
            lo_message_add_float(reply, gain_to_fader(main_mtx_cache_[0][m]));
            lo_message_add_int32(reply, main_mtx_enabled_[0][m] ? 1 : 0);
        }
    } else if (ssid == kSsidTalkback) {
        for (uint32_t a = 0; a < tc.aux; ++a) {
            char tname[16]{};
            std::snprintf(tname, sizeof(tname), "Aux %02u", a + 1);
            lo_message_add_int32(reply, static_cast<int32_t>(kSsidAuxBase + a));
            lo_message_add_string(reply, tname);
            lo_message_add_int32(reply, static_cast<int32_t>(a + 1));
            lo_message_add_float(reply, gain_to_fader(tb_aux_cache_[0][a]));
            lo_message_add_int32(reply, tb_aux_enabled_[0][a] ? 1 : 0);
        }
    }

    send_msg_to_clients_or_src(src_msg, "/strip/sends", reply, broadcast_only);
    lo_message_free(reply);
}

void OscAdapter::send_plugin_list_reply(lo_message src_msg, uint32_t ssid) noexcept {
    lo_message reply = lo_message_new();
    if (!reply) return;
    lo_message_add_int32(reply, static_cast<int32_t>(ssid));

    if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
        lo_message_add_int32(reply, 1);
        lo_message_add_string(reply, "OLMS Gate");
        lo_message_add_int32(reply, 1);
        lo_message_add_int32(reply, 2);
        lo_message_add_string(reply, "OLMS 8-Band PEQ");
        lo_message_add_int32(reply, 1);
        lo_message_add_int32(reply, 3);
        lo_message_add_string(reply, "OLMS Compressor");
        lo_message_add_int32(reply, 1);
    } else if (ssid >= kSsidFxBase && ssid < kSsidFxBase + 8) {
        lo_message_add_int32(reply, 1);
        lo_message_add_string(reply, "OLMS Stereo FX");
        lo_message_add_int32(reply, 1);
    }

    send_msg_to_clients_or_src(src_msg, "/strip/plugin/list", reply, false);
    lo_message_free(reply);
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
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/trimdB", "if", static_cast<int>(ssid), lin_to_db(ch.trim_gain));
    } else if (ssid >= kSsidAuxBase && ssid < kSsidAuxBase + 16) {
        const auto& b = sc.aux[ssid - kSsidAuxBase];
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/fader", "if", static_cast<int>(ssid), gain_to_fader(b.fader_gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/mute", "ii", static_cast<int>(ssid), b.mute ? 1 : 0);
    } else if (ssid >= kSsidGrpBase && ssid < kSsidGrpBase + 16) {
        const auto& b = sc.grp[ssid - kSsidGrpBase];
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/fader", "if", static_cast<int>(ssid), gain_to_fader(b.fader_gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/mute", "ii", static_cast<int>(ssid), b.mute ? 1 : 0);
    } else if (ssid >= kSsidMtxBase && ssid < kSsidMtxBase + 8) {
        const auto& b = sc.mtx[ssid - kSsidMtxBase];
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/fader", "if", static_cast<int>(ssid), gain_to_fader(b.fader_gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/mute", "ii", static_cast<int>(ssid), b.mute ? 1 : 0);
    } else if (ssid == kSsidMainMix) {
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/fader", "if", static_cast<int>(ssid), gain_to_fader(sc.main_mix.fader_gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/mute", "ii", static_cast<int>(ssid), sc.main_mix.mute ? 1 : 0);
    } else if (ssid == kSsidMaster) {
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/master/fader", "f", gain_to_fader(sc.master.fader_gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/master/mute", "i", sc.master.mute ? 1 : 0);
    } else if (ssid == kSsidTalkback) {
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/fader", "if", static_cast<int>(ssid), gain_to_fader(sc.talkback.fader_gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/mute", "ii", static_cast<int>(ssid), sc.talkback.mute ? 1 : 0);
    } else if (ssid == kSsidMonitor) {
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/monitor/fader", "f", gain_to_fader(sc.monitor.level_gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/monitor/mute", "i", sc.monitor.mute ? 1 : 0);
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/monitor/dim", "i", sc.monitor.dim ? 1 : 0);
    } else if (ssid == kSsidMediaA) {
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/fader", "if", static_cast<int>(ssid), gain_to_fader(sc.media_a.fader_gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/mute", "ii", static_cast<int>(ssid), sc.media_a.mute ? 1 : 0);
    } else if (ssid == kSsidMediaB) {
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/fader", "if", static_cast<int>(ssid), gain_to_fader(sc.media_b.fader_gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/strip/mute", "ii", static_cast<int>(ssid), sc.media_b.mute ? 1 : 0);
    } else if (ssid >= kSsidVcaBase && ssid < kSsidVcaBase + 12) {
        const uint32_t v = ssid - kSsidVcaBase;
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/vca/fader", "if", static_cast<int>(v + 1), gain_to_fader(sc.vca[v].gain));
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/vca/mute", "ii", static_cast<int>(v + 1), sc.vca[v].mute ? 1 : 0);
    }
}

void OscAdapter::send_surface_dump(Client& c) noexcept {
    if (!c.active || !c.addr) return;
    const std::string sname = session_name_str();
    lo_send_from(c.addr, server_, LO_TT_IMMEDIATE, "/session_name", "s", sname.c_str());

    const TierCounts tc = tier_counts_for(engine_.active_tier_channels());
    for (uint32_t i = 0; i < tc.ch; ++i) send_strip_info(c, kSsidChBase + i);
    for (uint32_t i = 0; i < tc.aux; ++i) send_strip_info(c, kSsidAuxBase + i);
    for (uint32_t i = 0; i < tc.grp; ++i) send_strip_info(c, kSsidGrpBase + i);
    for (uint32_t i = 0; i < tc.fx; ++i) send_strip_info(c, kSsidFxBase + i);
    for (uint32_t i = 0; i < tc.mtx; ++i) send_strip_info(c, kSsidMtxBase + i);
    for (uint32_t ssid = kSsidMainMix; ssid <= kSsidMediaB; ++ssid) {
        send_strip_info(c, ssid);
    }
    for (uint32_t i = 0; i < tc.vca; ++i) send_strip_info(c, kSsidVcaBase + i);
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
    if (std::strcmp(path, "/session_name") == 0) {
        const std::string sname = session_name_str();
        lo_message reply = lo_message_new();
        if (reply) {
            lo_message_add_string(reply, sname.c_str());
            send_msg_to_clients_or_src(msg, "/session_name", reply, false);
            lo_message_free(reply);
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
        const float pos = std::clamp(arg_as_float(types, argv, 0), 0.0f, 1.0f);
        sc.master.fader_gain = fader_to_gain(pos);
        engine_.commit_scene(false);
        broadcast_all("/master/fader", "f", pos);
        return;
    }
    if (std::strcmp(path, "/master/mute") == 0 && argc >= 1) {
        const int m = (arg_as_int(types, argv, 0) != 0) ? 1 : 0;
        sc.master.mute = (m != 0);
        engine_.commit_scene(false);
        broadcast_all("/master/mute", "i", m);
        return;
    }
    if (std::strcmp(path, "/monitor/fader") == 0 && argc >= 1) {
        const float pos = std::clamp(arg_as_float(types, argv, 0), 0.0f, 1.0f);
        sc.monitor.level_gain = fader_to_gain(pos);
        engine_.commit_scene(false);
        broadcast_all("/monitor/fader", "f", pos);
        return;
    }
    if (std::strcmp(path, "/monitor/mute") == 0 && argc >= 1) {
        const int m = (arg_as_int(types, argv, 0) != 0) ? 1 : 0;
        sc.monitor.mute = (m != 0);
        engine_.commit_scene(false);
        broadcast_all("/monitor/mute", "i", m);
        return;
    }
    if (std::strcmp(path, "/monitor/dim") == 0 && argc >= 1) {
        const int d = (arg_as_int(types, argv, 0) != 0) ? 1 : 0;
        sc.monitor.dim = (d != 0);
        engine_.commit_scene(false);
        broadcast_all("/monitor/dim", "i", d);
        return;
    }
    if (std::strcmp(path, "/vca/fader") == 0 && argc >= 2) {
        const int vca_num = arg_as_int(types, argv, 0);
        const int idx = vca_num - 1;
        if (idx >= 0 && idx < static_cast<int>(kNumVca)) {
            const float pos = std::clamp(arg_as_float(types, argv, 1), 0.0f, 1.0f);
            sc.vca[idx].gain = fader_to_gain(pos);
            engine_.commit_scene(false);
            broadcast_all("/vca/fader", "if", vca_num, pos);
        }
        return;
    }
    if (std::strcmp(path, "/vca/mute") == 0 && argc >= 2) {
        const int vca_num = arg_as_int(types, argv, 0);
        const int idx = vca_num - 1;
        if (idx >= 0 && idx < static_cast<int>(kNumVca)) {
            const int m = (arg_as_int(types, argv, 1) != 0) ? 1 : 0;
            sc.vca[idx].mute = (m != 0);
            engine_.commit_scene(false);
            broadcast_all("/vca/mute", "ii", vca_num, m);
        }
        return;
    }
    if (std::strcmp(path, "/strip/fader") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const float pos = std::clamp(arg_as_float(types, argv, 1), 0.0f, 1.0f);
        const float g = fader_to_gain(pos);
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
            engine_.commit_scene(false);
            broadcast_all("/master/fader", "f", pos);
            return;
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
        broadcast_strip_float("fader", ssid, pos);
        return;
    }
    if (std::strcmp(path, "/strip/gain") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const float g = std::max(0.0f, arg_as_float(types, argv, 1));
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
            sc.ch[ssid - kSsidChBase].fader_gain = g;
            engine_.commit_scene(false);
            broadcast_strip_float("gain", ssid, g);
        }
        return;
    }
    if (std::strcmp(path, "/strip/trimdB") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const float db = std::clamp(arg_as_float(types, argv, 1), -20.0f, 20.0f);
        const float g = db_to_lin(db);
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
            sc.ch[ssid - kSsidChBase].trim_gain = g;
        } else if (ssid >= kSsidAuxBase && ssid < kSsidAuxBase + 16) {
            sc.aux[ssid - kSsidAuxBase].trim_gain = g;
        } else if (ssid >= kSsidGrpBase && ssid < kSsidGrpBase + 16) {
            sc.grp[ssid - kSsidGrpBase].trim_gain = g;
        } else if (ssid >= kSsidMtxBase && ssid < kSsidMtxBase + 8) {
            sc.mtx[ssid - kSsidMtxBase].trim_gain = g;
        } else if (ssid == kSsidMainMix) {
            sc.main_mix.trim_gain = g;
        } else if (ssid == kSsidMaster) {
            sc.master.trim_gain = g;
        } else if (ssid == kSsidTalkback) {
            sc.talkback.trim_gain = g;
        } else if (ssid == kSsidMediaA) {
            sc.media_a.trim_gain = g;
        } else if (ssid == kSsidMediaB) {
            sc.media_b.trim_gain = g;
        } else {
            return;
        }
        engine_.commit_scene(false);
        broadcast_strip_float("trimdB", ssid, db);
        return;
    }
    if (std::strcmp(path, "/strip/mute") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const int mi = (arg_as_int(types, argv, 1) != 0) ? 1 : 0;
        const bool m = (mi != 0);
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
            engine_.commit_scene(false);
            broadcast_all("/master/mute", "i", mi);
            return;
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
        broadcast_strip_int("mute", ssid, mi);
        return;
    }
    if (std::strcmp(path, "/strip/solo") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const int si = (arg_as_int(types, argv, 1) != 0) ? 1 : 0;
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
            sc.ch[ssid - kSsidChBase].solo_pfl = (si != 0);
            engine_.commit_scene(false);
            broadcast_strip_int("solo", ssid, si);
        }
        return;
    }
    if (std::strcmp(path, "/strip/pan_stereo_position") == 0 && argc >= 2) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const float pos = std::clamp(arg_as_float(types, argv, 1), 0.0f, 1.0f);
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48) {
            sc.ch[ssid - kSsidChBase].pan = pos * 2.0f - 1.0f;
            engine_.commit_scene(false);
            broadcast_strip_float("pan_stereo_position", ssid, pos);
        }
        return;
    }
    if (std::strcmp(path, "/strip/send/fader") == 0 && argc >= 3) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const int send_idx = arg_as_int(types, argv, 1) - 1;
        const float pos = std::clamp(arg_as_float(types, argv, 2), 0.0f, 1.0f);
        const float g = fader_to_gain(pos);
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48 && send_idx >= 0 && send_idx < 16) {
            const uint32_t ch = ssid - kSsidChBase;
            send_fader_cache_[ch][send_idx] = g;
            const uint32_t m_idx = ch * 16u + static_cast<uint32_t>(send_idx);
            if (m_idx < kMaxMatrixSends) {
                sc.matrix_gains[m_idx] = send_enabled_[ch][send_idx] ? g : 0.0f;
                engine_.commit_scene(true);
            }
            send_sends_reply(msg, ssid, true);
        } else if (ssid == kSsidMainMix && send_idx >= 0 && send_idx < 8) {
            main_mtx_cache_[0][send_idx] = g;
            send_sends_reply(msg, ssid, true);
        } else if (ssid == kSsidTalkback && send_idx >= 0 && send_idx < 16) {
            tb_aux_cache_[0][send_idx] = g;
            send_sends_reply(msg, ssid, true);
        }
        return;
    }
    if (std::strcmp(path, "/strip/send/enable") == 0 && argc >= 3) {
        const uint32_t ssid = static_cast<uint32_t>(std::max(0, arg_as_int(types, argv, 0)));
        const int send_idx = arg_as_int(types, argv, 1) - 1;
        const bool en = (arg_as_int(types, argv, 2) != 0);
        if (ssid >= kSsidChBase && ssid < kSsidChBase + 48 && send_idx >= 0 && send_idx < 16) {
            const uint32_t ch = ssid - kSsidChBase;
            send_enabled_[ch][send_idx] = en;
            const uint32_t m_idx = ch * 16u + static_cast<uint32_t>(send_idx);
            if (m_idx < kMaxMatrixSends) {
                sc.matrix_gains[m_idx] = en ? send_fader_cache_[ch][send_idx] : 0.0f;
                engine_.commit_scene(true);
            }
            send_sends_reply(msg, ssid, true);
        } else if (ssid == kSsidMainMix && send_idx >= 0 && send_idx < 8) {
            main_mtx_enabled_[0][send_idx] = en;
            send_sends_reply(msg, ssid, true);
        } else if (ssid == kSsidTalkback && send_idx >= 0 && send_idx < 16) {
            tb_aux_enabled_[0][send_idx] = en;
            send_sends_reply(msg, ssid, true);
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
        const int raw = arg_as_int(types, argv, 0);
        if (raw > 0) send_sends_reply(msg, static_cast<uint32_t>(raw), false);
        return;
    }
    if (std::strcmp(path, "/strip/plugin/list") == 0 && argc >= 1) {
        const int raw = arg_as_int(types, argv, 0);
        if (raw > 0) send_plugin_list_reply(msg, static_cast<uint32_t>(raw));
        return;
    }
    if (std::strcmp(path, "/strip/plugin/descriptor") == 0 && argc >= 2) {
        const int ssid = arg_as_int(types, argv, 0);
        const int piid = arg_as_int(types, argv, 1);
        lo_message reply = lo_message_new();
        if (reply) {
            lo_message_add_int32(reply, ssid);
            lo_message_add_int32(reply, piid);
            send_msg_to_clients_or_src(msg, "/strip/plugin/descriptor_end", reply, false);
            lo_message_free(reply);
        }
        return;
    }
    if (std::strcmp(path, "/olms/net_insert/enable") == 0 && argc >= 2) {
        const int slot = arg_as_int(types, argv, 0);
        const bool en = (arg_as_int(types, argv, 1) != 0);
        if (slot >= 0 && slot < static_cast<int>(graph::MixerEngine::kNumFx)) {
            engine_.set_net_insert_enabled(static_cast<uint32_t>(slot), en);
        }
        return;
    }
    if (std::strcmp(path, "/olms/net_insert/health") == 0 && argc >= 3) {
        const int slot = arg_as_int(types, argv, 0);
        const bool pri_ok = (arg_as_int(types, argv, 1) != 0);
        const bool stb_ok = (arg_as_int(types, argv, 2) != 0);
        if (slot >= 0 && slot < static_cast<int>(graph::MixerEngine::kNumFx)) {
            engine_.set_net_insert_health(static_cast<uint32_t>(slot), pri_ok, stb_ok);
        }
        return;
    }
    // Dormant ADR-014 OSC hooks for scripting & verification
    if (std::strcmp(path, "/olms/ch/mon_split") == 0 && argc >= 2) {
        const int ch = arg_as_int(types, argv, 0) - 1;
        const bool en = (arg_as_int(types, argv, 1) != 0);
        if (ch >= 0 && ch < static_cast<int>(kNumChannels)) {
            sc.ch[ch].mon_split_enabled = en;
            if (en) sc.ch[ch].aux_tap = AuxTapPoint::MonBranch;
            else if (sc.ch[ch].aux_tap == AuxTapPoint::MonBranch) sc.ch[ch].aux_tap = AuxTapPoint::PostInsert;
            engine_.commit_scene(false);
        }
        return;
    }
    if (std::strcmp(path, "/olms/ch/mon_clone") == 0 && argc >= 1) {
        const int ch = arg_as_int(types, argv, 0);
        if (ch == 0) {
            engine_.clone_all_foh_to_mon();
            engine_.commit_scene(false);
        } else if (ch >= 1 && ch <= static_cast<int>(kNumChannels)) {
            engine_.clone_foh_to_mon(static_cast<uint32_t>(ch - 1));
            engine_.commit_scene(false);
        }
        return;
    }
    if (std::strcmp(path, "/olms/ch/aux_tap") == 0 && argc >= 2) {
        const int ch = arg_as_int(types, argv, 0) - 1;
        const int tap = std::clamp(arg_as_int(types, argv, 1), 0, 2);
        if (ch >= 0 && ch < static_cast<int>(kNumChannels)) {
            sc.ch[ch].aux_tap = static_cast<AuxTapPoint>(tap);
            engine_.commit_scene(false);
        }
        return;
    }
    if (std::strcmp(path, "/olms/console/mode") == 0 && argc >= 1) {
        const bool dual = (arg_as_int(types, argv, 0) != 0);
        sc.console_mode = dual ? ConsoleMode::DualEngineer : ConsoleMode::SingleEngineer;
        sc.monitor_b_active = dual;
        sc.talkback_b.active = dual;
        engine_.commit_scene(false);
        return;
    }
    if (std::strcmp(path, "/olms/intercom/foh_to_mon") == 0 && argc >= 1) {
        sc.intercom_foh_to_mon = (arg_as_int(types, argv, 0) != 0);
        engine_.commit_scene(false);
        return;
    }
    if (std::strcmp(path, "/olms/intercom/mon_to_foh") == 0 && argc >= 1) {
        sc.intercom_mon_to_foh = (arg_as_int(types, argv, 0) != 0);
        engine_.commit_scene(false);
        return;
    }
    // Slave Pre-DSP tap selector & mirrorable FOH/MON strip DSP OSC hooks
    if (std::strcmp(path, "/olms/ch/slave_tap") == 0 && argc >= 2) {
        const int ch = arg_as_int(types, argv, 0) - 1;
        const bool post_fx = (arg_as_int(types, argv, 1) != 0);
        if (ch >= 0 && ch < static_cast<int>(kNumChannels)) {
            sc.ch[ch].slave_tap = post_fx ? SlaveTapPoint::PostInstrumentFx : SlaveTapPoint::PreDsp;
            engine_.commit_scene(false);
        }
        return;
    }
    const bool is_foh_dsp = (std::strncmp(path, "/olms/ch/", 9) == 0);
    const bool is_mon_dsp = (std::strncmp(path, "/olms/mon_ch/", 13) == 0);
    if ((is_foh_dsp || is_mon_dsp) && argc >= 2) {
        const char* sub = is_foh_dsp ? (path + 9) : (path + 13);
        const int ch = arg_as_int(types, argv, 0) - 1;
        if (ch >= 0 && ch < static_cast<int>(kNumChannels)) {
            float& trim = is_foh_dsp ? sc.ch[ch].trim_gain : sc.ch[ch].mon.trim_gain;
            bool& pol = is_foh_dsp ? sc.ch[ch].polarity_invert : sc.ch[ch].mon.polarity_invert;
            StripOrder& ord = is_foh_dsp ? sc.ch[ch].order : sc.ch[ch].mon.order;
            HpfLpfConfig& hp = is_foh_dsp ? sc.ch[ch].hpf_lpf : sc.ch[ch].mon.hpf_lpf;
            StripDspConfig& dsp = is_foh_dsp ? sc.ch[ch].dsp : sc.ch[ch].mon.dsp;
            bool handled = true;
            if (std::strcmp(sub, "trim") == 0) {
                trim = std::clamp(arg_as_float(types, argv, 1), 0.0f, 10.0f);
            } else if (std::strcmp(sub, "polarity") == 0) {
                pol = (arg_as_int(types, argv, 1) != 0);
            } else if (std::strcmp(sub, "order") == 0) {
                ord = static_cast<StripOrder>(std::clamp(arg_as_int(types, argv, 1), 0, 5));
            } else if (std::strcmp(sub, "hpf") == 0 && argc >= 4) {
                hp.hpf_enabled = (arg_as_int(types, argv, 1) != 0);
                hp.hpf_freq = std::clamp(arg_as_float(types, argv, 2), 20.0f, 2000.0f);
                hp.hpf_slope = (arg_as_int(types, argv, 3) >= 2) ? 2 : 1;
            } else if (std::strcmp(sub, "lpf") == 0 && argc >= 4) {
                hp.lpf_enabled = (arg_as_int(types, argv, 1) != 0);
                hp.lpf_freq = std::clamp(arg_as_float(types, argv, 2), 1000.0f, 22000.0f);
                hp.lpf_slope = (arg_as_int(types, argv, 3) >= 2) ? 2 : 1;
            } else if (std::strcmp(sub, "gate") == 0 && argc >= 7) {
                dsp.gate.open_db = std::clamp(arg_as_float(types, argv, 1), -90.0f, 0.0f);
                dsp.gate.close_db = std::clamp(arg_as_float(types, argv, 2), -96.0f, 0.0f);
                dsp.gate.reduction_db = std::clamp(arg_as_float(types, argv, 3), -90.0f, 0.0f);
                dsp.gate.attack_ms = std::clamp(arg_as_float(types, argv, 4), 0.05f, 200.0f);
                dsp.gate.hold_ms = std::clamp(arg_as_float(types, argv, 5), 0.0f, 2000.0f);
                dsp.gate.release_ms = std::clamp(arg_as_float(types, argv, 6), 1.0f, 5000.0f);
            } else if (std::strcmp(sub, "comp") == 0 && argc >= 7) {
                dsp.comp.thresh_db = std::clamp(arg_as_float(types, argv, 1), -60.0f, 0.0f);
                dsp.comp.knee_db = std::clamp(arg_as_float(types, argv, 2), 0.0f, 24.0f);
                dsp.comp.ratio = std::clamp(arg_as_float(types, argv, 3), 1.0f, 20.0f);
                dsp.comp.attack_ms = std::clamp(arg_as_float(types, argv, 4), 0.05f, 200.0f);
                dsp.comp.release_ms = std::clamp(arg_as_float(types, argv, 5), 1.0f, 5000.0f);
                dsp.comp.hold_ms = std::clamp(arg_as_float(types, argv, 6), 0.0f, 2000.0f);
            } else if (std::strcmp(sub, "eq") == 0 && argc >= 7) {
                const int band = arg_as_int(types, argv, 1);
                if (band >= 0 && band < 8) {
                    dsp.eq[band].enabled = (arg_as_int(types, argv, 2) != 0);
                    dsp.eq[band].mode = static_cast<uint8_t>(std::clamp(arg_as_int(types, argv, 3), 0, 7));
                    dsp.eq[band].freq = std::clamp(arg_as_float(types, argv, 4), 20.0f, 22000.0f);
                    dsp.eq[band].gain_db = std::clamp(arg_as_float(types, argv, 5), -24.0f, 24.0f);
                    dsp.eq[band].q = std::clamp(arg_as_float(types, argv, 6), 0.1f, 20.0f);
                } else {
                    handled = false;
                }
            } else {
                handled = false;
            }
            if (handled) {
                engine_.commit_scene(false);
                return;
            }
        }
    }
    // Block 3 Sidechain OSC paths: /strip/{gate,comp}/sc/{mode,freq,q,listen,duck,range,source,tap}
    if (std::strncmp(path, "/strip/gate/sc/", 15) == 0 && argc >= 2) {
        const char* param = path + 15;
        const int ch = arg_as_int(types, argv, 0) - 1;
        if (ch >= 0 && ch < static_cast<int>(kNumChannels)) {
            auto& gsc = sc.ch[ch].gate_sc;
            bool ok = true;
            if (std::strcmp(param, "mode") == 0) gsc.filter_mode = static_cast<ScFilterMode>(std::clamp(arg_as_int(types, argv, 1), 0, 3));
            else if (std::strcmp(param, "freq") == 0) gsc.freq_hz = std::clamp(arg_as_float(types, argv, 1), 20.0f, 20000.0f);
            else if (std::strcmp(param, "q") == 0) gsc.q = std::clamp(arg_as_float(types, argv, 1), 0.3f, 10.0f);
            else if (std::strcmp(param, "listen") == 0) gsc.listen = (arg_as_int(types, argv, 1) != 0);
            else if (std::strcmp(param, "duck") == 0) gsc.duck = (arg_as_int(types, argv, 1) != 0);
            else if (std::strcmp(param, "source") == 0) {
                const int s = arg_as_int(types, argv, 1);
                if (s >= 0 && s <= 255 && is_valid_sc_source(static_cast<uint8_t>(s))) gsc.source = static_cast<uint8_t>(s);
                else ok = false;
            } else if (std::strcmp(param, "tap") == 0) gsc.tap = (arg_as_int(types, argv, 1) != 0) ? ScTapMode::PostDsp : ScTapMode::PreDsp;
            else ok = false;
            if (ok) engine_.commit_scene(false);
        }
        return;
    }
    if (std::strncmp(path, "/strip/comp/sc/", 15) == 0 && argc >= 2) {
        const char* param = path + 15;
        const int ch = arg_as_int(types, argv, 0) - 1;
        if (ch >= 0 && ch < static_cast<int>(kNumChannels)) {
            auto& csc = sc.ch[ch].comp_sc;
            bool ok = true;
            if (std::strcmp(param, "mode") == 0) csc.filter_mode = static_cast<ScFilterMode>(std::clamp(arg_as_int(types, argv, 1), 0, 3));
            else if (std::strcmp(param, "freq") == 0) csc.freq_hz = std::clamp(arg_as_float(types, argv, 1), 20.0f, 20000.0f);
            else if (std::strcmp(param, "q") == 0) csc.q = std::clamp(arg_as_float(types, argv, 1), 0.3f, 10.0f);
            else if (std::strcmp(param, "listen") == 0) csc.listen = (arg_as_int(types, argv, 1) != 0);
            else if (std::strcmp(param, "range") == 0) csc.range_db = std::clamp(arg_as_float(types, argv, 1), -60.0f, 0.0f);
            else if (std::strcmp(param, "source") == 0) {
                const int s = arg_as_int(types, argv, 1);
                if (s >= 0 && s <= 255 && is_valid_sc_source(static_cast<uint8_t>(s))) csc.source = static_cast<uint8_t>(s);
                else ok = false;
            } else if (std::strcmp(param, "tap") == 0) csc.tap = (arg_as_int(types, argv, 1) != 0) ? ScTapMode::PostDsp : ScTapMode::PreDsp;
            else ok = false;
            if (ok) engine_.commit_scene(false);
        }
        return;
    }
    if (std::strcmp(path, "/olms/tempo/bpm") == 0 && argc >= 1) {
        sc.global_bpm = std::clamp(arg_as_float(types, argv, 0), 30.0f, 300.0f);
        engine_.commit_scene(false);
        return;
    }
    if (std::strncmp(path, "/olms/fx/", 9) == 0 && argc >= 2) {
        const char* param = path + 9;
        const int slot = arg_as_int(types, argv, 0) - 1;
        if (slot >= 0 && slot < static_cast<int>(kNumFx)) {
            bool ok = true;
            if (std::strcmp(param, "tempo_sync") == 0) sc.fx_tempo[slot].tempo_sync = (arg_as_int(types, argv, 1) != 0);
            else if (std::strcmp(param, "subdiv") == 0) sc.fx_tempo[slot].subdiv = static_cast<FxSubdivision>(std::clamp(arg_as_int(types, argv, 1), 0, 4));
            else if (std::strcmp(param, "delay_ms") == 0) sc.fx_tempo[slot].delay_ms = std::clamp(arg_as_float(types, argv, 1), 10.0f, 2500.0f);
            else if (std::strcmp(param, "feedback") == 0) sc.fx_tempo[slot].feedback = std::clamp(arg_as_float(types, argv, 1), 0.0f, 0.95f);
            else ok = false;
            if (ok) engine_.commit_scene(false);
        }
        return;
    }
    if (std::strcmp(path, "/olms/aux/assign_mon") == 0 && argc >= 2) {
        const int aux = arg_as_int(types, argv, 0) - 1;
        const bool is_mon = (arg_as_int(types, argv, 1) != 0);
        if (aux >= 0 && aux < static_cast<int>(kNumAux)) {
            if (is_mon) sc.aux_mon_mask |= static_cast<uint16_t>(1u << aux);
            else sc.aux_mon_mask &= static_cast<uint16_t>(~(1u << aux));
            engine_.commit_scene(false);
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
        lo_send_from(c.addr, server_, LO_TT_IMMEDIATE,
                     "/master/meter", "f", master_pk);
    }
}

} // namespace olms::control

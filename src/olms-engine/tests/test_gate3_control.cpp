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
#include "control/control_protocol.hpp"
#include "control/insert_manager.hpp"
#include "control/shm_meter_bridge.hpp"
#include "graph/mixer_engine.hpp"

#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <lo/lo.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

std::string dirname_of(const char* path) {
    if (!path) return ".";
    std::string s(path);
    const size_t pos = s.find_last_of('/');
    if (pos == std::string::npos) return ".";
    return (pos == 0) ? "/" : s.substr(0, pos);
}

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::fprintf(stderr, "[FAIL] %s (line %d)\n", msg, __LINE__);  \
            return 1;                                                      \
        }                                                                  \
    } while (0)

bool unix_rpc(int fd,
              olms::control::CtrlOpcode op,
              uint32_t seq,
              const void* payload,
              uint32_t len,
              olms::control::CtrlHeader& out_hdr,
              std::vector<uint8_t>& out_payload) {
    olms::control::CtrlHeader h{};
    h.magic = olms::control::kCtrlMagic;
    h.version = olms::control::kCtrlVersion;
    h.opcode = static_cast<uint16_t>(op);
    h.seq = seq;
    h.payload_len = len;
    if (send(fd, &h, sizeof(h), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(h))) return false;
    if (payload && len > 0) {
        if (send(fd, payload, len, MSG_NOSIGNAL) != static_cast<ssize_t>(len)) return false;
    }
    if (recv(fd, &out_hdr, sizeof(out_hdr), MSG_WAITALL) != static_cast<ssize_t>(sizeof(out_hdr))) return false;
    out_payload.resize(out_hdr.payload_len);
    if (out_hdr.payload_len > 0) {
        if (recv(fd, out_payload.data(), out_hdr.payload_len, MSG_WAITALL) !=
            static_cast<ssize_t>(out_hdr.payload_len)) return false;
    }
    return true;
}

std::atomic<int> g_osc_names{0};
std::atomic<int> g_osc_meters{0};
std::atomic<int> g_osc_session{0};
std::atomic<int> g_osc_trim_echo{0};
std::atomic<int> g_osc_sends_ok{0};
std::atomic<int> g_osc_plugin_list_ok{0};
std::atomic<int> g_osc_master_echo{0};

int osc_reply_cb(const char* path, const char* types, lo_arg**, int argc, lo_message, void*) {
    if (std::strncmp(path, "/strip/name/", 12) == 0) {
        g_osc_names.fetch_add(1, std::memory_order_relaxed);
    } else if (std::strcmp(path, "/strip/meter") == 0) {
        g_osc_meters.fetch_add(1, std::memory_order_relaxed);
    } else if (std::strcmp(path, "/session_name") == 0 && argc >= 1 && types && types[0] == 's') {
        g_osc_session.fetch_add(1, std::memory_order_relaxed);
    } else if (std::strcmp(path, "/strip/trimdB/1") == 0 && argc >= 1) {
        g_osc_trim_echo.fetch_add(1, std::memory_order_relaxed);
    } else if (std::strcmp(path, "/strip/sends") == 0 && argc >= 6 && ((argc - 1) % 5 == 0)) {
        g_osc_sends_ok.fetch_add(1, std::memory_order_relaxed);
    } else if (std::strcmp(path, "/strip/plugin/list") == 0 && argc >= 4 && ((argc - 1) % 3 == 0)) {
        g_osc_plugin_list_ok.fetch_add(1, std::memory_order_relaxed);
    } else if (std::strcmp(path, "/master/fader") == 0 || std::strcmp(path, "/master/mute") == 0) {
        g_osc_master_echo.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

} // namespace

int main(int, char** argv) {
    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBlock = 64;
    const std::string bin_dir = dirname_of(argv[0]);
    const std::string gain_clap = bin_dir + "/olms_test_gain.clap";
    const std::string sock_path = "/tmp/olms-test-gate3.sock";
    const std::string shm_name = "/olms-test-gate3-meters";

    olms::graph::EngineConfig ecfg{};
    ecfg.sample_rate = kSr;
    ecfg.max_block = kBlock;
    ecfg.dual_core = false;
    ecfg.initial_mode = olms::control::EngineMode::SHOW;

    olms::graph::MixerEngine engine;
    CHECK(engine.init(ecfg), "MixerEngine init failed");

    olms::control::ShmMeterBridge shm_writer;
    CHECK(shm_writer.open_writer(shm_name, kSr), "ShmMeterBridge open_writer failed");
    engine.set_shm_meter_bridge(&shm_writer);

    olms::control::InsertManager inserts(engine, kSr, kBlock);
    inserts.set_sandbox_bin(bin_dir + "/olms-plugin-sandbox");

    olms::control::ControlHubServer server(engine, inserts);
    olms::control::ControlServerConfig scfg{};
    scfg.osc_port = 13819; // isolated test port (never collide with 3819)
    scfg.unix_sock_path = sock_path;
    scfg.meter_hz = 25;
    scfg.core_id = 0;
    CHECK(server.start(scfg), "ControlHubServer start failed");

    // 1. liblo OSC round-trip + /set_surface handshake + meter feedback
    {
        lo_server reply_srv = lo_server_new_with_proto("13820", LO_UDP, nullptr);
        CHECK(reply_srv != nullptr, "OSC reply server failed");
        int rbuf = 2 * 1024 * 1024; setsockopt(lo_server_get_socket_fd(reply_srv), SOL_SOCKET, SO_RCVBUF, &rbuf, sizeof(rbuf));
        lo_server_add_method(reply_srv, nullptr, nullptr, &osc_reply_cb, nullptr);

        lo_address dst = lo_address_new_with_proto(LO_UDP, "127.0.0.1", "13819");
        lo_send(dst, "/set_surface", "iiiiiii", 8, 159, 0, 0, 0, 0, 13820);
        lo_send(dst, "/strip/fader", "if", 1, 0.5f);
        lo_send(dst, "/strip/mute", "ii", 2, 1);
        lo_send(dst, "/strip/trimdB", "if", 1, 3.0f);
        lo_send(dst, "/strip/send/fader", "iif", 1, 1, 0.5f);
        lo_send(dst, "/strip/send/enable", "iii", 1, 1, 0);
        lo_send(dst, "/strip/sends", "i", 1);
        lo_send(dst, "/strip/plugin/list", "i", 1);
        lo_send(dst, "/master/fader", "f", 0.6f);
        lo_send(dst, "/master/mute", "i", 0);
        std::system("/usr/bin/oscsend 127.0.0.1 13819 /strip/mute ii 3 1 >/dev/null 2>&1");

        // Pump a few audio blocks so meters update and OSC thread pushes them
        std::vector<float> zero(kBlock, 0.25f);
        const float* ins[48]{};
        for (int c = 0; c < 48; ++c) ins[c] = zero.data();
        float out_l[kBlock]{}, out_r[kBlock]{};
        for (int b = 0; b < 30; ++b) {
            engine.process_block(ins, out_l, out_r, kBlock);
        }

        for (int tick = 0; tick < 8; ++tick) {
            while (lo_server_recv_noblock(reply_srv, 0) > 0) {}
            usleep(15000);
        }
        while (lo_server_recv_noblock(reply_srv, 5) > 0) {}
        lo_address_free(dst);
        lo_server_free(reply_srv);

        CHECK(g_osc_names.load() >= 48, "OSC /set_surface did not return strip names");
        CHECK(g_osc_meters.load() >= 10, "OSC did not push throttled meters");
        CHECK(g_osc_session.load() >= 1, "OSC /session_name missing");
        CHECK(g_osc_trim_echo.load() >= 1, "OSC /strip/trimdB echo missing");
        CHECK(g_osc_sends_ok.load() >= 1, "OSC /strip/sends 5-tuple missing");
        CHECK(g_osc_plugin_list_ok.load() >= 1, "OSC /strip/plugin/list 3-tuple missing");
        CHECK(g_osc_master_echo.load() >= 2, "OSC /master fader/mute echo missing");
        CHECK(engine.committed_scene_generation() >= 4, "OSC did not commit expected scene updates");
        std::fprintf(stdout, "[PASS] OSC liblo: names=%d meters=%d osc_msgs=%u\n",
                     g_osc_names.load(), g_osc_meters.load(), server.osc_msgs_handled());
    }

    // 2. Binary AF_UNIX control socket round-trip
    {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(fd >= 0, "client socket failed");
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
        CHECK(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "connect failed");

        olms::control::CtrlHeader rh{};
        std::vector<uint8_t> rp;
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::Hello, 1, nullptr, 0, rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk),
              "HELLO failed");

        olms::control::SetParamPayload sp{};
        sp.param_id = olms::control::make_param_id(olms::control::ParamDomain::Channel,
                                                   0, 0, olms::control::ParamField::FaderGain);
        sp.value = 0.75f;
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::SetParam, 2, &sp, sizeof(sp), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk),
              "SET_PARAM failed");

        olms::control::CommitScenePayload cp{0};
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::CommitScene, 3, &cp, sizeof(cp), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk),
              "COMMIT_SCENE failed");

        // SHOW mode must reject AttachInsert
        olms::control::AttachInsertPayload ap{};
        ap.insert_id = static_cast<uint16_t>(olms::dsp::InsertPointId::CH_05);
        ap.index = 0;
        ap.format = 1; // CLAP
        std::strncpy(ap.path_or_uri, gain_clap.c_str(), sizeof(ap.path_or_uri) - 1);
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::AttachInsert, 4, &ap, sizeof(ap), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyErr),
              "ATTACH_INSERT in SHOW must fail");

        // Switch to CONFIG mode -> AttachInsert succeeds
        olms::control::SetModePayload mp{1};
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::SetMode, 5, &mp, sizeof(mp), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk),
              "SET_MODE CONFIG failed");
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::AttachInsert, 6, &ap, sizeof(ap), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk),
              "ATTACH_INSERT in CONFIG failed");

        // Detach + summary
        olms::control::DetachInsertPayload dp{ap.insert_id, 0};
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::DetachInsert, 7, &dp, sizeof(dp), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk),
              "DETACH_INSERT failed");
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::GetStateSummary, 8, nullptr, 0, rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk) &&
                  rp.size() == sizeof(olms::control::StateSummaryPayload),
              "GET_STATE_SUMMARY failed");

        // Phase B: ParamDomain::Send (ch 2 -> aux 3), PanLaw, and GetSceneChunk (kinds 1..5)
        olms::control::SetParamPayload snd_p{};
        snd_p.param_id = olms::control::make_param_id(
            olms::control::ParamDomain::Send, 2, 3, olms::control::ParamField::SendGain);
        snd_p.value = 0.42f;
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::SetParam, 9, &snd_p, sizeof(snd_p), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk),
              "SET_PARAM SendGain failed");

        olms::control::SetParamPayload pl_p{};
        pl_p.param_id = olms::control::make_param_id(
            olms::control::ParamDomain::Master, 0, 0, olms::control::ParamField::PanLaw);
        pl_p.value = 2.0f; // -6.0 dB
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::SetParam, 10, &pl_p, sizeof(pl_p), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk),
              "SET_PARAM PanLaw failed");

        olms::control::CommitScenePayload cp_mx{1};
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::CommitScene, 11, &cp_mx, sizeof(cp_mx), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk),
              "COMMIT_SCENE with matrix failed");

        olms::control::GetSceneChunkReq creq{static_cast<uint32_t>(olms::control::SceneChunkKind::Channels), 0, 48};
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::GetSceneChunk, 12, &creq, sizeof(creq), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk) &&
                  rp.size() == sizeof(olms::control::GetSceneChunkReplyHeader) + 48 * sizeof(olms::control::ChannelStateItem),
              "GetSceneChunk Channels failed");
        olms::control::ChannelStateItem ch0{};
        std::memcpy(&ch0, rp.data() + sizeof(olms::control::GetSceneChunkReplyHeader), sizeof(ch0));
        CHECK(std::fabs(ch0.fader_gain - 0.75f) < 1e-4f, "GetSceneChunk ch0 fader mismatch");

        creq = {static_cast<uint32_t>(olms::control::SceneChunkKind::Buses), 0, 45};
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::GetSceneChunk, 13, &creq, sizeof(creq), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk) &&
                  rp.size() == sizeof(olms::control::GetSceneChunkReplyHeader) + 45 * sizeof(olms::control::BusStateItem),
              "GetSceneChunk Buses failed");

        creq = {static_cast<uint32_t>(olms::control::SceneChunkKind::Global), 0, 1};
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::GetSceneChunk, 14, &creq, sizeof(creq), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk) &&
                  rp.size() == sizeof(olms::control::GetSceneChunkReplyHeader) + sizeof(olms::control::GlobalSceneState),
              "GetSceneChunk Global failed");
        olms::control::GlobalSceneState gs{};
        std::memcpy(&gs, rp.data() + sizeof(olms::control::GetSceneChunkReplyHeader), sizeof(gs));
        CHECK(gs.global_pan_law == 2u, "GetSceneChunk Global pan_law mismatch");

        creq = {static_cast<uint32_t>(olms::control::SceneChunkKind::MatrixGains), 0, 400};
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::GetSceneChunk, 15, &creq, sizeof(creq), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk),
              "GetSceneChunk MatrixGains failed");

        creq = {static_cast<uint32_t>(olms::control::SceneChunkKind::ChAuxSends), 0, 384};
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::GetSceneChunk, 16, &creq, sizeof(creq), rh, rp) &&
                  rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk) &&
                  rp.size() == sizeof(olms::control::GetSceneChunkReplyHeader) + 384 * sizeof(float),
              "GetSceneChunk ChAuxSends failed");
        float s_val = 0.0f;
        std::memcpy(&s_val, rp.data() + sizeof(olms::control::GetSceneChunkReplyHeader) + (2 * 16 + 3) * sizeof(float), sizeof(float));
        CHECK(std::fabs(s_val - 0.42f) < 1e-4f, "GetSceneChunk ChAuxSends[2,3] mismatch");
        close(fd);
        std::fprintf(stdout, "[PASS] AF_UNIX binary v1: ctrl_msgs=%u, SHOW lock & attach/detach OK\n",
                     server.ctrl_msgs_handled());
    }

    // 3. Cross-process POSIX SHM SeqLock metering (100,000 reads + SIGKILL reader resilience)
    {
        std::atomic<bool> stop_pub{false};
        const pid_t rpid = fork();
        CHECK(rpid >= 0, "fork reader failed");
        if (rpid == 0) {
            olms::control::ShmMeterReader reader;
            if (!reader.open_reader(shm_name)) _exit(2);
            olms::control::ShmMeterPayload snap{};
            int ok_reads = 0;
            uint64_t last_blk = 0;
            for (int i = 0; i < 100000; ++i) {
                if (reader.try_read(snap)) {
                    if (snap.block_counter < last_blk) _exit(3); // torn/regressed read!
                    last_blk = snap.block_counter;
                    ++ok_reads;
                }
            }
            reader.close();
            _exit(ok_reads > 0 ? 0 : 4);
        }

        std::vector<float> sig(kBlock, 0.2f);
        const float* ins[48]{};
        for (int c = 0; c < 48; ++c) ins[c] = sig.data();
        float out_l[kBlock]{}, out_r[kBlock]{};
        for (int b = 0; b < 500; ++b) {
            engine.process_block(ins, out_l, out_r, kBlock);
        }

        int status = 0;
        CHECK(waitpid(rpid, &status, 0) == rpid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "SHM SeqLock reader failed or saw torn read");

        // Kill a second reader mid-flight and confirm engine stays healthy
        const pid_t kpid = fork();
        if (kpid == 0) {
            olms::control::ShmMeterReader reader;
            reader.open_reader(shm_name);
            olms::control::ShmMeterPayload snap{};
            while (true) reader.try_read(snap);
        }
        usleep(5000);
        kill(kpid, SIGKILL);
        waitpid(kpid, &status, 0);
        for (int b = 0; b < 50; ++b) {
            engine.process_block(ins, out_l, out_r, kBlock);
        }
        (void)stop_pub;
        std::fprintf(stdout, "[PASS] SHM SeqLock cross-process: 100k reads, 0 torn, SIGKILL-safe\n");
    }

    // 4. P2-06: Media A/B sends, Main Mix detach, EQ bypass & RF64/VSC transport opcodes
    {
        setenv("OLMS_ALLOW_TMP_REC", "1", 1);
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(fd >= 0, "P2-06 unix socket failed");
        sockaddr_un sun{};
        sun.sun_family = AF_UNIX;
        std::strncpy(sun.sun_path, sock_path.c_str(), sizeof(sun.sun_path) - 1);
        CHECK(connect(fd, reinterpret_cast<sockaddr*>(&sun), sizeof(sun)) == 0, "P2-06 unix connect failed");

        std::vector<uint8_t> rbuf;
        olms::control::CtrlHeader rh{};
        auto send_param_ok = [&](olms::control::ParamDomain dom, uint8_t strip, uint8_t sub,
                                 olms::control::ParamField field, float val, uint32_t seq, bool expect_ok) {
            olms::control::SetParamPayload sp{};
            sp.param_id = olms::control::make_param_id(dom, strip, sub, field);
            sp.value = val;
            bool ok = unix_rpc(fd, olms::control::CtrlOpcode::SetParam, seq, &sp, sizeof(sp), rh, rbuf);
            if (expect_ok) return ok && rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk);
            return ok && rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyErr);
        };

        CHECK(send_param_ok(olms::control::ParamDomain::MediaA, 0, 255, olms::control::ParamField::SendGain, 0.0f, 300, true), "Media A Main detach");
        CHECK(send_param_ok(olms::control::ParamDomain::MediaA, 0, 0,   olms::control::ParamField::SendGain, 0.5f, 301, true), "Media A Aux1 send");
        CHECK(send_param_ok(olms::control::ParamDomain::MediaA, 0, 16,  olms::control::ParamField::SendGain, 0.7f, 302, true), "Media A Mtx1 send");
        CHECK(send_param_ok(olms::control::ParamDomain::MediaA, 0, 0,   olms::control::ParamField::EqBypass, 0.0f, 303, true), "Media A EQ enable");
        CHECK(send_param_ok(olms::control::ParamDomain::MediaA, 0, 0,   olms::control::ParamField::EqBypass, 1.0f, 304, true), "Media A EQ bypass");
        CHECK(send_param_ok(olms::control::ParamDomain::MediaB, 0, 99,  olms::control::ParamField::SendGain, 1.0f, 305, false), "Media B invalid send rejected");

        olms::control::PathPayload bad{};
        std::snprintf(bad.path, sizeof(bad.path), "/etc/passwd");
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::RecStart, 310, &bad, sizeof(bad), rh, rbuf) &&
              rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyErr), "RecStart /etc rejected");

        std::snprintf(bad.path, sizeof(bad.path), "/mnt/olms-rec/../escape.rf64");
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::RecStart, 311, &bad, sizeof(bad), rh, rbuf) &&
              rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyErr), "RecStart traversal rejected");

        olms::control::PathPayload rec{};
        std::snprintf(rec.path, sizeof(rec.path), "/tmp/olms_p206_test_%d.rf64", getpid());
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::RecStart, 312, &rec, sizeof(rec), rh, rbuf) &&
              rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk), "RecStart ok");
        std::vector<float> sig(kBlock, 0.1f);
        const float* ins[48]{};
        for (int c = 0; c < 48; ++c) ins[c] = sig.data();
        float out_l[kBlock]{}, out_r[kBlock]{};
        for (int b = 0; b < 200; ++b) engine.process_block(ins, out_l, out_r, kBlock);
        usleep(30000);
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::RecStop, 313, nullptr, 0, rh, rbuf) &&
              rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk), "RecStop ok");

        rec.flags = 1;
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::VscOpen, 314, &rec, sizeof(rec), rh, rbuf) &&
              rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk), "VscOpen ok");
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::VscPlay, 315, nullptr, 0, rh, rbuf) &&
              rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk), "VscPlay ok");
        olms::control::SeekPayload sp{64};
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::VscSeek, 316, &sp, sizeof(sp), rh, rbuf) &&
              rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk), "VscSeek ok");
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::GetMultitrackStatus, 317, nullptr, 0, rh, rbuf) &&
              rh.opcode == static_cast<uint16_t>(olms::control::CtrlOpcode::ReplyOk) &&
              rh.payload_len == sizeof(olms::control::MultitrackStatusPayload), "GetMultitrackStatus ok");
        olms::control::MultitrackStatusPayload ms{};
        std::memcpy(&ms, rbuf.data(), sizeof(ms));
        CHECK(ms.vsc_open == 1 && ms.vsc_playing == 1 && ms.recording == 0 && ms.vsc_total_frames > 0 && ms.vsc_pos_frame >= 64,
              "MultitrackStatus fields valid");
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::VscPause, 318, nullptr, 0, rh, rbuf), "VscPause ok");
        CHECK(unix_rpc(fd, olms::control::CtrlOpcode::VscClose, 319, nullptr, 0, rh, rbuf), "VscClose ok");
        unlink(rec.path);
        close(fd);
        std::fprintf(stdout, "[PASS] P2-06 Media A/B sends/EQ + RF64/VSC/Seek/Guard opcodes ok\n");
    }

    server.stop();
    inserts.detach_all();
    engine.set_shm_meter_bridge(nullptr);
    shm_writer.close();
    std::fprintf(stdout, "[PASS] test_gate3_control: ALL CHECKS PASSED\n");
    return 0;
}

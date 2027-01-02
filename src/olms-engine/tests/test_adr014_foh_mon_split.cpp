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

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "control/control_hub_server.hpp"
#include "control/control_protocol.hpp"
#include "control/insert_manager.hpp"
#include "graph/mixer_engine.hpp"
#include "matrix/sparse_matrix.hpp"

using namespace olms::control;
using namespace olms::dsp;
using namespace olms::graph;
using namespace olms::matrix;

namespace {

constexpr uint32_t kSR = 48000;
constexpr uint32_t kBS = 64;
constexpr double kTwoPi = 6.283185307179586;

void fail(const char* msg, int line) {
    std::fprintf(stderr, "[FAIL] line %d: %s\n", line, msg);
    std::exit(1);
}

#define CHECK(cond) do { if (!(cond)) fail(#cond, __LINE__); } while (0)

struct DelayCtx {
    float ring[128]{};
    uint32_t pos{0};
    uint32_t delay{64};
};

void delay_insert_fn(void* raw, float* buf, uint32_t nframes) noexcept {
    auto* c = static_cast<DelayCtx*>(raw);
    for (uint32_t i = 0; i < nframes; ++i) {
        c->ring[c->pos & 127u] = buf[i];
        buf[i] = c->ring[(c->pos - c->delay) & 127u];
        c->pos = (c->pos + 1u) & 127u;
    }
}

void zero_matrix_gains(MixerEngine& eng) {
    auto& sc = eng.stage_scene();
    for (uint32_t k = 0; k < sc.matrix_send_count; ++k) sc.matrix_gains[k] = 0.0f;
}

void set_send(MixerEngine& eng, uint32_t src, uint32_t dst, float g) {
    const uint32_t idx = eng.matrix().find_send_index(src, dst);
    CHECK(idx != SparseMatrix::kInvalidIndex && idx < kMaxMatrixSends);
    eng.stage_scene().matrix_gains[idx] = g;
}

float max_abs(const float* buf, uint32_t n) {
    float m = 0.0f;
    for (uint32_t i = 0; i < n; ++i) {
        const float a = std::fabs(buf[i]);
        if (a > m) m = a;
    }
    return m;
}

std::unique_ptr<MixerEngine> make_engine(bool buses_active = true) {
    auto eng = std::make_unique<MixerEngine>();
    EngineConfig cfg{};
    cfg.sample_rate = kSR;
    cfg.max_block = kBS;
    cfg.dual_core = false;
    cfg.buses_active_default = buses_active;
    cfg.initial_mode = EngineMode::SHOW;
    CHECK(eng->init(cfg));
    return eng;
}

bool send_all(int fd, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (len > 0) {
        const ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool recv_all(int fd, void* data, size_t len) {
    auto* p = static_cast<uint8_t*>(data);
    while (len > 0) {
        const ssize_t n = recv(fd, p, len, 0);
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

CtrlHeader rpc(int fd, CtrlOpcode op, const void* payload, uint32_t plen, uint8_t* out_buf) {
    CtrlHeader h{kCtrlMagic, kCtrlVersion, static_cast<uint16_t>(op), 1, plen};
    CHECK(send_all(fd, &h, sizeof(h)));
    if (plen > 0) CHECK(send_all(fd, payload, plen));
    CtrlHeader rh{};
    CHECK(recv_all(fd, &rh, sizeof(rh)));
    CHECK(rh.magic == kCtrlMagic && rh.version == kCtrlVersion);
    if (rh.payload_len > 0) {
        CHECK(rh.payload_len <= kCtrlMaxPayload);
        CHECK(recv_all(fd, out_buf, rh.payload_len));
    }
    return rh;
}

void test_dormant_and_matrix_isolation() {
    using namespace olms::matrix::layout;
    // Matrix isolation invariants for TalkBack B
    for (uint32_t a = 0; a < 16; ++a) {
        CHECK(SparseMatrix::is_route_allowed(kSrcTalkbackB, kDstAuxBase + a));
    }
    for (uint32_t g = 0; g < 32; ++g) {
        CHECK(!SparseMatrix::is_route_allowed(kSrcTalkbackB, kDstGroupBase + g));
    }
    for (uint32_t f = 0; f < 16; ++f) {
        CHECK(!SparseMatrix::is_route_allowed(kSrcTalkbackB, kDstFxBase + f));
    }
    for (uint32_t m = 0; m < 16; ++m) {
        CHECK(!SparseMatrix::is_route_allowed(kSrcTalkbackB, kDstMatrixBase + m));
    }
    CHECK(!SparseMatrix::is_route_allowed(kSrcTalkbackB, kDstMainL));
    CHECK(!SparseMatrix::is_route_allowed(kSrcTalkbackB, kDstMainR));

    auto eng = make_engine(true);
    CHECK(eng->mon_active_mask_rt() == 0ULL);
    CHECK(eng->mon_split_mask_rt() == 0ULL);
    CHECK(eng->matrix_send_count() <= kMaxMatrixSends);

    // Dormant buffers: Monitor B & TalkBack B stay strictly silent
    float ch0[kBS]{}, tbb[kBS]{}, mst_l[kBS]{}, mst_r[kBS]{}, mb_l[kBS]{}, mb_r[kBS]{};
    for (uint32_t i = 0; i < kBS; ++i) { ch0[i] = 0.2f; tbb[i] = 0.5f; }
    olms::backend::ProcessBuffers bufs{};
    bufs.ch_in[0] = ch0;
    bufs.talkback_b_in = tbb;
    bufs.master_out[0] = mst_l;
    bufs.master_out[1] = mst_r;
    bufs.monitor_b_out[0] = mb_l;
    bufs.monitor_b_out[1] = mb_r;

    for (int b = 0; b < 4; ++b) eng->process_block(bufs, kBS);
    CHECK(max_abs(mb_l, kBS) == 0.0f);
    CHECK(max_abs(mb_r, kBS) == 0.0f);
    MeterSnapshot snap{};
    CHECK(eng->try_read_meters(snap));
    CHECK(snap.talkback_b_peak == 0.0f);
    CHECK(snap.monitor_b_l_peak == 0.0f);

    std::fprintf(stdout, "[OK] dormant zero-cost + TalkBack B matrix isolation (sends=%zu)\n",
                 eng->matrix_send_count());
}

void test_split_isolation_and_clone_crossfade() {
    using namespace olms::matrix::layout;
    auto eng = make_engine(true);
    zero_matrix_gains(*eng);
    set_send(*eng, kSrcChPostBase + 0, kDstMainL, 1.0f);
    set_send(*eng, kSrcChPostBase + 0, kDstMainR, 1.0f);
    set_send(*eng, kSrcChPostBase + 0, kDstAuxBase + 0, 1.0f);

    auto& sc = eng->stage_scene();
    sc.ramp_samples = 240; // 5 ms @ 48 kHz
    sc.ch[0].trim_gain = 1.5f;
    sc.ch[0].fader_gain = 1.0f;
    sc.ch[0].mon_split_enabled = false;
    eng->commit_scene(true);

    // Disable dynamic gate/comp interference for deterministic sine measurement
    eng->strip(0).set_gate(-90.0f, -96.0f, 0.0f, 0.1f, 0.0f, 1.0f);
    eng->strip(0).set_comp(0.0f, 0.0f, 1.0f, 1.0f, 10.0f, 0.0f);
    for (uint32_t b = 0; b < 8; ++b) {
        eng->strip(0).set_eq_band(b, {SvfMode::Bypass, 1, 1000.0f, 0.0f, 1.0f, false}, 0);
    }
    HpfLpfConfig flat{};
    flat.hpf_enabled = false;
    flat.lpf_enabled = false;
    eng->stage_scene().ch[0].hpf_lpf = flat;
    eng->stage_scene().ch[0].mon.hpf_lpf = flat;
    eng->commit_scene(true);

    float in[kBS]{}, mst_l[kBS]{}, mst_r[kBS]{}, aux0[kBS]{};
    olms::backend::ProcessBuffers bufs{};
    bufs.ch_in[0] = in;
    bufs.master_out[0] = mst_l;
    bufs.master_out[1] = mst_r;
    bufs.aux_out[0] = aux0;

    uint64_t sample_idx = 0;
    const double freq = 1000.0;
    const float amp = 0.2f;
    auto fill_sine = [&]() {
        for (uint32_t i = 0; i < kBS; ++i) {
            in[i] = static_cast<float>(amp * std::sin(kTwoPi * freq * static_cast<double>(sample_idx++) / kSR));
        }
    };

    // Settle FOH
    for (int b = 0; b < 10; ++b) {
        fill_sine();
        eng->process_block(bufs, kBS);
    }

    // Activate split: Clone FOH -> MON + 5 ms crossfade (zero jump!)
    eng->stage_scene().ch[0].mon_split_enabled = true;
    eng->stage_scene().ch[0].aux_tap = AuxTapPoint::MonBranch;
    eng->commit_scene(false);

    float prev_sample = aux0[kBS - 1];
    float max_step = 0.0f;
    for (int b = 0; b < 10; ++b) {
        fill_sine();
        eng->process_block(bufs, kBS);
        for (uint32_t i = 0; i < kBS; ++i) {
            const float d = std::fabs(aux0[i] - prev_sample);
            if (d > max_step) max_step = d;
            prev_sample = aux0[i];
        }
    }
    CHECK(eng->mon_active_mask_rt() == 1ULL);
    // Expected max sine step at 1 kHz / 48 kHz for amp=0.2, trim=1.5 is ~0.039
    CHECK(max_step < 0.08f);

    // Mutate FOH trim & mute (unlinked in DualEngineer) and verify MON stays independent & isolated
    eng->stage_scene().console_mode = ConsoleMode::DualEngineer;
    eng->stage_scene().ch[0].trim_gain = 0.25f;
    eng->stage_scene().ch[0].mute = true;
    eng->commit_scene(false);
    for (int b = 0; b < 12; ++b) {
        fill_sine();
        eng->process_block(bufs, kBS);
    }
    CHECK(max_abs(mst_l, kBS) < 1e-4f);
    CHECK(max_abs(aux0, kBS) > 0.25f); // still at cloned ~1.5 * 0.2 = 0.30

    // Explicit Clone FOH -> MON updates MON trim to match FOH (0.25)
    eng->stage_scene().ch[0].mute = false;
    eng->clone_foh_to_mon(0);
    eng->commit_scene(false);
    for (int b = 0; b < 12; ++b) {
        fill_sine();
        eng->process_block(bufs, kBS);
    }
    CHECK(max_abs(aux0, kBS) < 0.08f);

    std::fprintf(stdout, "[OK] FOH/MON split isolation + zero-click clone (max_step=%.4f)\n", max_step);
}

void test_mute_rules_and_mategroups() {
    using namespace olms::matrix::layout;
    auto eng = make_engine(true);
    zero_matrix_gains(*eng);
    set_send(*eng, kSrcChPostBase + 0, kDstMainL, 1.0f);
    set_send(*eng, kSrcChPostBase + 0, kDstAuxBase + 0, 1.0f);

    auto& sc = eng->stage_scene();
    sc.ramp_samples = 240;
    sc.console_mode = ConsoleMode::SingleEngineer;
    sc.ch[0].mon_split_enabled = true;
    sc.ch[0].mon_mute_linked = true;
    sc.ch[0].mg_mask = 1u;
    sc.ch[0].hpf_lpf.hpf_enabled = false;
    eng->commit_scene(true);

    eng->strip(0).set_gate(-90.0f, -96.0f, 0.0f, 0.1f, 0.0f, 1.0f);
    eng->strip(0).set_comp(0.0f, 0.0f, 1.0f, 1.0f, 10.0f, 0.0f);

    float in[kBS]{}, mst_l[kBS]{}, aux0[kBS]{};
    for (uint32_t i = 0; i < kBS; ++i) in[i] = 0.3f;
    olms::backend::ProcessBuffers bufs{};
    bufs.ch_in[0] = in;
    bufs.master_out[0] = mst_l;
    bufs.aux_out[0] = aux0;

    // 1) SingleEngineer linked safety mute: muting FOH mutes BOTH
    eng->stage_scene().ch[0].mute = true;
    eng->commit_scene(true);
    for (int b = 0; b < 10; ++b) eng->process_block(bufs, kBS);
    CHECK(max_abs(mst_l, kBS) < 1e-4f);
    CHECK(max_abs(aux0, kBS) < 1e-4f);

    // 2) DualEngineer independent mute: FOH muted, MON alive
    eng->stage_scene().console_mode = ConsoleMode::DualEngineer;
    eng->stage_scene().ch[0].mute = true;
    eng->stage_scene().ch[0].mon.mute = false;
    eng->commit_scene(false);
    for (int b = 0; b < 10; ++b) eng->process_block(bufs, kBS);
    CHECK(max_abs(mst_l, kBS) < 1e-4f);
    CHECK(max_abs(aux0, kBS) > 0.15f);

    // 3) Global emergency Mute Group mutes BOTH even in DualEngineer
    eng->stage_scene().ch[0].mute = false;
    eng->stage_scene().active_mute_groups = 1u;
    eng->commit_scene(false);
    for (int b = 0; b < 10; ++b) eng->process_block(bufs, kBS);
    CHECK(max_abs(mst_l, kBS) < 1e-4f);
    CHECK(max_abs(aux0, kBS) < 1e-4f);

    std::fprintf(stdout, "[OK] SingleEngineer linked mute + DualEngineer independent + global MuteGroup\n");
}

void test_latency_guardrail_and_pre_insert() {
    using namespace olms::matrix::layout;
    auto eng = make_engine(true);
    zero_matrix_gains(*eng);
    set_send(*eng, kSrcChPostBase + 0, kDstMainL, 1.0f);
    set_send(*eng, kSrcChPostBase + 0, kDstAuxBase + 0, 1.0f);
    eng->stage_scene().ch[0].hpf_lpf.hpf_enabled = false;
    eng->stage_scene().ch[1].hpf_lpf.hpf_enabled = false;
    set_send(*eng, kSrcChPostBase + 1, kDstMainL, 1.0f);
    eng->commit_scene(true);

    eng->set_mode(EngineMode::CONFIG);

    DelayCtx dctx{};
    // MON branch, TB_B, and MON_B MUST ALWAYS reject latency > 0
    CHECK(eng->attach_mono_insert(InsertPointId::MON_CH_05, 0, &delay_insert_fn, &dctx, 64) == ErrorCode::LatencyNotAllowed);
    CHECK(eng->attach_mono_insert(InsertPointId::TB_B_01, 0, &delay_insert_fn, &dctx, 64) == ErrorCode::LatencyNotAllowed);
    CHECK(eng->attach_stereo_insert(InsertPointId::MON_B_01, 0, nullptr, nullptr, 64) == ErrorCode::LatencyNotAllowed);
    CHECK(eng->attach_stereo_insert(InsertPointId::MON_B_02, 0, nullptr, nullptr, 64) == ErrorCode::LatencyNotAllowed);

    // Unprotected FOH channel feeding Aux post-insert MUST be rejected
    CHECK(eng->is_channel_aux_unprotected(0));
    CHECK(eng->attach_mono_insert(InsertPointId::CH_05, 0, &delay_insert_fn, &dctx, 64) == ErrorCode::LatencyNotAllowed);

    // Protect with PreInsert Aux tap -> allowed + Stage PDC active
    eng->stage_scene().ch[0].aux_tap = AuxTapPoint::PreInsert;
    eng->commit_scene(true);
    CHECK(!eng->is_channel_aux_unprotected(0));
    CHECK(eng->attach_mono_insert(InsertPointId::CH_05, 0, &delay_insert_fn, &dctx, 64) == ErrorCode::Ok);
    CHECK(eng->is_main_stage_pdc_active());
    CHECK(eng->main_stage_max_latency() == 64);

    eng->set_mode(EngineMode::SHOW);
    eng->strip(0).set_gate(-90.0f, -96.0f, 0.0f, 0.1f, 0.0f, 1.0f);
    eng->strip(0).set_comp(0.0f, 0.0f, 1.0f, 1.0f, 10.0f, 0.0f);
    for (uint32_t b = 0; b < 8; ++b) {
        eng->strip(0).set_eq_band(b, {SvfMode::Bypass, 1, 1000.0f, 0.0f, 1.0f, false}, 0);
    }

    float ch0[kBS]{}, mst_l[kBS]{}, aux0[kBS]{};
    olms::backend::ProcessBuffers bufs{};
    bufs.ch_in[0] = ch0;
    bufs.master_out[0] = mst_l;
    bufs.aux_out[0] = aux0;

    // Settle matrix & strip ramps with silence before sending impulse
    for (int b = 0; b < 10; ++b) eng->process_block(bufs, kBS);

    ch0[0] = 0.5f; // impulse at sample 0
    eng->process_block(bufs, kBS);
    // Aux 0 (PreInsert) sees the impulse immediately in block 0 (0-sample insert latency)
    CHECK(max_abs(aux0, kBS) > 0.25f);
    // Master (post 64-sample insert) sees it in block 1
    CHECK(max_abs(mst_l, kBS) < 1e-4f);
    ch0[0] = 0.0f;
    eng->process_block(bufs, kBS);
    CHECK(max_abs(mst_l, kBS) > 0.25f);

    std::fprintf(stdout, "[OK] DSP Farm latency guardrail + PreInsert 0-lat tap + Stage PDC\n");
}

void test_dual_desk_comms_and_fx_mon_isolation() {
    using namespace olms::matrix::layout;
    auto eng = make_engine(true);
    zero_matrix_gains(*eng);
    set_send(*eng, kSrcChPostBase + 0, kDstFxBase + 0, 1.0f);
    set_send(*eng, kSrcChPostBase + 0, kDstFxBase + 1, 1.0f);
    set_send(*eng, kSrcFxBase + 0, kDstMainL, 1.0f);
    set_send(*eng, kSrcFxBase + 1, kDstMainR, 1.0f);
    set_send(*eng, kSrcFxBase + 0, kDstAuxBase + 2, 1.0f);
    set_send(*eng, kSrcTalkbackB, kDstAuxBase + 1, 1.0f);

    auto& sc = eng->stage_scene();
    sc.console_mode = ConsoleMode::DualEngineer;
    sc.monitor_b_active = true;
    sc.talkback_b.active = true;
    sc.talkback_b.mute = false;
    sc.talkback_b.fader_gain = 1.0f;
    sc.talkback.mute = false;
    sc.talkback.fader_gain = 1.0f;
    sc.intercom_foh_to_mon = true;
    sc.intercom_mon_to_foh = true;
    sc.fx_mon_mask = 1u; // FX 0 assigned to MON only
    sc.ch[0].mon_split_enabled = true;
    sc.ch[0].mon.solo_pfl = true;
    sc.ch[0].hpf_lpf.hpf_enabled = false;
    eng->commit_scene(true);
    eng->strip(0).set_gate(-90.0f, -96.0f, 0.0f, 0.1f, 0.0f, 1.0f);
    eng->strip(0).set_comp(0.0f, 0.0f, 1.0f, 1.0f, 10.0f, 0.0f);

    float ch0[kBS]{}, tb_a[kBS]{}, tb_b[kBS]{};
    float mst_l[kBS]{}, mst_r[kBS]{}, mon_a[kBS]{}, mon_b[kBS]{}, aux1[kBS]{}, aux2[kBS]{};
    for (uint32_t i = 0; i < kBS; ++i) {
        tb_a[i] = 0.30f;
        tb_b[i] = 0.40f;
    }

    olms::backend::ProcessBuffers bufs{};
    bufs.ch_in[0] = ch0;
    bufs.talkback_in = tb_a;
    bufs.talkback_b_in = tb_b;
    bufs.master_out[0] = mst_l;
    bufs.master_out[1] = mst_r;
    bufs.monitor_out[0] = mon_a;
    bufs.monitor_b_out[0] = mon_b;
    bufs.aux_out[1] = aux1;
    bufs.aux_out[2] = aux2;

    uint64_t sample_idx = 0;
    for (int b = 0; b < 24; ++b) {
        for (uint32_t i = 0; i < kBS; ++i) {
            ch0[i] = static_cast<float>(0.3 * std::sin(kTwoPi * 1000.0 * static_cast<double>(sample_idx++) / kSR));
        }
        eng->process_block(bufs, kBS);
    }
    // Neither TB_A, TB_B, nor MON-assigned FX 0 may leak into Master!
    CHECK(max_abs(mst_l, kBS) < 1e-4f);
    CHECK(max_abs(mst_r, kBS) < 1e-4f);
    // Intercom MON->FOH reaches Monitor A; Intercom FOH->MON + PFL MON reaches Monitor B
    CHECK(max_abs(mon_a, kBS) > 0.2f);
    CHECK(max_abs(mon_b, kBS) > 0.2f);
    // TB_B reaches Aux 1; MON-assigned FX 0 reaches Aux 2
    CHECK(max_abs(aux1, kBS) > 0.2f);
    CHECK(max_abs(aux2, kBS) > 0.01f);

    std::fprintf(stdout, "[OK] Dual-Desk Monitor B, TalkBack B, Intercom & FX->MON isolation\n");
}

void test_af_unix_protocol_roundtrip() {
    auto eng = make_engine(true);
    // Make ch 0 unprotected so GetInsertLatency reports aux_unprotected=1
    set_send(*eng, olms::matrix::layout::kSrcChPostBase + 0,
             olms::matrix::layout::kDstAuxBase + 0, 0.5f);
    eng->commit_scene(true);

    InsertManager im(*eng, kSR, kBS);
    InsertPointId parsed{};
    CHECK(InsertManager::parse_insert_code("INS-MON-CH-01", parsed) && parsed == InsertPointId::MON_CH_01);
    CHECK(InsertManager::parse_insert_code("INS-TB-B-01", parsed) && parsed == InsertPointId::TB_B_01);
    CHECK(InsertManager::parse_insert_code("INS-MON-B-02", parsed) && parsed == InsertPointId::MON_B_02);
    CHECK(InsertManager::is_mono_insert(InsertPointId::MON_CH_06));
    CHECK(!InsertManager::is_mono_insert(InsertPointId::MON_B_01));

    const std::string sock = "/tmp/test_adr014_" + std::to_string(::getpid()) + ".sock";
    ControlHubServer srv(*eng, im);
    ControlServerConfig ccfg{};
    ccfg.unix_sock_path = sock;
    ccfg.osc_port = 0;
    ccfg.core_id = 0;
    CHECK(srv.start(ccfg));

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock.c_str(), sizeof(addr.sun_path) - 1);
    CHECK(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    uint8_t buf[kCtrlMaxPayload]{};
    // 1) GetInsertLatency reports unprotected on CH_05 index 0
    InsertLatencyReq ir{static_cast<uint16_t>(InsertPointId::CH_05), 0};
    auto rh = rpc(fd, CtrlOpcode::GetInsertLatency, &ir, sizeof(ir), buf);
    CHECK(rh.opcode == static_cast<uint16_t>(CtrlOpcode::ReplyOk));
    InsertLatencyReply rep{};
    std::memcpy(&rep, buf, sizeof(rep));
    CHECK(rep.aux_unprotected == 1u && rep.allows_nonzero == 0u);

    // 2) Switch to DualEngineer + split ch 0 + clone
    SetParamPayload sp{make_param_id(ParamDomain::Console, 0, 0, ParamField::ConsoleMode), 1.0f};
    rh = rpc(fd, CtrlOpcode::SetParam, &sp, sizeof(sp), buf);
    CHECK(rh.opcode == static_cast<uint16_t>(CtrlOpcode::ReplyOk));
    CloneFohToMonPayload cp{0, 0};
    rh = rpc(fd, CtrlOpcode::CloneFohToMon, &cp, sizeof(cp), buf);
    CHECK(rh.opcode == static_cast<uint16_t>(CtrlOpcode::ReplyOk));

    // 3) Read DualDeskAux chunk
    GetSceneChunkReq cr{static_cast<uint32_t>(SceneChunkKind::DualDeskAux), 0, 1};
    rh = rpc(fd, CtrlOpcode::GetSceneChunk, &cr, sizeof(cr), buf);
    CHECK(rh.opcode == static_cast<uint16_t>(CtrlOpcode::ReplyOk));
    DualDeskAuxState ds{};
    std::memcpy(&ds, buf + sizeof(GetSceneChunkReplyHeader), sizeof(ds));
    CHECK(ds.console_mode == 1u);
    CHECK((ds.dual_desk_flags & kDualFlagMonitorBActive) != 0u);
    CHECK((ds.dual_desk_flags & kDualFlagTalkbackBActive) != 0u);

    // 4) Read MonChannels chunk
    GetSceneChunkReq mr{static_cast<uint32_t>(SceneChunkKind::MonChannels), 0, 4};
    rh = rpc(fd, CtrlOpcode::GetSceneChunk, &mr, sizeof(mr), buf);
    CHECK(rh.opcode == static_cast<uint16_t>(CtrlOpcode::ReplyOk));
    GetSceneChunkReplyHeader mrh{};
    std::memcpy(&mrh, buf, sizeof(mrh));
    CHECK(mrh.total == 48u && mrh.count == 4u);

    ::close(fd);
    srv.stop();
    ::unlink(sock.c_str());

    std::fprintf(stdout, "[OK] AF_UNIX ADR-014 CloneFohToMon + GetInsertLatency + chunks roundtrip\n");
}

void test_per_aux_foh_mon_assignment() {
    using namespace olms::matrix::layout;
    auto eng = make_engine(true);
    zero_matrix_gains(*eng);
    set_send(*eng, kSrcChPostBase + 0, kDstAuxBase + 0, 1.0f);  // Aux 1 -> MON
    set_send(*eng, kSrcChPostBase + 0, kDstAuxBase + 12, 1.0f); // Aux 13 -> FOH
    set_send(*eng, kSrcTalkbackB, kDstAuxBase + 0, 1.0f);
    set_send(*eng, kSrcTalkbackB, kDstAuxBase + 12, 1.0f);

    {
        auto& sc = eng->stage_scene();
        sc.ramp_samples = 240;
        sc.console_mode = ConsoleMode::DualEngineer;
        sc.monitor_b_active = true;
        sc.talkback_b.active = true;
        sc.talkback_b.mute = false;
        sc.talkback_b.fader_gain = 1.0f;
        sc.aux_mon_mask = 0x0FFFu; // Aux 1..12 = MON, Aux 13..16 = FOH
        sc.ch[0].trim_gain = 0.25f;
        sc.ch[0].hpf_lpf.hpf_enabled = false;
        sc.ch[0].mon_split_enabled = true;
        sc.ch[0].mon.trim_gain = 2.0f;
        sc.ch[0].mon.hpf_lpf.hpf_enabled = false;
        sc.aux[0].solo_pfl = false;
        sc.aux[12].solo_pfl = false;
    }
    eng->commit_scene(true);
    eng->strip(0).set_gate(-90.0f, -96.0f, 0.0f, 0.1f, 0.0f, 1.0f);
    eng->strip(0).set_comp(0.0f, 0.0f, 1.0f, 1.0f, 10.0f, 0.0f);
    eng->mon_strip(0).set_gate(-90.0f, -96.0f, 0.0f, 0.1f, 0.0f, 1.0f);
    eng->mon_strip(0).set_comp(0.0f, 0.0f, 1.0f, 1.0f, 10.0f, 0.0f);

    float ch0[kBS]{}, tb_b[kBS]{};
    float aux0[kBS]{}, aux12[kBS]{}, mon_a[kBS]{}, mon_b[kBS]{};
    for (uint32_t i = 0; i < kBS; ++i) {
        ch0[i] = 0.20f;
        tb_b[i] = 0.0f;
    }
    olms::backend::ProcessBuffers bufs{};
    bufs.ch_in[0] = ch0;
    bufs.talkback_b_in = tb_b;
    bufs.aux_out[0] = aux0;
    bufs.aux_out[12] = aux12;
    bufs.monitor_out[0] = mon_a;
    bufs.monitor_b_out[0] = mon_b;

    // Wait for split & matrix ramp, then explicitly set distinct MON trim (2.0) vs FOH trim (0.25)
    for (int b = 0; b < 10; ++b) eng->process_block(bufs, kBS);
    eng->stage_scene().ch[0].mon.trim_gain = 2.0f;
    eng->stage_scene().ch[0].mon.polarity_invert = true;
    eng->commit_scene(false);
    for (int b = 0; b < 12; ++b) eng->process_block(bufs, kBS);

    // Aux 1 (MON) gets MON branch (~0.40); Aux 13 (FOH) gets FOH branch (~0.05)
    CHECK(max_abs(aux0, kBS) > 0.30f);
    CHECK(max_abs(aux12, kBS) < 0.09f);

    // TalkBack B reaches Aux 1 (MON) ONLY, never Aux 13 (FOH)
    for (uint32_t i = 0; i < kBS; ++i) { ch0[i] = 0.0f; tb_b[i] = 0.35f; }
    for (int b = 0; b < 8; ++b) eng->process_block(bufs, kBS);
    CHECK(max_abs(aux0, kBS) > 0.25f);
    CHECK(max_abs(aux12, kBS) < 1e-4f);

    // PFL routing: Aux 13 (FOH) -> Monitor A only; Aux 1 (MON) -> Monitor B only
    for (uint32_t i = 0; i < kBS; ++i) { ch0[i] = 0.20f; tb_b[i] = 0.0f; }
    eng->stage_scene().aux[12].solo_pfl = true;
    eng->stage_scene().aux[0].solo_pfl = false;
    eng->commit_scene(false);
    for (int b = 0; b < 6; ++b) eng->process_block(bufs, kBS);
    CHECK(max_abs(mon_a, kBS) > 0.02f);
    CHECK(max_abs(mon_b, kBS) < 1e-4f);

    eng->stage_scene().aux[12].solo_pfl = false;
    eng->stage_scene().aux[0].solo_pfl = true;
    eng->commit_scene(false);
    for (int b = 0; b < 6; ++b) eng->process_block(bufs, kBS);
    CHECK(max_abs(mon_a, kBS) < 1e-4f);
    CHECK(max_abs(mon_b, kBS) > 0.25f);

    // AF_UNIX AuxAssignMon + DualDeskAux chunk returns exact aux_mon_mask
    InsertManager im(*eng, kSR, kBS);
    const std::string sock = "/tmp/test_adr014_aux_" + std::to_string(::getpid()) + ".sock";
    ControlHubServer srv(*eng, im);
    ControlServerConfig ccfg{};
    ccfg.unix_sock_path = sock;
    ccfg.osc_port = 0;
    ccfg.core_id = 0;
    CHECK(srv.start(ccfg));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock.c_str(), sizeof(addr.sun_path) - 1);
    CHECK(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    uint8_t buf[kCtrlMaxPayload]{};
    SetParamPayload sp{make_param_id(ParamDomain::Console, 13, 0, ParamField::AuxAssignMon), 0.0f};
    auto rh = rpc(fd, CtrlOpcode::SetParam, &sp, sizeof(sp), buf);
    CHECK(rh.opcode == static_cast<uint16_t>(CtrlOpcode::ReplyOk));
    GetSceneChunkReq cr{static_cast<uint32_t>(SceneChunkKind::DualDeskAux), 0, 1};
    rh = rpc(fd, CtrlOpcode::GetSceneChunk, &cr, sizeof(cr), buf);
    CHECK(rh.opcode == static_cast<uint16_t>(CtrlOpcode::ReplyOk));
    DualDeskAuxState ds{};
    std::memcpy(&ds, buf + sizeof(GetSceneChunkReplyHeader), sizeof(ds));
    CHECK(ds.aux_mon_mask == 0x0FFFu);
    ::close(fd);
    srv.stop();
    ::unlink(sock.c_str());

    std::fprintf(stdout, "[OK] per-Aux FOH/MON ownership (aux_mon_mask=0x%04x, TB_B & PFL isolated)\n",
                 ds.aux_mon_mask);
}


void amp_sim_gain2x(void*, float* buf, uint32_t nframes) noexcept {
    for (uint32_t i = 0; i < nframes; ++i) buf[i] *= 2.0f;
}

void test_slave_pre_dsp_tap_and_dsp_roundtrip() {
    auto eng = make_engine(true);
    auto& sc = eng->stage_scene();
    sc.ch[0].slave_tap = SlaveTapPoint::PreDsp;
    sc.ch[0].trim_gain = 0.25f; // heavy trim must NOT affect tap
    sc.ch[0].hpf_lpf.hpf_enabled = true;
    sc.ch[0].hpf_lpf.hpf_freq = 400.0f;
    sc.ch[0].dsp.gate.open_db = -10.0f;
    sc.ch[0].dsp.eq[0].gain_db = -12.0f;
    sc.ch[0].dsp.comp.thresh_db = -40.0f;
    sc.ch[0].dsp.comp.ratio = 10.0f;
    eng->commit_scene(false);

    // Attach local amp-sim insert at INS-CH-01 (0-latency)
    CHECK(eng->attach_mono_insert(InsertPointId::CH_01, 0, &amp_sim_gain2x, nullptr, 0) == ErrorCode::Ok);

    float in[kBS]{}, mst_l[kBS]{}, tap0[kBS]{};
    for (uint32_t i = 0; i < kBS; ++i) in[i] = 0.2f;
    olms::backend::ProcessBuffers bufs{};
    bufs.ch_in[0] = in;
    bufs.master_out[0] = mst_l;
    bufs.slave_tap_out[0] = tap0;
    bufs.slave_tap_count = 1;

    // 1) PreDsp tap = raw post-ADC (0.2), unaffected by INS-CH-01, trim, HPF, Gate, EQ, Comp
    for (int b = 0; b < 4; ++b) eng->process_block(bufs, kBS);
    CHECK(std::fabs(tap0[kBS - 1] - 0.2f) < 1e-5f);

    // 2) PostInstrumentFx tap = post INS-CH-01 (0.4), still unaffected by trim/HPF/Gate/EQ/Comp
    eng->stage_scene().ch[0].slave_tap = SlaveTapPoint::PostInstrumentFx;
    eng->commit_scene(false);
    for (int b = 0; b < 4; ++b) eng->process_block(bufs, kBS);
    CHECK(std::fabs(tap0[kBS - 1] - 0.4f) < 1e-5f);

    // 3) AF_UNIX DSP ParamField roundtrip + CloneFohToMon copies DSP state
    InsertManager im(*eng, kSR, kBS);
    ControlHubServer srv(*eng, im);
    const std::string sock = "/tmp/olms_adr014_dsp_test.sock";
    ::unlink(sock.c_str());
    ControlServerConfig ccfg{};
    ccfg.unix_sock_path = sock;
    ccfg.osc_port = 0;
    ccfg.core_id = 0;
    CHECK(srv.start(ccfg));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock.c_str(), sizeof(addr.sun_path) - 1);
    CHECK(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    uint8_t buf[kCtrlMaxPayload]{};
    SetParamPayload sp1{make_param_id(ParamDomain::Channel, 1, 0, ParamField::HpfFreq), 140.0f};
    CHECK(rpc(fd, CtrlOpcode::SetParam, &sp1, sizeof(sp1), buf).opcode == static_cast<uint16_t>(CtrlOpcode::ReplyOk));
    SetParamPayload sp2{make_param_id(ParamDomain::Channel, 1, 2, ParamField::EqBandGainDb), -4.5f};
    CHECK(rpc(fd, CtrlOpcode::SetParam, &sp2, sizeof(sp2), buf).opcode == static_cast<uint16_t>(CtrlOpcode::ReplyOk));
    SetParamPayload sp3{make_param_id(ParamDomain::Channel, 1, 0, ParamField::SlaveTapPoint), 1.0f};
    CHECK(rpc(fd, CtrlOpcode::SetParam, &sp3, sizeof(sp3), buf).opcode == static_cast<uint16_t>(CtrlOpcode::ReplyOk));
    CloneFohToMonPayload cp{1, 0};
    CHECK(rpc(fd, CtrlOpcode::CloneFohToMon, &cp, sizeof(cp), buf).opcode == static_cast<uint16_t>(CtrlOpcode::ReplyOk));

    CHECK(std::fabs(eng->stage_scene().ch[1].hpf_lpf.hpf_freq - 140.0f) < 1e-4f);
    CHECK(std::fabs(eng->stage_scene().ch[1].mon.hpf_lpf.hpf_freq - 140.0f) < 1e-4f);
    CHECK(std::fabs(eng->stage_scene().ch[1].mon.dsp.eq[2].gain_db - (-4.5f)) < 1e-4f);
    CHECK(eng->stage_scene().ch[1].slave_tap == SlaveTapPoint::PostInstrumentFx);

    ::close(fd);
    srv.stop();
    ::unlink(sock.c_str());

    std::fprintf(stdout, "[OK] Slave Pre-DSP / Post-Instrument-FX taps + AF_UNIX DSP clone roundtrip\n");
}

} // namespace

int main() {
    test_dormant_and_matrix_isolation();
    test_split_isolation_and_clone_crossfade();
    test_mute_rules_and_mategroups();
    test_latency_guardrail_and_pre_insert();
    test_dual_desk_comms_and_fx_mon_isolation();
    test_af_unix_protocol_roundtrip();
    test_per_aux_foh_mon_assignment();
    test_slave_pre_dsp_tap_and_dsp_roundtrip();
    std::fprintf(stdout, "[PASS] test_adr014_foh_mon_split: ALL CHECKS PASSED (MixerEngine=%.2f MB)\n",
                 static_cast<double>(sizeof(MixerEngine)) / (1024.0 * 1024.0));
    return 0;
}

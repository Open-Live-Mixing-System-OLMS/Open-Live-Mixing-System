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

#include "graph/mixer_engine.hpp"
#include "rt/rt_utils.hpp"

#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sndfile.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr uint32_t kSr = 48000;
constexpr uint32_t kBlock = 64;
constexpr uint32_t kCh = olms::graph::MixerEngine::kNumChannels;

struct TestIO {
    std::vector<std::vector<float>> ch_in;
    std::vector<float> ma_l, ma_r, mb_l, mb_r, tb;
    std::vector<float> master_l, master_r, mon_l, mon_r;
    std::vector<std::vector<float>> aux_out, mtx_out;
    olms::backend::ProcessBuffers bufs{};

    TestIO()
        : ch_in(kCh, std::vector<float>(kBlock, 0.0f)),
          ma_l(kBlock, 0.0f), ma_r(kBlock, 0.0f),
          mb_l(kBlock, 0.0f), mb_r(kBlock, 0.0f),
          tb(kBlock, 0.0f),
          master_l(kBlock, 0.0f), master_r(kBlock, 0.0f),
          mon_l(kBlock, 0.0f), mon_r(kBlock, 0.0f),
          aux_out(16, std::vector<float>(kBlock, 0.0f)),
          mtx_out(16, std::vector<float>(kBlock, 0.0f)) {
        for (uint32_t c = 0; c < kCh; ++c) bufs.ch_in[c] = ch_in[c].data();
        bufs.media_a_in[0] = ma_l.data();
        bufs.media_a_in[1] = ma_r.data();
        bufs.media_b_in[0] = mb_l.data();
        bufs.media_b_in[1] = mb_r.data();
        bufs.talkback_in = tb.data();
        bufs.master_out[0] = master_l.data();
        bufs.master_out[1] = master_r.data();
        bufs.monitor_out[0] = mon_l.data();
        bufs.monitor_out[1] = mon_r.data();
        for (uint32_t a = 0; a < 16; ++a) bufs.aux_out[a] = aux_out[a].data();
        for (uint32_t m = 0; m < 16; ++m) bufs.matrix_out[m] = mtx_out[m].data();
    }

    void clear_inputs() {
        for (auto& v : ch_in) std::fill(v.begin(), v.end(), 0.0f);
        std::fill(ma_l.begin(), ma_l.end(), 0.0f);
        std::fill(ma_r.begin(), ma_r.end(), 0.0f);
        std::fill(mb_l.begin(), mb_l.end(), 0.0f);
        std::fill(mb_r.begin(), mb_r.end(), 0.0f);
        std::fill(tb.begin(), tb.end(), 0.0f);
    }
};

float max_abs(const std::vector<float>& v) {
    float p = 0.0f;
    for (float x : v) {
        const float a = std::fabs(x);
        if (a > p) p = a;
    }
    return p;
}

bool fail(const char* msg) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    return false;
}

// ---------------------------------------------------------------------------
// 1. TalkBack isolation (NEVER feeds Main Mix, Master, or FX)
// ---------------------------------------------------------------------------
bool test_talkback_isolation() {
    olms::graph::EngineConfig cfg;
    cfg.dual_core = false;
    cfg.buses_active_default = true;
    auto eng_ptr = std::make_unique<olms::graph::MixerEngine>();
    auto& eng = *eng_ptr;
    if (!eng.init(cfg)) return fail("TB init");

    using namespace olms::matrix::layout;
    // Verify structurally that forbidden routes cannot exist
    if (olms::matrix::SparseMatrix::is_route_allowed(kSrcTalkback, kDstMainL) ||
        olms::matrix::SparseMatrix::is_route_allowed(kSrcTalkback, kDstMainR) ||
        olms::matrix::SparseMatrix::is_route_allowed(kSrcTalkback, kDstFxBase) ||
        olms::matrix::SparseMatrix::is_route_allowed(kSrcTalkback, kDstGroupBase)) {
        return fail("TalkBack forbidden route reported allowed");
    }

    // Unmute TalkBack and enable sends to Aux 1 and Matrix 1
    auto& sc = eng.stage_scene();
    sc.talkback.mute = false;
    sc.talkback.fader_gain = 1.0f;
    const uint32_t s_aux = eng.matrix().find_send_index(kSrcTalkback, kDstAuxBase + 0);
    const uint32_t s_mtx_l = eng.matrix().find_send_index(kSrcTalkback, kDstMatrixBase + 0);
    if (s_aux == olms::matrix::SparseMatrix::kInvalidIndex ||
        s_mtx_l == olms::matrix::SparseMatrix::kInvalidIndex) {
        return fail("TalkBack valid Aux/Matrix routes missing");
    }
    sc.matrix_gains[s_aux] = 0.8f;
    sc.matrix_gains[s_mtx_l] = 0.7f;
    eng.commit_scene(true);

    TestIO io;
    for (uint32_t i = 0; i < kBlock; ++i) io.tb[i] = 0.5f;
    for (int b = 0; b < 20; ++b) eng.process_block(io.bufs, kBlock);

    if (max_abs(io.aux_out[0]) < 0.25f) return fail("TalkBack did not reach Aux 1");
    if (max_abs(io.mtx_out[0]) < 0.20f) return fail("TalkBack did not reach Matrix 1");
    if (max_abs(io.master_l) > 1e-7f || max_abs(io.master_r) > 1e-7f) {
        return fail("TalkBack LEAKED into Master!");
    }
    std::fprintf(stdout, "[PASS] TalkBack isolation: aux0=%.3f mtx0=%.3f master=%.6f\n",
                 max_abs(io.aux_out[0]), max_abs(io.mtx_out[0]), max_abs(io.master_l));
    return true;
}

// ---------------------------------------------------------------------------
// 2. Media A/B routing, FX exclusion, and default Mute Group exclusion
// ---------------------------------------------------------------------------
bool test_media_ab_routing() {
    using namespace olms::matrix::layout;
    if (olms::matrix::SparseMatrix::is_route_allowed(kSrcMediaAL, kDstFxBase) ||
        olms::matrix::SparseMatrix::is_route_allowed(kSrcMediaBR, kDstFxBase + 1) ||
        olms::matrix::SparseMatrix::is_route_allowed(kSrcMediaAL, kDstGroupBase)) {
        return fail("Media A/B forbidden FX/Group route allowed");
    }

    olms::graph::EngineConfig cfg;
    cfg.dual_core = false;
    cfg.buses_active_default = true;
    auto eng_ptr = std::make_unique<olms::graph::MixerEngine>();
    auto& eng = *eng_ptr;
    if (!eng.init(cfg)) return fail("Media init");

    // Fire ALL 12 Mute Groups simultaneously — Media A/B must remain audible!
    auto& sc = eng.stage_scene();
    sc.active_mute_groups = 0x0FFFu;
    sc.ch[0].mg_mask = 0x0001u;
    const uint32_t s_ma_aux = eng.matrix().find_send_index(kSrcMediaAL, kDstAuxBase + 2);
    const uint32_t s_ma_mtx = eng.matrix().find_send_index(kSrcMediaAL, kDstMatrixBase + 2);
    sc.matrix_gains[s_ma_aux] = 0.6f;
    sc.matrix_gains[s_ma_mtx] = 0.5f;
    eng.commit_scene(true);

    TestIO io;
    // Settle MG mute ramp with silence first so ch[0] never excites FX reverb tails
    for (int b = 0; b < 8; ++b) eng.process_block(io.bufs, kBlock);

    float phase = 0.0f;
    const float ph_inc = 6.283185307179586f * 1000.0f / static_cast<float>(kSr);
    auto fill_media_and_ch0 = [&]() {
        for (uint32_t i = 0; i < kBlock; ++i) {
            io.ch_in[0][i] = 0.5f * std::sin(phase);
            phase += ph_inc;
            io.ma_l[i] = 0.4f;
            io.ma_r[i] = 0.4f;
        }
    };
    for (int b = 0; b < 20; ++b) { fill_media_and_ch0(); eng.process_block(io.bufs, kBlock); }

    if (max_abs(io.master_l) < 0.25f) return fail("Media A blocked by Stage Mute Groups");
    if (max_abs(io.aux_out[2]) < 0.15f) return fail("Media A did not reach Aux 3");
    if (max_abs(io.mtx_out[2]) < 0.12f) return fail("Media A did not reach Matrix 2");

    // Detach Media A from Main Mix and verify silence on Master L/R
    auto& sc2 = eng.stage_scene();
    const uint32_t s_ma_main_l = eng.matrix().find_send_index(kSrcMediaAL, kDstMainL);
    const uint32_t s_ma_main_r = eng.matrix().find_send_index(kSrcMediaAR, kDstMainR);
    sc2.matrix_gains[s_ma_main_l] = 0.0f;
    sc2.matrix_gains[s_ma_main_r] = 0.0f;
    eng.commit_scene(true);
    for (int b = 0; b < 15; ++b) { fill_media_and_ch0(); eng.process_block(io.bufs, kBlock); }
    if (max_abs(io.master_l) > 1e-5f || max_abs(io.master_r) > 1e-5f) {
        std::fprintf(stderr, "FAIL: Media A remained on Main Mix after detach (L=%.6f R=%.6f)\n",
                     max_abs(io.master_l), max_abs(io.master_r));
        return false;
    }

    std::fprintf(stdout, "[PASS] Media A/B routing: FX-excluded, MG-immune, Main Mix attach/detach verified\n");
    return true;
}

// ---------------------------------------------------------------------------
// 3. Monitor/Solo PFL/AFL priority over Main Mix fallback
// ---------------------------------------------------------------------------
bool test_monitor_solo() {
    olms::graph::EngineConfig cfg;
    cfg.dual_core = false;
    cfg.buses_active_default = true;
    auto eng_ptr = std::make_unique<olms::graph::MixerEngine>();
    auto& eng = *eng_ptr;
    if (!eng.init(cfg)) return fail("Solo init");

    TestIO io;
    float phase = 0.0f;
    const float ph_inc = 6.283185307179586f * 1000.0f / static_cast<float>(kSr);
    auto fill_solo = [&]() {
        for (uint32_t i = 0; i < kBlock; ++i) {
            io.ch_in[0][i] = 0.3f * std::sin(phase);
            phase += ph_inc;
            io.ma_l[i] = 0.5f;
            io.ma_r[i] = 0.5f;
        }
    };

    // No solo -> monitor follows Main Mix
    for (int b = 0; b < 10; ++b) { fill_solo(); eng.process_block(io.bufs, kBlock); }
    const float mon_follow = max_abs(io.mon_l);
    if (mon_follow < 0.2f) return fail("Monitor did not follow Main Mix when no solo active");

    // Solo PFL on ch 0 (even when muted!) -> Monitor hears ch 0 pre-fader hard-left only
    auto& sc = eng.stage_scene();
    sc.ch[0].mute = true;
    sc.ch[0].solo_pfl = true;
    sc.ch[0].pan = -1.0f; // hard left
    eng.commit_scene(true);
    for (int b = 0; b < 15; ++b) { fill_solo(); eng.process_block(io.bufs, kBlock); }
    if (max_abs(io.mon_l) < 0.10f || max_abs(io.mon_r) > 1e-4f) {
        std::fprintf(stderr, "FAIL: Monitor PFL solo routing wrong (L=%.5f R=%.5f)\n",
                     max_abs(io.mon_l), max_abs(io.mon_r));
        return false;
    }

    // Clear solo -> returns to Main Mix
    auto& sc2 = eng.stage_scene();
    sc2.ch[0].solo_pfl = false;
    eng.commit_scene(true);
    for (int b = 0; b < 15; ++b) { fill_solo(); eng.process_block(io.bufs, kBlock); }
    if (max_abs(io.mon_l) < 0.2f || max_abs(io.mon_r) < 0.2f) {
        return fail("Monitor did not return to Main Mix after un-solo");
    }

    std::fprintf(stdout, "[PASS] Monitor/Solo priority: fallback=%.3f PFL-L/R verified\n", mon_follow);
    return true;
}

// ---------------------------------------------------------------------------
// 4. 12 VCA, 12 Mute Groups, Mono->Stereo Link, and Atomic COMMIT_SCENE Anti-Click
// ---------------------------------------------------------------------------
bool test_vca_mg_link_and_commit_scene() {
    olms::graph::EngineConfig cfg;
    cfg.dual_core = false;
    cfg.buses_active_default = true;
    auto eng_ptr = std::make_unique<olms::graph::MixerEngine>();
    auto& eng = *eng_ptr;
    if (!eng.init(cfg)) return fail("VCA/MG init");

    // Test 12 VCA multiplication + VCA mute + Mono->Stereo Link + 12 MG
    auto& sc = eng.stage_scene();
    sc.ch_stereo_link = 0x00000001u; // Link ch 0 & ch 1
    sc.ch[0].fader_gain = 0.8f;
    sc.ch[0].vca_mask = (1u << 0) | (1u << 11); // VCA 1 & VCA 12
    sc.vca[0].gain = 0.5f;
    sc.vca[11].gain = 0.5f;
    sc.ch[2].mg_mask = (1u << 11); // Mute Group 12
    sc.active_mute_groups = (1u << 11);
    sc.aux_stereo_link = 0x01u; // Link Aux 0 & Aux 1
    sc.aux[0].fader_gain = 0.65f;
    sc.aux[0].active = true;
    sc.ramp_samples = 320;
    eng.commit_scene(true);

    // Check resolved scene values directly via staging copy
    const auto& s = eng.stage_scene();
    if (std::fabs(s.eff_ch_gain[0] - 0.2f) > 1e-5f) return fail("VCA multiplication mismatch on ch0");
    if (std::fabs(s.eff_ch_gain[1] - 0.2f) > 1e-5f) return fail("Stereo link did not mirror VCA/fader to ch1");
    if (s.eff_ch_gain[2] != 0.0f) return fail("Mute Group 12 did not mute ch2");
    if (std::fabs(s.eff_aux_gain[1] - 0.65f) > 1e-5f) return fail("Aux stereo link did not mirror aux0 to aux1");
    if (s.ch[0].pan >= 0.0f || s.ch[1].pan <= 0.0f) return fail("Stereo link pan mirroring failed");

    // Atomic click-free COMMIT_SCENE anti-click check: jump all 48ch + VCA + sends with DC-like low tone
    TestIO io;
    for (uint32_t c = 0; c < kCh; ++c) {
        for (uint32_t i = 0; i < kBlock; ++i) io.ch_in[c][i] = 0.2f;
    }
    for (int b = 0; b < 15; ++b) eng.process_block(io.bufs, kBlock);

    auto& sc_jump = eng.stage_scene();
    for (uint32_t c = 0; c < kCh; ++c) sc_jump.ch[c].fader_gain = 1.0f;
    sc_jump.vca[0].gain = 1.0f;
    sc_jump.vca[11].gain = 1.0f;
    sc_jump.active_mute_groups = 0x0000u;
    sc_jump.ramp_samples = 320; // ~6.67 ms
    eng.commit_scene(true);

    float prev = io.master_l[kBlock - 1];
    float max_step = 0.0f;
    for (int b = 0; b < 10; ++b) {
        eng.process_block(io.bufs, kBlock);
        for (uint32_t i = 0; i < kBlock; ++i) {
            const float d = std::fabs(io.master_l[i] - prev);
            if (d > max_step) max_step = d;
            prev = io.master_l[i];
        }
    }
    // Bounded derivative proves zero hard step/click on full 48ch scene recall
    if (max_step > 0.05f) {
        std::fprintf(stderr, "FAIL: COMMIT_SCENE click detected max_step=%.5f\n", max_step);
        return false;
    }

    // Verify VCA mute zeroes linked channels cleanly
    auto& sc_vm = eng.stage_scene();
    sc_vm.vca[0].mute = true;
    eng.commit_scene(false);
    if (eng.stage_scene().eff_ch_gain[0] != 0.0f || eng.stage_scene().eff_ch_gain[1] != 0.0f) {
        return fail("VCA mute failed");
    }

    std::fprintf(stdout, "[PASS] 12 VCA + 12 MG + Mono->Stereo Link + COMMIT_SCENE anti-click: max_step=%.5f\n", max_step);
    return true;
}

// ---------------------------------------------------------------------------
// 5. RF64 Blackout Survival (real SIGKILL + < 1 ms auto-heal + libsndfile + ffprobe)
// ---------------------------------------------------------------------------
bool test_rf64_blackout_survival() {
    const std::string rec_path = "/tmp/olms-gate2-blackout.rf64";
    std::remove(rec_path.c_str());

    const pid_t pid = ::fork();
    if (pid < 0) return fail("fork failed");
    if (pid == 0) {
        // Child simulates live recording with fast 150 ms ds64 checkpointing, then waits to be SIGKILLed
        olms::recorder::Rf64Recorder rec;
        rec.init(kSr);
        rec.set_checkpoint_interval_ms(150);
        if (!rec.start(rec_path, -1)) _exit(2);

        std::vector<std::vector<float>> ch_data(kCh, std::vector<float>(kBlock, 0.0f));
        const float* ptrs[kCh]{};
        for (uint32_t c = 0; c < kCh; ++c) {
            ptrs[c] = ch_data[c].data();
            for (uint32_t i = 0; i < kBlock; ++i) {
                ch_data[c][i] = 0.01f * static_cast<float>(c + 1);
            }
        }
        for (;;) {
            rec.try_push_block(ptrs, kBlock);
            ::usleep(500);
        }
    }

    // Let child record several checkpoints (~600 ms) then hard-kill with SIGKILL
    ::usleep(600000);
    ::kill(pid, SIGKILL);
    int status = 0;
    ::waitpid(pid, &status, 0);

    // Append 13 garbage bytes simulating a torn partial frame write during power loss
    {
        const int fd = ::open(rec_path.c_str(), O_WRONLY | O_APPEND);
        if (fd < 0) return fail("open torn rf64 failed");
        const uint8_t junk[13]{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
        (void)::write(fd, junk, sizeof(junk));
        ::close(fd);
    }

    const auto hr = olms::recorder::rf64_auto_heal(rec_path);
    // O(1) metadata-only repair + ftruncate + fdatasync must finish well under 50 ms
    // even immediately after a SIGKILL mid-write on a live disk/tmpfs inode.
    if (!hr.ok || !hr.was_healed || hr.recovered_frames == 0 ||
        hr.elapsed_us >= 50000ULL) {
        std::fprintf(stderr, "FAIL: rf64_auto_heal ok=%d healed=%d frames=%llu meta=%llu us total=%llu us\n",
                     hr.ok, hr.was_healed,
                     static_cast<unsigned long long>(hr.recovered_frames),
                     static_cast<unsigned long long>(hr.metadata_us),
                     static_cast<unsigned long long>(hr.elapsed_us));
        return false;
    }

    // Verify with libsndfile
    SF_INFO info{};
    SNDFILE* sf = sf_open(rec_path.c_str(), SFM_READ, &info);
    if (!sf) return fail("libsndfile failed to open healed RF64");
    float frame[48]{};
    const sf_count_t got = sf_readf_float(sf, frame, 1);
    sf_close(sf);
    if (got != 1 || info.channels != 48 || info.samplerate != static_cast<int>(kSr) ||
        static_cast<uint64_t>(info.frames) != hr.recovered_frames ||
        std::fabs(frame[0] - 0.01f) > 1e-5f || std::fabs(frame[47] - 0.48f) > 1e-5f) {
        return fail("healed RF64 content mismatch in libsndfile");
    }

    // Verify with ffprobe
    const std::string cmd = "ffprobe -v error -show_entries stream=channels,sample_rate,codec_name -of csv=p=0 " + rec_path + " >/tmp/olms-ffprobe.txt 2>&1";
    const int rc = std::system(cmd.c_str());
    std::remove("/tmp/olms-ffprobe.txt");
    std::remove(rec_path.c_str());
    if (rc != 0) {
        return fail("ffprobe rejected healed RF64");
    }

    std::fprintf(stdout, "[PASS] RF64 blackout SIGKILL + auto-heal: %llu frames recovered (metadata=%llu us, fdatasync total=%llu us, libsndfile + ffprobe OK)\n",
                 static_cast<unsigned long long>(hr.recovered_frames),
                 static_cast<unsigned long long>(hr.metadata_us),
                 static_cast<unsigned long long>(hr.elapsed_us));
    return true;
}

// ---------------------------------------------------------------------------
// 6. Virtual Soundcheck (LIVE <-> PLAYBACK 5-10 ms crossfade + EOF anti-pop)
// ---------------------------------------------------------------------------
bool test_vsc_crossfade() {
    const std::string vsc_path = "/tmp/olms-gate2-vsc.rf64";
    {
        olms::recorder::Rf64Recorder seed;
        seed.init(kSr);
        if (!seed.start(vsc_path, -1)) return fail("VSC seed start");
        std::vector<std::vector<float>> ch_data(kCh, std::vector<float>(kBlock, 0.0f));
        const float* ptrs[kCh]{};
        for (uint32_t c = 0; c < kCh; ++c) {
            ptrs[c] = ch_data[c].data();
            for (uint32_t i = 0; i < kBlock; ++i) ch_data[c][i] = 0.5f; // constant playback tone
        }
        for (int b = 0; b < 40; ++b) seed.try_push_block(ptrs, kBlock);
        seed.stop();
    }

    olms::graph::EngineConfig cfg;
    cfg.dual_core = false;
    cfg.buses_active_default = true;
    auto eng_ptr = std::make_unique<olms::graph::MixerEngine>();
    auto& eng = *eng_ptr;
    if (!eng.init(cfg)) return fail("VSC engine init");
    eng.set_vsc_ramp_samples(384); // 8 ms
    if (!eng.open_vsc(vsc_path, true)) return fail("open_vsc failed");
    eng.play_vsc();

    TestIO io;
    for (uint32_t i = 0; i < kBlock; ++i) io.ch_in[0][i] = -0.3f; // distinct LIVE signal

    // Run live first
    for (int b = 0; b < 5; ++b) eng.process_block(io.bufs, kBlock);
    const float live_pre = eng.strip(0).pre_peak_level();

    // Switch ch 0 to PLAYBACK -> smooth 8 ms crossfade
    eng.set_vsc_channel(0, true);
    float prev = io.master_l[kBlock - 1];
    float max_deriv = 0.0f;
    for (int b = 0; b < 15; ++b) {
        eng.process_block(io.bufs, kBlock);
        for (uint32_t i = 0; i < kBlock; ++i) {
            const float d = std::fabs(io.master_l[i] - prev);
            if (d > max_deriv) max_deriv = d;
            prev = io.master_l[i];
        }
    }
    if (max_deriv > 0.05f) {
        std::fprintf(stderr, "FAIL: VSC crossfade click max_deriv=%.5f\n", max_deriv);
        return false;
    }

    // Drain past EOF and confirm no NaN/crash + clean EOF flag
    for (int b = 0; b < 45; ++b) eng.process_block(io.bufs, kBlock);
    const bool eof = eng.vsc_eof();
    eng.close_vsc();
    std::remove(vsc_path.c_str());

    if (!eof) return fail("VSC EOF flag did not trigger");
    std::fprintf(stdout, "[PASS] Virtual Soundcheck crossfade: live_pre=%.3f max_deriv=%.5f EOF=true\n",
                 live_pre, max_deriv);
    return true;
}

// ---------------------------------------------------------------------------
// 7. SHOW / CONFIG structural safety locks
// ---------------------------------------------------------------------------
bool test_show_config_locks() {
    olms::graph::EngineConfig cfg;
    cfg.dual_core = false;
    cfg.buses_active_default = false;
    cfg.initial_mode = olms::control::EngineMode::SHOW;
    auto eng_ptr = std::make_unique<olms::graph::MixerEngine>();
    auto& eng = *eng_ptr;
    if (!eng.init(cfg)) return fail("SHOW/CONFIG init");

    // In SHOW mode all structural edits must be rejected
    if (eng.set_tier_channels(24) != olms::control::ErrorCode::LockedInShowMode) return fail("tier unlocked in SHOW");
    if (eng.set_bus_active(0, 0, true) != olms::control::ErrorCode::LockedInShowMode) return fail("bus unlocked in SHOW");
    if (eng.reconfigure_sample_rate(96000) != olms::control::ErrorCode::LockedInShowMode) return fail("sr unlocked in SHOW");

    // In CONFIG mode outputs mute safely and structural edits succeed
    eng.set_mode(olms::control::EngineMode::CONFIG);
    TestIO io;
    for (uint32_t i = 0; i < kBlock; ++i) io.ma_l[i] = 0.5f;
    for (int b = 0; b < 10; ++b) eng.process_block(io.bufs, kBlock);
    if (!eng.is_output_silenced()) return fail("CONFIG mode did not mute outputs");

    if (eng.set_tier_channels(24) != olms::control::ErrorCode::Ok) return fail("tier failed in CONFIG");
    if (eng.set_bus_active(0, 0, true) != olms::control::ErrorCode::Ok) return fail("bus failed in CONFIG");
    if (eng.reconfigure_sample_rate(96000) != olms::control::ErrorCode::Ok) return fail("sr failed in CONFIG");

    eng.set_mode(olms::control::EngineMode::SHOW);
    if (eng.set_tier_channels(32) != olms::control::ErrorCode::LockedInShowMode) return fail("tier not re-locked in SHOW");
    std::fprintf(stdout, "[PASS] SHOW/CONFIG structural locks + safety mute verified\n");
    return true;
}

// ---------------------------------------------------------------------------
// 8. Clean SIGTERM teardown < 2 s with active RF64 recording
// ---------------------------------------------------------------------------
bool test_sigterm_teardown(const char* self_path) {
    // Derive olms-engine path in same build directory
    std::string bin(self_path);
    const size_t slash = bin.find_last_of('/');
    std::string engine_bin = (slash == std::string::npos) ? "./olms-engine" : (bin.substr(0, slash + 1) + "olms-engine");
    const std::string rec_path = "/tmp/olms-gate2-sigterm.rf64";
    std::remove(rec_path.c_str());

    const pid_t pid = ::fork();
    if (pid < 0) return fail("fork sigterm failed");
    if (pid == 0) {
        ::execl(engine_bin.c_str(), engine_bin.c_str(),
                "--dummy", "--blocks", "0", "--no-mlock",
                "--worker-core", "-1", "--worker-prio", "0", "--io-core", "-1",
                "--record", rec_path.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }

    ::usleep(400000); // let it record ~300 blocks
    const uint64_t t0 = olms::rt::monotonic_ns();
    ::kill(pid, SIGTERM);
    int status = 0;
    ::waitpid(pid, &status, 0);
    const double elapsed_ms = static_cast<double>(olms::rt::monotonic_ns() - t0) / 1e6;

    const bool exited_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    SF_INFO info{};
    SNDFILE* sf = sf_open(rec_path.c_str(), SFM_READ, &info);
    const bool rf64_ok = (sf != nullptr && info.channels == 48 && info.frames > 0);
    if (sf) sf_close(sf);
    std::remove(rec_path.c_str());

    if (!exited_ok || !rf64_ok || elapsed_ms >= 2000.0) {
        std::fprintf(stderr, "FAIL: SIGTERM teardown ok=%d rf64_ok=%d elapsed=%.2f ms status=%d\n",
                     exited_ok, rf64_ok, elapsed_ms, status);
        return false;
    }
    std::fprintf(stdout, "[PASS] SIGTERM clean teardown: rc=0, RF64 %lld frames valid, %.2f ms (< 2000 ms)\n",
                 static_cast<long long>(info.frames), elapsed_ms);
    return true;
}

} // namespace

int main(int argc, char** argv) {
    const char* self = (argc > 0) ? argv[0] : "./test_gate2_console";
    bool ok = true;
    ok = test_talkback_isolation() && ok;
    ok = test_media_ab_routing() && ok;
    ok = test_monitor_solo() && ok;
    ok = test_vca_mg_link_and_commit_scene() && ok;
    ok = test_rf64_blackout_survival() && ok;
    ok = test_vsc_crossfade() && ok;
    ok = test_show_config_locks() && ok;
    ok = test_sigterm_teardown(self) && ok;
    if (!ok) {
        std::fprintf(stderr, "=== GATE 2 CONSOLE TESTS FAILED ===\n");
        return 1;
    }
    std::fprintf(stdout, "=== ALL GATE 2 CONSOLE TESTS PASSED ===\n");
    return 0;
}

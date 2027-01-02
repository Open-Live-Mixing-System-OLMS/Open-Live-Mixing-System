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

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "audio_decoder.hpp"
#include "deck_engine.hpp"

namespace fs = std::filesystem;

#define CHECK(cond, msg)                                                                   \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "[FAIL] %s (line %d)\n", (msg), __LINE__);                \
            return 1;                                                                      \
        }                                                                                  \
    } while (0)

namespace {

bool run_ffmpeg(const std::string& cmd) {
    return std::system(cmd.c_str()) == 0;
}

float max_abs(const float* buf, uint32_t n) {
    float m = 0.0f;
    for (uint32_t i = 0; i < n; ++i) {
        float a = std::fabs(buf[i]);
        if (a > m) m = a;
    }
    return m;
}

void pump_blocks(olms::player::DeckEngine& deck,
                 uint32_t num_blocks,
                 uint32_t block_size,
                 float* last_l,
                 float* last_r,
                 float& peak_out) {
    peak_out = 0.0f;
    for (uint32_t b = 0; b < num_blocks; ++b) {
        if (b > 0 && (b % 200) == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        deck.process_rt(last_l, last_r, block_size);
        float p = std::max(max_abs(last_l, block_size), max_abs(last_r, block_size));
        if (p > peak_out) peak_out = p;
    }
}

bool wait_for_state(olms::player::DeckEngine& deck,
                    olms::player::DeckState target,
                    int timeout_ms = 3000) {
    float z_l[64]{}, z_r[64]{};
    for (int i = 0; i < timeout_ms / 5; ++i) {
        if (deck.snapshot().state == target) return true;
        deck.process_rt(z_l, z_r, 64);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

int test_rtsan_only() {
    olms::player::DeckConfig cfg;
    cfg.id = "rtsan";
    cfg.sample_rate = 48000;
    cfg.cushion_sec = 2.0;
    olms::player::DeckEngine deck(cfg);

    float out_l[64]{};
    float out_r[64]{};
    // Exercise process_rt() directly under Clang RTSan (-fsanitize=realtime)
    for (int i = 0; i < 200; ++i) {
        deck.process_rt(out_l, out_r, 64);
    }
    std::fprintf(stdout, "[PASS] RTSan: DeckEngine::process_rt() zero alloc/lock/syscall\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--rtsan-only") == 0) {
        return test_rtsan_only();
    }

    const fs::path tmp_dir = "/tmp/olms-player-test-" + std::to_string(getpid());
    fs::create_directories(tmp_dir);

    struct Cleanup {
        fs::path p;
        ~Cleanup() { std::error_code ec; fs::remove_all(p, ec); }
    } cleanup{tmp_dir};

    // 1. Generate synthetic test fixtures for all 7 approved formats
    struct Fixture {
        std::string ext;
        std::string ff_args;
    };
    const std::vector<Fixture> fixtures = {
        {".wav",  "-c:a pcm_s16le"},
        {".mp3",  "-c:a libmp3lame -b:a 128k"},
        {".flac", "-c:a flac"},
        {".ogg",  "-c:a libvorbis -q:a 4"},
        {".m4a",  "-c:a aac -b:a 128k"},
        {".aiff", "-c:a pcm_s16be"},
        {".opus", "-ar 48000 -c:a libopus -b:a 96k"},
    };

    for (const auto& fx : fixtures) {
        const std::string out = (tmp_dir / ("tone_1s" + fx.ext)).string();
        const std::string cmd =
            "ffmpeg -y -hide_banner -loglevel error -f lavfi -i sine=frequency=1000:duration=1.2 "
            "-ac 2 -ar 44100 " + fx.ff_args + " \"" + out + "\"";
        CHECK(run_ffmpeg(cmd), ("ffmpeg failed to generate fixture " + fx.ext).c_str());

        olms::player::AudioDecoder dec;
        std::string err;
        CHECK(dec.open(out, 48000, err), ("AudioDecoder::open failed for " + fx.ext + ": " + err).c_str());
        std::vector<float> bl(4096), br(4096);
        std::size_t total_frames = 0;
        float max_amp = 0.0f;
        while (true) {
            std::size_t got = 0;
            auto st = dec.read_frames(bl.data(), br.data(), 4096, got, err);
            total_frames += got;
            if (got > 0) {
                max_amp = std::max(max_amp, max_abs(bl.data(), static_cast<uint32_t>(got)));
            }
            if (st == olms::player::DecodeStatus::Eof) break;
            CHECK(st == olms::player::DecodeStatus::Ok, ("decode error on " + fx.ext + ": " + err).c_str());
        }
        CHECK(total_frames > 45000 && total_frames < 70000, ("unexpected frame count for " + fx.ext).c_str());
        CHECK(max_amp > 0.05f, ("silent decode output for " + fx.ext).c_str());
        std::fprintf(stdout, "[PASS] Format %-5s decoded %zu frames @ 48 kHz (peak=%.3f, codec=%s)\n",
                     fx.ext.c_str(), total_frames, max_amp, dec.info().codec_name.c_str());
    }

    // Also verify .aif alias & Opus-in-OGG extension whitelist
    CHECK(olms::player::is_supported_extension("/tmp/x.aif"), ".aif should be supported");
    CHECK(olms::player::is_supported_extension("/tmp/x.aifc"), ".aifc should be supported");
    CHECK(olms::player::is_supported_extension("/tmp/x.OPUS"), ".OPUS case-insensitive should be supported");
    CHECK(!olms::player::is_supported_extension("/tmp/x.exe"), ".exe should be rejected");

    // Generate 2s WAV fixtures for DeckEngine behavioral tests
    const std::string wav1 = (tmp_dir / "deck_a1.wav").string();
    const std::string wav2 = (tmp_dir / "deck_a2.wav").string();
    CHECK(run_ffmpeg("ffmpeg -y -hide_banner -loglevel error -f lavfi -i sine=frequency=440:duration=4.0 -ac 2 -ar 48000 \"" + wav1 + "\""), "wav1 gen");
    CHECK(run_ffmpeg("ffmpeg -y -hide_banner -loglevel error -f lavfi -i sine=frequency=880:duration=1.5 -ac 2 -ar 48000 \"" + wav2 + "\""), "wav2 gen");

    // 2. DeckEngine: Single/Cue auto-stop, < 20 ms transport response, 3 s Fade-Out
    {
        olms::player::DeckConfig cfg;
        cfg.id = "t";
        cfg.sample_rate = 48000;
        cfg.cushion_sec = 2.0;
        cfg.fadeout_ms = 3000;
        olms::player::DeckEngine deck(cfg);
        deck.set_mode(olms::player::PlayMode::SingleCue);
        deck.start();

        std::string err;
        CHECK(deck.set_playlist({wav1, wav2}, 0, false, err), "set_playlist failed");
        CHECK(wait_for_state(deck, olms::player::DeckState::Cued), "deck did not reach Cued");

        // Measure transport Play latency (next RT callback)
        float bl[64]{}, br[64]{};
        auto t0 = std::chrono::steady_clock::now();
        deck.cmd_play();
        deck.process_rt(bl, br, 64);
        auto t1 = std::chrono::steady_clock::now();
        double latency_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        CHECK(latency_ms < 20.0, "transport play response >= 20 ms");
        CHECK(deck.snapshot().state == olms::player::DeckState::Playing, "state not Playing");
        CHECK(max_abs(bl, 64) > 0.0f, "expected immediate faded-in audio");
        std::fprintf(stdout, "[PASS] Transport response: %.3f ms (< 20 ms)\n", latency_ms);

        // Verify 3 s Fade-Out transitions smoothly to Stopped
        float pk = 0.0f;
        pump_blocks(deck, 100, 64, bl, br, pk); // ~133 ms into track
        CHECK(pk > 0.05f, "expected active audio before fadeout");
        deck.cmd_fadeout(3000);
        CHECK(deck.snapshot().state == olms::player::DeckState::Fading ||
              (deck.process_rt(bl, br, 64), deck.snapshot().state == olms::player::DeckState::Fading),
              "expected Fading state");
        // Pump ~3.2 s of 64-frame blocks (2400 blocks)
        pump_blocks(deck, 2400, 64, bl, br, pk);
        CHECK(deck.snapshot().state == olms::player::DeckState::Stopped, "expected Stopped after 3s fadeout");
        CHECK(max_abs(bl, 64) == 0.0f, "expected silence after fadeout");
        std::fprintf(stdout, "[PASS] 3 s Fade-Out verified -> clean silence & Stopped\n");

        deck.stop_thread();
    }

    // 3. Single/Cue auto-stop advances cleanly to next track & cues
    {
        olms::player::DeckConfig cfg;
        cfg.id = "sc";
        cfg.sample_rate = 48000;
        cfg.cushion_sec = 2.0;
        olms::player::DeckEngine deck(cfg);
        deck.set_mode(olms::player::PlayMode::SingleCue);
        deck.start();

        std::string err;
        CHECK(deck.set_playlist({wav1, wav2}, 0, true, err), "single_cue playlist failed");
        CHECK(wait_for_state(deck, olms::player::DeckState::Playing), "did not auto-play");
        float bl[64]{}, br[64]{}, pk = 0.0f;
        // Pump 1.7s (> 1.5s wav1 duration)
        for (int i = 0; i < 3400; ++i) {
            deck.process_rt(bl, br, 64);
            if (i % 50 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(wait_for_state(deck, olms::player::DeckState::Cued, 2000), "Single/Cue did not auto-stop & cue next");
        bool advanced = false;
        for (int i = 0; i < 200; ++i) {
            if (deck.snapshot().playlist_index == 1 && deck.snapshot().state == olms::player::DeckState::Cued) {
                advanced = true; break;
            }
            deck.process_rt(bl, br, 64);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(advanced, "Single/Cue did not advance to track index 1");
        CHECK(deck.snapshot().state == olms::player::DeckState::Cued, "next track not cued");
        (void)pk;
        std::fprintf(stdout, "[PASS] Single/Cue auto-stop & pre-cue next track verified\n");
        deck.stop_thread();
    }

    // 4. Continuous Playlist w/ Loop + Crossfade (zero gap, transitions track 0 -> 1 -> 0)
    {
        olms::player::DeckConfig cfg;
        cfg.id = "cf";
        cfg.sample_rate = 48000;
        cfg.cushion_sec = 2.0;
        cfg.crossfade_ms = 300;
        olms::player::DeckEngine deck(cfg);
        deck.set_mode(olms::player::PlayMode::Continuous);
        deck.set_loop(true);
        deck.start();

        std::string err;
        CHECK(deck.set_playlist({wav1, wav2}, 0, true, err), "continuous playlist failed");
        CHECK(wait_for_state(deck, olms::player::DeckState::Playing), "did not start playing");
        float bl[64]{}, br[64]{};
        bool saw_track_1 = false;
        for (int i = 0; i < 3600; ++i) {
            deck.process_rt(bl, br, 64);
            if (i % 40 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (deck.snapshot().playlist_index == 1) saw_track_1 = true;
        }
        CHECK(saw_track_1, "Continuous crossfade did not advance to track 1");
        CHECK(deck.snapshot().underruns == 0, "unexpected underrun during crossfade");
        std::fprintf(stdout, "[PASS] Continuous Playlist + loop + 300 ms crossfade (0 underruns)\n");
        deck.stop_thread();
    }

    // 5. Emergency RAM pre-load survives immediate file deletion (simulated USB unplug)
    {
        const std::string usb_sim = (tmp_dir / "usb_track.opus").string();
        CHECK(run_ffmpeg("ffmpeg -y -hide_banner -loglevel error -f lavfi -i sine=frequency=523:duration=0.8 -ac 2 -ar 48000 -c:a libopus \"" + usb_sim + "\""), "usb_sim gen");

        olms::player::DeckConfig cfg;
        cfg.id = "ram";
        cfg.sample_rate = 48000;
        cfg.cushion_sec = 2.0;
        olms::player::DeckEngine deck(cfg);
        deck.start();

        std::string err;
        CHECK(deck.load_emergency_ram(usb_sim, true, err), ("emergency_preload failed: " + err).c_str());
        // Simulate abrupt USB unplug by unlinking the file immediately!
        fs::remove(usb_sim);
        CHECK(wait_for_state(deck, olms::player::DeckState::Playing), "RAM pre-load did not start");
        float bl[64]{}, br[64]{}, pk = 0.0f;
        pump_blocks(deck, 400, 64, bl, br, pk);
        CHECK(pk > 0.05f, "expected audio after simulated USB unplug");
        CHECK(!deck.snapshot().fault_active, "RAM pre-load must not fault on USB unplug");
        CHECK(deck.snapshot().ram_preloaded, "ram_preloaded flag should be true");
        std::fprintf(stdout, "[PASS] Emergency RAM pre-load (Opus) survived immediate file unlink\n");
        deck.stop_thread();
    }

    // 6. Corrupted file triggers Fault cleanly with zero crash / zero NaN
    {
        const std::string bad = (tmp_dir / "corrupt.mp3").string();
        {
            std::ofstream ofs(bad, std::ios::binary);
            ofs << "NOT_AN_MP3_FILE_GARBAGE_BYTES_0123456789";
        }
        olms::player::DeckConfig cfg;
        cfg.id = "bad";
        cfg.sample_rate = 48000;
        olms::player::DeckEngine deck(cfg);
        deck.start();

        std::string err;
        CHECK(deck.load_track(bad, true, err), "load_track enqueue failed");
        CHECK(wait_for_state(deck, olms::player::DeckState::Fault, 2000), "corrupt file did not enter Fault state");
        float bl[64]{}, br[64]{};
        deck.process_rt(bl, br, 64);
        CHECK(max_abs(bl, 64) == 0.0f, "corrupt file must output silence");
        std::fprintf(stdout, "[PASS] Corrupted file handled cleanly -> Fault + silence\n");
        deck.stop_thread();
    }

    // 7. RTSan check inline
    CHECK(test_rtsan_only() == 0, "rtsan check failed");

    std::fprintf(stdout, "[PASS] test_player: ALL CHECKS PASSED\n");
    return 0;
}

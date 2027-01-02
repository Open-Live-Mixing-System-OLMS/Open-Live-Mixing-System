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

#ifndef OLMS_ENGINE_NET_INSERT_GUARD_HPP
#define OLMS_ENGINE_NET_INSERT_GUARD_HPP

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace olms::dsp {

enum class NetInsertRoute : uint8_t {
    Dry = 0,
    PrimaryWet = 1,
    StandbyWet = 2,
};

// Lock-free, zero-allocation, RTSan-clean stereo network insert guard.
// Detects remote --dsp-node failure in < 1 ms (atomic health flag, port
// disconnect, null buffer, or non-finite samples) and crossfades smoothly
// over 5.0 ms (240 samples @ 48 kHz) to hot-standby PC-B or local dry.
// Rejoin back to PrimaryWet requires `rejoin_stable_blocks` consecutive
// healthy blocks to prevent flapping, then crossfades over 5.0 ms.
struct NetInsertGuard {
    static constexpr uint32_t kDefaultRampSamples = 240;     // 5.0 ms @ 48 kHz
    static constexpr uint32_t kDefaultRejoinStableBlocks = 16; // ~21 ms @ 64 fr

    // Control plane atomics (written from Core 0 / JACK port-connect callback)
    std::atomic<bool> enabled{false};
    std::atomic<bool> primary_healthy{false};
    std::atomic<bool> standby_healthy{false};
    std::atomic<bool> primary_connected{false};
    std::atomic<bool> standby_connected{false};

    // Telemetry atomics (read from Core 0)
    std::atomic<uint8_t> active_route{static_cast<uint8_t>(NetInsertRoute::Dry)};
    std::atomic<uint32_t> fallback_events{0};
    std::atomic<uint32_t> rejoin_events{0};

    // RT-owned state (touched strictly inside audio callback)
    uint32_t ramp_samples{kDefaultRampSamples};
    uint32_t rejoin_stable_blocks{kDefaultRejoinStableBlocks};
    uint32_t pri_stable_count{0};
    NetInsertRoute target_route{NetInsertRoute::Dry};

    // Current per-sample blend weights (always sum to 1.0f)
    float w_dry{1.0f};
    float w_pri{0.0f};
    float w_stb{0.0f};

    // Target step per sample during an active crossfade
    float d_dry{0.0f};
    float d_pri{0.0f};
    float d_stb{0.0f};
    uint32_t fade_rem{0};

    void configure(uint32_t sample_rate,
                   uint32_t ramp_ms = 5,
                   uint32_t stable_blocks = kDefaultRejoinStableBlocks) noexcept {
        const uint32_t r = (sample_rate * ramp_ms) / 1000u;
        ramp_samples = (r > 0) ? r : 1u;
        rejoin_stable_blocks = (stable_blocks > 0) ? stable_blocks : 1u;
        reset_rt_state();
    }

    void reset_rt_state() noexcept {
        pri_stable_count = 0;
        target_route = NetInsertRoute::Dry;
        w_dry = 1.0f;
        w_pri = 0.0f;
        w_stb = 0.0f;
        d_dry = 0.0f;
        d_pri = 0.0f;
        d_stb = 0.0f;
        fade_rem = 0;
        active_route.store(static_cast<uint8_t>(NetInsertRoute::Dry), std::memory_order_relaxed);
    }

    static inline bool block_is_finite(const float* l, const float* r, uint32_t nframes) noexcept {
        if (!l || !r) return false;
        for (uint32_t i = 0; i < nframes; ++i) {
            if (!std::isfinite(l[i]) || !std::isfinite(r[i])) return false;
        }
        return true;
    }

    inline void start_fade(NetInsertRoute next) noexcept {
        if (next == target_route) return;
        const NetInsertRoute prev = target_route;
        target_route = next;
        const float td = (next == NetInsertRoute::Dry) ? 1.0f : 0.0f;
        const float tp = (next == NetInsertRoute::PrimaryWet) ? 1.0f : 0.0f;
        const float ts = (next == NetInsertRoute::StandbyWet) ? 1.0f : 0.0f;
        const float inv = 1.0f / static_cast<float>(ramp_samples);
        d_dry = (td - w_dry) * inv;
        d_pri = (tp - w_pri) * inv;
        d_stb = (ts - w_stb) * inv;
        fade_rem = ramp_samples;
        active_route.store(static_cast<uint8_t>(next), std::memory_order_relaxed);
        if (prev == NetInsertRoute::PrimaryWet && next != NetInsertRoute::PrimaryWet) {
            fallback_events.fetch_add(1, std::memory_order_relaxed);
        } else if (prev != NetInsertRoute::PrimaryWet && next == NetInsertRoute::PrimaryWet) {
            rejoin_events.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Processes one stereo block. `dry_{l,r}` and `out_{l,r}` may alias safely.
    inline void process(const float* dry_l,
                        const float* dry_r,
                        const float* pri_l,
                        const float* pri_r,
                        const float* stb_l,
                        const float* stb_r,
                        float* out_l,
                        float* out_r,
                        uint32_t nframes) noexcept {
        if (__builtin_expect(!enabled.load(std::memory_order_relaxed), 1)) {
            if (out_l != dry_l) std::memcpy(out_l, dry_l, nframes * sizeof(float));
            if (out_r != dry_r) std::memcpy(out_r, dry_r, nframes * sizeof(float));
            return;
        }

        const bool pri_flag = primary_healthy.load(std::memory_order_relaxed) &&
                              primary_connected.load(std::memory_order_relaxed);
        const bool stb_flag = standby_healthy.load(std::memory_order_relaxed) &&
                              standby_connected.load(std::memory_order_relaxed);

        const bool pri_ok = pri_flag && block_is_finite(pri_l, pri_r, nframes);
        const bool stb_ok = stb_flag && block_is_finite(stb_l, stb_r, nframes);

        // If primary drops mid-fade or returns non-finite, cut its weight safely
        // and prevent NaN propagation into the crossfade output.
        if (!pri_ok) {
            pri_stable_count = 0;
            // Zero out any corrupt primary contribution immediately if buffer is unusable.
            if (w_pri > 0.0f && (!pri_l || !pri_r || !block_is_finite(pri_l, pri_r, nframes))) {
                const float fallback_share = w_pri;
                w_pri = 0.0f;
                if (stb_ok) {
                    w_stb += fallback_share;
                } else {
                    w_dry += fallback_share;
                }
            }
            const NetInsertRoute fb = stb_ok ? NetInsertRoute::StandbyWet : NetInsertRoute::Dry;
            if (target_route != fb) {
                start_fade(fb);
            }
        } else {
            if (target_route == NetInsertRoute::PrimaryWet) {
                pri_stable_count = rejoin_stable_blocks;
            } else {
                if (pri_stable_count < rejoin_stable_blocks) {
                    ++pri_stable_count;
                }
                if (pri_stable_count >= rejoin_stable_blocks) {
                    start_fade(NetInsertRoute::PrimaryWet);
                }
            }
        }

        if (!stb_ok && w_stb > 0.0f) {
            w_dry += w_stb;
            w_stb = 0.0f;
            if (target_route == NetInsertRoute::StandbyWet) {
                start_fade(pri_ok ? NetInsertRoute::PrimaryWet : NetInsertRoute::Dry);
            }
        }

        // Fast steady-state path (zero crossfade active)
        if (__builtin_expect(fade_rem == 0, 1)) {
            if (target_route == NetInsertRoute::PrimaryWet && pri_ok) {
                if (out_l != pri_l) std::memcpy(out_l, pri_l, nframes * sizeof(float));
                if (out_r != pri_r) std::memcpy(out_r, pri_r, nframes * sizeof(float));
            } else if (target_route == NetInsertRoute::StandbyWet && stb_ok) {
                if (out_l != stb_l) std::memcpy(out_l, stb_l, nframes * sizeof(float));
                if (out_r != stb_r) std::memcpy(out_r, stb_r, nframes * sizeof(float));
            } else {
                if (out_l != dry_l) std::memcpy(out_l, dry_l, nframes * sizeof(float));
                if (out_r != dry_r) std::memcpy(out_r, dry_r, nframes * sizeof(float));
            }
            return;
        }

        // Per-sample smooth crossfade (guarantees zero clicks/pops even mid-transition)
        for (uint32_t i = 0; i < nframes; ++i) {
            const float dl = dry_l[i];
            const float dr = dry_r[i];
            const float pl = (pri_ok && w_pri > 0.0f) ? pri_l[i] : 0.0f;
            const float pr = (pri_ok && w_pri > 0.0f) ? pri_r[i] : 0.0f;
            const float sl = (stb_ok && w_stb > 0.0f) ? stb_l[i] : 0.0f;
            const float sr = (stb_ok && w_stb > 0.0f) ? stb_r[i] : 0.0f;

            out_l[i] = w_dry * dl + w_pri * pl + w_stb * sl;
            out_r[i] = w_dry * dr + w_pri * pr + w_stb * sr;

            if (fade_rem > 0) {
                w_dry += d_dry;
                w_pri += d_pri;
                w_stb += d_stb;
                --fade_rem;
                if (fade_rem == 0) {
                    w_dry = (target_route == NetInsertRoute::Dry) ? 1.0f : 0.0f;
                    w_pri = (target_route == NetInsertRoute::PrimaryWet) ? 1.0f : 0.0f;
                    w_stb = (target_route == NetInsertRoute::StandbyWet) ? 1.0f : 0.0f;
                    d_dry = d_pri = d_stb = 0.0f;
                }
            }
        }
    }
};

} // namespace olms::dsp

#endif // OLMS_ENGINE_NET_INSERT_GUARD_HPP

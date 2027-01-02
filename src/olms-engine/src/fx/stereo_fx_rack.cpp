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

#include "fx/stereo_fx_rack.hpp"

#include <cmath>
#include <cstring>
#include <new>

#include <freeverb/earlyref.hpp>
#include <freeverb/nrevb.hpp>
#include <freeverb/progenitor2.hpp>
#include <freeverb/strev.hpp>
#include <freeverb/zrev2.hpp>
#include <signalsmith-dsp/delay.h>

namespace olms::fx {

namespace {

constexpr float kTwoPi = 6.28318530717958647692f;

void init_early_ref(fv3::earlyref_f& early, double sr, float rs_factor, float width) {
    early.loadPresetReflection(FV3_EARLYREF_PRESET_1);
    early.setMuteOnChange(false);
    early.setdryr(0.0f);
    early.setwet(0.0f);
    early.setwidth(width);
    early.setLRDelay(0.3f);
    early.setLRCrossApFreq(750.0f, 4);
    early.setDiffusionApFreq(150.0f, 4);
    early.setSampleRate(sr);
    early.setRSFactor(rs_factor);
    early.setoutputhpf(80.0f);
    early.setoutputlpf(12000.0f);
    early.mute();
}

} // namespace

struct StereoFxRack::Impl {
    struct HallSlot {
        fv3::earlyref_f early;
        fv3::zrev2_f late;
        alignas(64) float early_l[kMaxBlock]{};
        alignas(64) float early_r[kMaxBlock]{};
        alignas(64) float late_in_l[kMaxBlock]{};
        alignas(64) float late_in_r[kMaxBlock]{};
        alignas(64) float late_out_l[kMaxBlock]{};
        alignas(64) float late_out_r[kMaxBlock]{};
    };

    struct RoomSlot {
        fv3::earlyref_f early;
        fv3::progenitor2_f late;
        alignas(64) float early_l[kMaxBlock]{};
        alignas(64) float early_r[kMaxBlock]{};
        alignas(64) float late_in_l[kMaxBlock]{};
        alignas(64) float late_in_r[kMaxBlock]{};
        alignas(64) float late_out_l[kMaxBlock]{};
        alignas(64) float late_out_r[kMaxBlock]{};
    };

    struct PlateSlot {
        fv3::nrevb_f nrev;
        fv3::strev_f strev;
    };

    struct StereoDelaySlot {
        signalsmith::delay::Delay<float> delay_l;
        signalsmith::delay::Delay<float> delay_r;
        float sample_rate{48000.0f};
        float max_delay_samples{120000.0f};
        float delay_samples_l{12000.0f};
        float delay_samples_r{18000.0f};
        float prev_delay_samples_l{12000.0f};
        float prev_delay_samples_r{18000.0f};
        uint32_t xfade_rem{0};
        uint32_t xfade_len{1200}; // ~25 ms @ 48 kHz
        float feedback{0.35f};
        float damp_l{0.0f};
        float damp_r{0.0f};
        float damp_coeff{0.35f};
    };

    struct StereoChorusSlot {
        signalsmith::delay::Delay<float> delay_l;
        signalsmith::delay::Delay<float> delay_r;
        float sample_rate{48000.0f};
        float base_delay_samples{720.0f};
        float depth_samples{144.0f};
        float phase{0.0f};
        float phase_inc{0.0f};
    };

    HallSlot hall[2];
    RoomSlot room[2];
    PlateSlot plate[2];
    StereoDelaySlot delay;
    StereoChorusSlot chorus;
};

StereoFxRack::StereoFxRack() noexcept = default;

StereoFxRack::~StereoFxRack() noexcept {
    delete impl_;
    impl_ = nullptr;
}

bool StereoFxRack::init(double sample_rate) noexcept {
    if (!impl_) {
        impl_ = new (std::nothrow) Impl();
        if (!impl_) {
            return false;
        }
    }

    // Slots 0, 1: Dragonfly Hall
    for (int i = 0; i < 2; ++i) {
        init_early_ref(impl_->hall[i].early, sample_rate, i == 0 ? 1.0f : 1.4f, 0.85f);
        auto& late = impl_->hall[i].late;
        late.setMuteOnChange(false);
        late.setdryr(0.0f);
        late.setwet(0.0f);
        late.setwidth(1.0f);
        late.setSampleRate(sample_rate);
        late.setRSFactor(i == 0 ? 0.8f : 1.15f);
        late.setPreDelay(i == 0 ? 18.0f : 28.0f);
        late.setrt60(i == 0 ? 2.2f : 3.1f);
        late.setidiffusion1(0.7f);
        late.setapfeedback(0.6f);
        late.setoutputhpf(80.0f);
        late.setoutputlpf(10000.0f);
        late.setxover_low(500.0f);
        late.setrt60_factor_low(1.2f);
        late.setxover_high(4500.0f);
        late.setrt60_factor_high(0.55f);
        late.setspin(3.2f);
        late.setwander(12.0f);
        late.setspinfactor(0.3f);
        late.setlfofactor(0.3f);
        late.mute();

        std::memset(impl_->hall[i].early_l, 0, sizeof(impl_->hall[i].early_l));
        std::memset(impl_->hall[i].early_r, 0, sizeof(impl_->hall[i].early_r));
        std::memset(impl_->hall[i].late_in_l, 0, sizeof(impl_->hall[i].late_in_l));
        std::memset(impl_->hall[i].late_in_r, 0, sizeof(impl_->hall[i].late_in_r));
        std::memset(impl_->hall[i].late_out_l, 0, sizeof(impl_->hall[i].late_out_l));
        std::memset(impl_->hall[i].late_out_r, 0, sizeof(impl_->hall[i].late_out_r));
    }

    // Slots 2, 3: Dragonfly Room
    for (int i = 0; i < 2; ++i) {
        init_early_ref(impl_->room[i].early, sample_rate, i == 0 ? 0.6f : 0.9f, 0.75f);
        auto& late = impl_->room[i].late;
        late.setMuteOnChange(false);
        late.setdryr(0.0f);
        late.setwet(0.0f);
        late.setwidth(0.95f);
        late.setSampleRate(sample_rate);
        late.setRSFactor(i == 0 ? 0.6f : 0.95f);
        late.setPreDelay(i == 0 ? 8.0f : 14.0f);
        late.setrt60(i == 0 ? 0.9f : 1.4f);
        late.setidiffusion1(0.65f);
        late.setodiffusion1(0.65f);
        late.setinputdamp(9000.0f);
        late.setoutputdamp(6500.0f);
        late.mute();

        std::memset(impl_->room[i].early_l, 0, sizeof(impl_->room[i].early_l));
        std::memset(impl_->room[i].early_r, 0, sizeof(impl_->room[i].early_r));
        std::memset(impl_->room[i].late_in_l, 0, sizeof(impl_->room[i].late_in_l));
        std::memset(impl_->room[i].late_in_r, 0, sizeof(impl_->room[i].late_in_r));
        std::memset(impl_->room[i].late_out_l, 0, sizeof(impl_->room[i].late_out_l));
        std::memset(impl_->room[i].late_out_r, 0, sizeof(impl_->room[i].late_out_r));
    }

    // Slots 4, 5: Dragonfly Plate
    for (int i = 0; i < 2; ++i) {
        auto& p = impl_->plate[i];
        p.nrev.setMuteOnChange(false);
        p.nrev.setdryr(0.0f);
        p.nrev.setwetr(1.0f);
        p.nrev.setSampleRate(sample_rate);
        p.nrev.setrt60(i == 0 ? 1.6f : 2.4f);
        p.nrev.mute();

        p.strev.setMuteOnChange(false);
        p.strev.setdryr(0.0f);
        p.strev.setwetr(1.0f);
        p.strev.setSampleRate(sample_rate);
        p.strev.setrt60(i == 0 ? 1.8f : 2.6f);
        p.strev.mute();
    }

    // Slot 3: Signalsmith Stereo Ping-Pong Delay (up to 2.5 s pre-allocated off-RT)
    const int max_delay = static_cast<int>(sample_rate * 2.5) + 64;
    impl_->delay.delay_l.resize(max_delay, 0.0f);
    impl_->delay.delay_r.resize(max_delay, 0.0f);
    impl_->delay.sample_rate = static_cast<float>(sample_rate);
    impl_->delay.max_delay_samples = static_cast<float>(sample_rate * 2.45);
    impl_->delay.delay_samples_l = static_cast<float>(sample_rate * 0.250);
    impl_->delay.delay_samples_r = static_cast<float>(sample_rate * 0.375);
    impl_->delay.prev_delay_samples_l = impl_->delay.delay_samples_l;
    impl_->delay.prev_delay_samples_r = impl_->delay.delay_samples_r;
    impl_->delay.xfade_len = static_cast<uint32_t>(sample_rate * 0.025);
    if (impl_->delay.xfade_len < 64) impl_->delay.xfade_len = 64;
    impl_->delay.xfade_rem = 0;
    impl_->delay.feedback = 0.35f;
    impl_->delay.damp_l = 0.0f;
    impl_->delay.damp_r = 0.0f;
    impl_->delay.damp_coeff = 0.35f;

    // Slot 7: Signalsmith Stereo Chorus (pre-allocated)
    impl_->chorus.sample_rate = static_cast<float>(sample_rate);
    impl_->chorus.base_delay_samples = static_cast<float>(sample_rate * 0.015);
    impl_->chorus.depth_samples = static_cast<float>(sample_rate * 0.003);
    impl_->chorus.phase = 0.0f;
    impl_->chorus.phase_inc = kTwoPi * 0.85f / impl_->chorus.sample_rate;
    const int chorus_cap =
        static_cast<int>(impl_->chorus.base_delay_samples + impl_->chorus.depth_samples) + 32;
    impl_->chorus.delay_l.resize(chorus_cap, 0.0f);
    impl_->chorus.delay_r.resize(chorus_cap, 0.0f);

    return true;
}

void StereoFxRack::process_slot(uint32_t slot_idx,
                                const float* in_l,
                                const float* in_r,
                                float* out_l,
                                float* out_r,
                                uint32_t nframes) noexcept {
    if (!impl_ || nframes == 0 || nframes > kMaxBlock || slot_idx >= kNumSlots) {
        return;
    }

    // Symmetric slot mapping for 50/50 Core 2 (0..3) vs Core 3 (4..7) load balance:
    //   0: Hall 0   | 4: Hall 1
    //   1: Room 0   | 5: Room 1
    //   2: Plate 0  | 6: Plate 1
    //   3: Delay    | 7: Chorus
    if (slot_idx == 0 || slot_idx == 4) {
        auto& h = impl_->hall[slot_idx == 0 ? 0 : 1];
        h.early.processreplace(
            const_cast<float*>(in_l), const_cast<float*>(in_r),
            h.early_l, h.early_r, static_cast<long>(nframes));
        for (uint32_t i = 0; i < nframes; ++i) {
            h.late_in_l[i] = in_l[i] + h.early_l[i] * 0.2f;
            h.late_in_r[i] = in_r[i] + h.early_r[i] * 0.2f;
        }
        h.late.processreplace(
            h.late_in_l, h.late_in_r,
            h.late_out_l, h.late_out_r, static_cast<long>(nframes));
        for (uint32_t i = 0; i < nframes; ++i) {
            out_l[i] = h.early_l[i] * 0.35f + h.late_out_l[i] * 0.65f;
            out_r[i] = h.early_r[i] * 0.35f + h.late_out_r[i] * 0.65f;
        }
        return;
    }

    if (slot_idx == 1 || slot_idx == 5) {
        auto& r = impl_->room[slot_idx == 1 ? 0 : 1];
        r.early.processreplace(
            const_cast<float*>(in_l), const_cast<float*>(in_r),
            r.early_l, r.early_r, static_cast<long>(nframes));
        for (uint32_t i = 0; i < nframes; ++i) {
            r.late_in_l[i] = in_l[i] + r.early_l[i] * 0.2f;
            r.late_in_r[i] = in_r[i] + r.early_r[i] * 0.2f;
        }
        r.late.processreplace(
            r.late_in_l, r.late_in_r,
            r.late_out_l, r.late_out_r, static_cast<long>(nframes));
        for (uint32_t i = 0; i < nframes; ++i) {
            out_l[i] = r.early_l[i] * 0.45f + r.late_out_l[i] * 0.55f;
            out_r[i] = r.early_r[i] * 0.45f + r.late_out_r[i] * 0.55f;
        }
        return;
    }

    if (slot_idx == 2 || slot_idx == 6) {
        auto& p = impl_->plate[slot_idx == 2 ? 0 : 1];
        if (slot_idx == 2) {
            p.nrev.processreplace(
                const_cast<float*>(in_l), const_cast<float*>(in_r),
                out_l, out_r, static_cast<long>(nframes));
        } else {
            p.strev.processreplace(
                const_cast<float*>(in_l), const_cast<float*>(in_r),
                out_l, out_r, static_cast<long>(nframes));
        }
        return;
    }

    if (slot_idx == 3) {
        auto& d = impl_->delay;
        const float c = d.damp_coeff;
        const float fb = d.feedback;
        if (__builtin_expect(d.xfade_rem == 0, 1)) {
            for (uint32_t i = 0; i < nframes; ++i) {
                const float dl = d.delay_l.read(d.delay_samples_l);
                const float dr = d.delay_r.read(d.delay_samples_r);
                d.damp_l += c * (dl - d.damp_l);
                d.damp_r += c * (dr - d.damp_r);
                d.delay_l.write(in_l[i] + d.damp_r * fb);
                d.delay_r.write(in_r[i] + d.damp_l * fb);
                out_l[i] = dl;
                out_r[i] = dr;
            }
        } else {
            const float inv_len = 1.0f / static_cast<float>(d.xfade_len);
            for (uint32_t i = 0; i < nframes; ++i) {
                float dl = 0.0f;
                float dr = 0.0f;
                if (d.xfade_rem > 0) {
                    const float t = 1.0f - static_cast<float>(d.xfade_rem) * inv_len;
                    const float old_l = d.delay_l.read(d.prev_delay_samples_l);
                    const float old_r = d.delay_r.read(d.prev_delay_samples_r);
                    const float new_l = d.delay_l.read(d.delay_samples_l);
                    const float new_r = d.delay_r.read(d.delay_samples_r);
                    dl = (1.0f - t) * old_l + t * new_l;
                    dr = (1.0f - t) * old_r + t * new_r;
                    --d.xfade_rem;
                    if (d.xfade_rem == 0) {
                        d.prev_delay_samples_l = d.delay_samples_l;
                        d.prev_delay_samples_r = d.delay_samples_r;
                    }
                } else {
                    dl = d.delay_l.read(d.delay_samples_l);
                    dr = d.delay_r.read(d.delay_samples_r);
                }
                d.damp_l += c * (dl - d.damp_l);
                d.damp_r += c * (dr - d.damp_r);
                d.delay_l.write(in_l[i] + d.damp_r * fb);
                d.delay_r.write(in_r[i] + d.damp_l * fb);
                out_l[i] = dl;
                out_r[i] = dr;
            }
        }
        return;
    }

    // Slot 7: Stereo Chorus (quadrature LFO)
    float ph = impl_->chorus.phase;
    const float inc = impl_->chorus.phase_inc;
    const float base = impl_->chorus.base_delay_samples;
    const float depth = impl_->chorus.depth_samples;
    for (uint32_t i = 0; i < nframes; ++i) {
        const float lfo_l = std::sin(ph);
        const float lfo_r = std::cos(ph);
        const float d_l = base + depth * lfo_l;
        const float d_r = base + depth * lfo_r;
        impl_->chorus.delay_l.write(in_l[i]);
        impl_->chorus.delay_r.write(in_r[i]);
        out_l[i] = 0.5f * (in_l[i] + impl_->chorus.delay_l.read(d_l));
        out_r[i] = 0.5f * (in_r[i] + impl_->chorus.delay_r.read(d_r));
        ph += inc;
        if (ph >= kTwoPi) {
            ph -= kTwoPi;
        }
    }
    impl_->chorus.phase = ph;
}

void StereoFxRack::set_delay_params(float delay_ms_l,
                                    float delay_ms_r,
                                    float feedback,
                                    bool immediate) noexcept {
    if (!impl_) return;
    auto& d = impl_->delay;
    if (delay_ms_l < 10.0f) delay_ms_l = 10.0f;
    if (delay_ms_l > 2450.0f) delay_ms_l = 2450.0f;
    if (delay_ms_r < 10.0f) delay_ms_r = 10.0f;
    if (delay_ms_r > 2450.0f) delay_ms_r = 2450.0f;
    if (feedback < 0.0f) feedback = 0.0f;
    if (feedback > 0.95f) feedback = 0.95f;
    d.feedback = feedback;

    float new_l = delay_ms_l * 0.001f * d.sample_rate;
    float new_r = delay_ms_r * 0.001f * d.sample_rate;
    if (new_l > d.max_delay_samples) new_l = d.max_delay_samples;
    if (new_r > d.max_delay_samples) new_r = d.max_delay_samples;

    if (immediate) {
        d.delay_samples_l = new_l;
        d.delay_samples_r = new_r;
        d.prev_delay_samples_l = new_l;
        d.prev_delay_samples_r = new_r;
        d.xfade_rem = 0;
        return;
    }
    if (std::fabs(new_l - d.delay_samples_l) > 1.0f ||
        std::fabs(new_r - d.delay_samples_r) > 1.0f) {
        d.prev_delay_samples_l = d.delay_samples_l;
        d.prev_delay_samples_r = d.delay_samples_r;
        d.delay_samples_l = new_l;
        d.delay_samples_r = new_r;
        d.xfade_rem = d.xfade_len;
    }
}

float StereoFxRack::delay_ms_l() const noexcept {
    if (!impl_ || impl_->delay.sample_rate <= 0.0f) return 0.0f;
    return impl_->delay.delay_samples_l * 1000.0f / impl_->delay.sample_rate;
}

float StereoFxRack::delay_ms_r() const noexcept {
    if (!impl_ || impl_->delay.sample_rate <= 0.0f) return 0.0f;
    return impl_->delay.delay_samples_r * 1000.0f / impl_->delay.sample_rate;
}

float StereoFxRack::delay_feedback() const noexcept {
    return impl_ ? impl_->delay.feedback : 0.0f;
}

} // namespace olms::fx

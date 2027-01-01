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

#include "dsp/channel_strip.hpp"

#include <cmath>
#include <cstring>

#include <lsp-plug.in/dsp-units/units.h>

namespace olms::dsp {

bool ChannelStrip::init(double sample_rate) noexcept {
    const size_t sr = static_cast<size_t>(sample_rate);

    // 1. Gate: realistic live vocal/instrument gate with hysteresis & hold
    gate_.set_sample_rate(sr);
    gate_.set_threshold(
        lsp::dspu::db_to_gain(-42.0f),
        lsp::dspu::db_to_gain(-48.0f)
    );
    gate_.set_zone(lsp::dspu::db_to_gain(-6.0f), lsp::dspu::db_to_gain(-6.0f));
    gate_.set_reduction(lsp::dspu::db_to_gain(-24.0f));
    gate_.set_attack(1.5f);
    gate_.set_hold(25.0f);
    gate_.set_release(120.0f);
    gate_.update_settings();

    // 2. 8-band IIR Equalizer (strictly 0-sample algorithmic latency)
    if (!eq_.init(kEqBands, 0, nullptr)) {
        return false;
    }
    eq_.set_sample_rate(sr);
    eq_.set_mode(lsp::dspu::EQM_IIR);
    eq_.set_smooth(false);

    struct BandSpec {
        uint32_t type;
        uint32_t slope;
        float freq;
        float gain_db;
        float q;
    };
    const BandSpec bands[kEqBands] = {
        {lsp::dspu::FLT_BT_BWC_HIPASS, 2, 80.0f,    0.0f,  0.707f},
        {lsp::dspu::FLT_MT_RLC_LOSHELF, 1, 120.0f,  0.5f,  0.707f},
        {lsp::dspu::FLT_MT_RLC_BELL,   1, 280.0f,  -1.5f,  1.2f},
        {lsp::dspu::FLT_MT_RLC_BELL,   1, 800.0f,   0.0f,  1.0f},
        {lsp::dspu::FLT_MT_RLC_BELL,   1, 2500.0f,  1.2f,  1.1f},
        {lsp::dspu::FLT_MT_RLC_BELL,   1, 5000.0f,  0.8f,  1.0f},
        {lsp::dspu::FLT_MT_RLC_HISHELF, 1, 10000.0f, 1.0f, 0.707f},
        {lsp::dspu::FLT_BT_BWC_LOPASS, 2, 18000.0f, 0.0f,  0.707f},
    };
    for (uint32_t i = 0; i < kEqBands; ++i) {
        lsp::dspu::filter_params_t fp{};
        fp.nType = bands[i].type;
        fp.nSlope = bands[i].slope;
        fp.fFreq = bands[i].freq;
        fp.fFreq2 = bands[i].freq;
        fp.fGain = lsp::dspu::db_to_gain(bands[i].gain_db);
        fp.fQuality = bands[i].q;
        eq_.set_params(i, &fp);
    }

    // 3. Compressor: downward 3:1 with soft knee
    comp_.set_sample_rate(sr);
    comp_.set_mode(lsp::dspu::CM_DOWNWARD);
    comp_.set_threshold(
        lsp::dspu::db_to_gain(-18.0f),
        lsp::dspu::db_to_gain(-24.0f)
    );
    comp_.set_knee(lsp::dspu::db_to_gain(6.0f));
    comp_.set_ratio(3.0f);
    comp_.set_attack(5.0f);
    comp_.set_release(80.0f);
    comp_.set_hold(0.0f);
    comp_.update_settings();

    std::memset(scratch_a_, 0, sizeof(scratch_a_));
    std::memset(scratch_b_, 0, sizeof(scratch_b_));
    std::memset(env_buf_, 0, sizeof(env_buf_));
    return eq_.get_latency() == 0;
}

void ChannelStrip::destroy() noexcept {
    eq_.destroy();
    gate_.destroy();
    comp_.destroy();
}

void ChannelStrip::process(const float* in, float* out, uint32_t nframes) noexcept {
    if (nframes == 0 || nframes > kMaxBlock) {
        return;
    }
    if (muted_) {
        std::memset(out, 0, sizeof(float) * nframes);
        peak_ = 0.0f;
        rms_ = 0.0f;
        return;
    }

    gate_.process(scratch_a_, env_buf_, in, nframes);
    eq_.process(scratch_b_, scratch_a_, nframes);
    comp_.process(out, env_buf_, scratch_b_, nframes);

    float pk = 0.0f;
    float sum_sq = 0.0f;
    const float g = gain_;
    for (uint32_t i = 0; i < nframes; ++i) {
        const float s = out[i] * g;
        out[i] = s;
        const float a = std::fabs(s);
        if (a > pk) {
            pk = a;
        }
        sum_sq += s * s;
    }
    peak_ = pk;
    rms_ = std::sqrt(sum_sq / static_cast<float>(nframes));
}

} // namespace olms::dsp

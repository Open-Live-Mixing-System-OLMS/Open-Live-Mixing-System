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

#ifndef OLMS_ENGINE_PLUGIN_HOST_COMMON_HPP
#define OLMS_ENGINE_PLUGIN_HOST_COMMON_HPP

#include <cmath>
#include <cstdint>

namespace olms::plugins {

enum class PluginFormat : uint8_t {
    None = 0,
    CLAP = 1,
    LV2  = 2,
};

enum class ChannelWidth : uint8_t {
    Mono   = 1,
    Stereo = 2,
};

struct ParamChange {
    uint32_t param_id{0};
    float value{0.0f};
};

struct PluginParamInfo {
    uint32_t id{0};
    char name[64]{};
    float min_val{0.0f};
    float max_val{1.0f};
    float def_val{0.0f};
    bool is_output{false};
};

// RT-safe NaN/Inf scrubber. Replaces non-finite samples with 0.0f and returns count.
inline uint32_t sanitize_audio(float* buf, uint32_t nframes) noexcept {
    uint32_t bad = 0;
    for (uint32_t i = 0; i < nframes; ++i) {
        if (__builtin_expect(!std::isfinite(buf[i]), 0)) {
            buf[i] = 0.0f;
            ++bad;
        }
    }
    return bad;
}

} // namespace olms::plugins

#endif // OLMS_ENGINE_PLUGIN_HOST_COMMON_HPP

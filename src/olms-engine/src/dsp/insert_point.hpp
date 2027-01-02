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

#ifndef OLMS_ENGINE_INSERT_POINT_HPP
#define OLMS_ENGINE_INSERT_POINT_HPP

#include <cstddef>
#include <cstdint>

#include "rt/rt_utils.hpp"

namespace olms::dsp {

// Canonical 25-point coded insert registry (architecture/contracts/insert-points.md).
// Wire IDs are permanent and MUST never be renumbered or reused.
enum class InsertPointId : uint16_t {
    CH_01   = 0x0101,
    CH_02   = 0x0102,
    CH_03   = 0x0103,
    CH_04   = 0x0104,
    CH_05   = 0x0105,
    CH_06   = 0x0106,
    SUM_01  = 0x0201,
    SUM_02  = 0x0202,
    AUX_01  = 0x0301,
    AUX_02  = 0x0302,
    GRP_01  = 0x0401,
    GRP_02  = 0x0402,
    FX_01   = 0x0501,
    FX_02   = 0x0502,
    MTX_01  = 0x0601,
    MTX_02  = 0x0602,
    MAIN_01 = 0x0701,
    MAIN_02 = 0x0702,
    MST_01  = 0x0801,
    MST_02  = 0x0802,
    MED_01  = 0x0901,
    MED_02  = 0x0902,
    TB_01   = 0x0A01,
    MON_01    = 0x0B01,
    MON_02    = 0x0B02,

    // Dormant ADR-014 FOH/MON Split & Dual-Desk insert points (additive, strictly 0-latency).
    // Kept outside canonical kNumInsertPointCodes (25).
    MON_CH_01 = 0x0C01,
    MON_CH_02 = 0x0C02,
    MON_CH_03 = 0x0C03,
    MON_CH_04 = 0x0C04,
    MON_CH_05 = 0x0C05,
    MON_CH_06 = 0x0C06,
    TB_B_01   = 0x0D01,
    MON_B_01  = 0x0E01,
    MON_B_02  = 0x0E02,
};

static constexpr size_t kNumInsertPointCodes = 25;

inline constexpr const char* insert_point_code(InsertPointId id) noexcept {
    switch (id) {
        case InsertPointId::CH_01:   return "INS-CH-01";
        case InsertPointId::CH_02:   return "INS-CH-02";
        case InsertPointId::CH_03:   return "INS-CH-03";
        case InsertPointId::CH_04:   return "INS-CH-04";
        case InsertPointId::CH_05:   return "INS-CH-05";
        case InsertPointId::CH_06:   return "INS-CH-06";
        case InsertPointId::SUM_01:  return "INS-SUM-01";
        case InsertPointId::SUM_02:  return "INS-SUM-02";
        case InsertPointId::AUX_01:  return "INS-AUX-01";
        case InsertPointId::AUX_02:  return "INS-AUX-02";
        case InsertPointId::GRP_01:  return "INS-GRP-01";
        case InsertPointId::GRP_02:  return "INS-GRP-02";
        case InsertPointId::FX_01:   return "INS-FX-01";
        case InsertPointId::FX_02:   return "INS-FX-02";
        case InsertPointId::MTX_01:  return "INS-MTX-01";
        case InsertPointId::MTX_02:  return "INS-MTX-02";
        case InsertPointId::MAIN_01: return "INS-MAIN-01";
        case InsertPointId::MAIN_02: return "INS-MAIN-02";
        case InsertPointId::MST_01:  return "INS-MST-01";
        case InsertPointId::MST_02:  return "INS-MST-02";
        case InsertPointId::MED_01:  return "INS-MED-01";
        case InsertPointId::MED_02:  return "INS-MED-02";
        case InsertPointId::TB_01:   return "INS-TB-01";
        case InsertPointId::MON_01:    return "INS-MON-01";
        case InsertPointId::MON_02:    return "INS-MON-02";
        case InsertPointId::MON_CH_01: return "INS-MON-CH-01";
        case InsertPointId::MON_CH_02: return "INS-MON-CH-02";
        case InsertPointId::MON_CH_03: return "INS-MON-CH-03";
        case InsertPointId::MON_CH_04: return "INS-MON-CH-04";
        case InsertPointId::MON_CH_05: return "INS-MON-CH-05";
        case InsertPointId::MON_CH_06: return "INS-MON-CH-06";
        case InsertPointId::TB_B_01:   return "INS-TB-B-01";
        case InsertPointId::MON_B_01:  return "INS-MON-B-01";
        case InsertPointId::MON_B_02:  return "INS-MON-B-02";
    }
    return "INS-UNKNOWN";
}

// Per insert-points.md §3: non-zero latency (+1 block, CONFIG MODE only) is permitted
// solely on FX slots, parallel/mix buses, Master pre-limiter, and Media pre-fader.
inline constexpr bool insert_point_allows_nonzero_latency(InsertPointId id) noexcept {
    switch (id) {
        case InsertPointId::GRP_01:
        case InsertPointId::GRP_02:
        case InsertPointId::FX_01:
        case InsertPointId::FX_02:
        case InsertPointId::MTX_01:
        case InsertPointId::MTX_02:
        case InsertPointId::MAIN_01:
        case InsertPointId::MAIN_02:
        case InsertPointId::MST_01:
        case InsertPointId::MED_01:
            return true;
        case InsertPointId::CH_01:
        case InsertPointId::CH_02:
        case InsertPointId::CH_03:
        case InsertPointId::CH_04:
        case InsertPointId::CH_05:
        case InsertPointId::CH_06:
        case InsertPointId::SUM_01:
        case InsertPointId::SUM_02:
        case InsertPointId::AUX_01:
        case InsertPointId::AUX_02:
        case InsertPointId::MST_02:
        case InsertPointId::MED_02:
        case InsertPointId::TB_01:
        case InsertPointId::MON_01:
        case InsertPointId::MON_02:
        case InsertPointId::MON_CH_01:
        case InsertPointId::MON_CH_02:
        case InsertPointId::MON_CH_03:
        case InsertPointId::MON_CH_04:
        case InsertPointId::MON_CH_05:
        case InsertPointId::MON_CH_06:
        case InsertPointId::TB_B_01:
        case InsertPointId::MON_B_01:
        case InsertPointId::MON_B_02:
            return false;
    }
    return false;
}

inline constexpr bool insert_point_is_foh_channel(InsertPointId id) noexcept {
    const uint16_t v = static_cast<uint16_t>(id);
    return v >= static_cast<uint16_t>(InsertPointId::CH_01) &&
           v <= static_cast<uint16_t>(InsertPointId::CH_06);
}

inline constexpr bool insert_point_is_mon_channel(InsertPointId id) noexcept {
    const uint16_t v = static_cast<uint16_t>(id);
    return v >= static_cast<uint16_t>(InsertPointId::MON_CH_01) &&
           v <= static_cast<uint16_t>(InsertPointId::MON_CH_06);
}

using MonoInsertFn   = void (*)(void* ctx, float* buf, uint32_t nframes) noexcept;
using StereoInsertFn = void (*)(void* ctx, float* buf_l, float* buf_r, uint32_t nframes) noexcept;
using SumEncFn       = void (*)(void* ctx, const float* in, float* out, uint32_t nframes) noexcept;
using SumDecFn       = void (*)(void* ctx, double* bus_acc, uint32_t nframes) noexcept;

struct MonoInsertSlot {
    MonoInsertFn fn{nullptr};
    void* ctx{nullptr};
    uint32_t latency_samples{0};
    bool enabled{false};

    void clear() noexcept {
        fn = nullptr;
        ctx = nullptr;
        latency_samples = 0;
        enabled = false;
    }

    inline bool is_active() const noexcept {
        return __builtin_expect(fn != nullptr && enabled, 0);
    }

    inline void invoke(float* buf, uint32_t nframes) const noexcept {
        if (__builtin_expect(fn != nullptr && enabled, 0)) {
            fn(ctx, buf, nframes);
            rt::enable_ftz_daz();
        }
    }
};

struct StereoInsertSlot {
    StereoInsertFn fn{nullptr};
    void* ctx{nullptr};
    uint32_t latency_samples{0};
    bool enabled{false};

    void clear() noexcept {
        fn = nullptr;
        ctx = nullptr;
        latency_samples = 0;
        enabled = false;
    }

    inline bool is_active() const noexcept {
        return __builtin_expect(fn != nullptr && enabled, 0);
    }

    inline void invoke(float* buf_l, float* buf_r, uint32_t nframes) const noexcept {
        if (__builtin_expect(fn != nullptr && enabled, 0)) {
            fn(ctx, buf_l, buf_r, nframes);
            rt::enable_ftz_daz();
        }
    }
};

struct SumEncSlot {
    SumEncFn fn{nullptr};
    void* ctx{nullptr};
    uint32_t latency_samples{0};
    bool enabled{false};

    void clear() noexcept {
        fn = nullptr;
        ctx = nullptr;
        latency_samples = 0;
        enabled = false;
    }

    inline bool is_active() const noexcept {
        return __builtin_expect(fn != nullptr && enabled, 0);
    }

    // Returns `in` untouched when empty (0 overhead), or `scratch` after encoding.
    inline const float* invoke(const float* in, float* scratch, uint32_t nframes) const noexcept {
        if (__builtin_expect(fn != nullptr && enabled, 0)) {
            fn(ctx, in, scratch, nframes);
            rt::enable_ftz_daz();
            return scratch;
        }
        return in;
    }
};

struct SumDecSlot {
    SumDecFn fn{nullptr};
    void* ctx{nullptr};
    uint32_t latency_samples{0};
    bool enabled{false};

    void clear() noexcept {
        fn = nullptr;
        ctx = nullptr;
        latency_samples = 0;
        enabled = false;
    }

    inline bool is_active() const noexcept {
        return __builtin_expect(fn != nullptr && enabled, 0);
    }

    inline void invoke(double* bus_acc, uint32_t nframes) const noexcept {
        if (__builtin_expect(fn != nullptr && enabled, 0)) {
            fn(ctx, bus_acc, nframes);
            rt::enable_ftz_daz();
        }
    }
};

} // namespace olms::dsp

#endif // OLMS_ENGINE_INSERT_POINT_HPP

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

#pragma once

// Pre-allocated, zero-heap, lock-free per-slot I/O DSP for slave hosts
// (ADR-016 / P3-01 Step 5G): smoothed in/out trim (+/-24 dB), polarity flip,
// and pre-allocated Linked-Group PDC delay alignment.

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace olms::dsp {

constexpr float kSlotTrimMinDb = -24.0f;
constexpr float kSlotTrimMaxDb = 24.0f;
constexpr uint32_t kMaxPdcSamples = 2048;

inline float clamp_trim_db(float db) noexcept {
    if (!std::isfinite(db)) return 0.0f;
    if (db < kSlotTrimMinDb) return kSlotTrimMinDb;
    if (db > kSlotTrimMaxDb) return kSlotTrimMaxDb;
    return db;
}

inline float db_to_linear_gain(float db) noexcept {
    return std::pow(10.0f, clamp_trim_db(db) * 0.05f);
}

inline void compute_linked_group_pdc(const uint32_t* slot_latencies,
                                     const uint8_t* group_ids,
                                     uint32_t count,
                                     uint32_t* out_delays) noexcept {
    if (!slot_latencies || !group_ids || !out_delays) return;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t gid = group_ids[i];
        if (gid == 0) {
            out_delays[i] = 0;
            continue;
        }
        uint32_t max_lat = slot_latencies[i];
        for (uint32_t j = 0; j < count; ++j) {
            if (group_ids[j] == gid && slot_latencies[j] > max_lat) {
                max_lat = slot_latencies[j];
            }
        }
        const uint32_t diff = max_lat - slot_latencies[i];
        out_delays[i] = (diff > kMaxPdcSamples) ? kMaxPdcSamples : diff;
    }
}

class SlotIoDsp {
public:
    SlotIoDsp() noexcept {
        std::memset(pdc_l_, 0, sizeof(pdc_l_));
        std::memset(pdc_r_, 0, sizeof(pdc_r_));
    }

    void prepare(uint32_t sample_rate) noexcept {
        const uint32_t sr = (sample_rate >= 8000) ? sample_rate : 48000;
        // 5 ms linear ramp to eliminate zipper noise / clicks on live trim & polarity edits.
        ramp_samples_ = (sr * 5U) / 1000U;
        if (ramp_samples_ < 16U) ramp_samples_ = 16U;
        const float in_g = db_to_linear_gain(in_trim_db_.load(std::memory_order_relaxed));
        const float out_g = target_out_linear();
        cur_in_gain_ = in_g;
        cur_out_gain_ = out_g;
        write_pos_ = 0;
        std::memset(pdc_l_, 0, sizeof(pdc_l_));
        std::memset(pdc_r_, 0, sizeof(pdc_r_));
    }

    void set_in_trim_db(float db) noexcept {
        in_trim_db_.store(clamp_trim_db(db), std::memory_order_relaxed);
    }

    void set_out_trim_db(float db) noexcept {
        out_trim_db_.store(clamp_trim_db(db), std::memory_order_relaxed);
    }

    void set_polarity_invert(bool invert) noexcept {
        polarity_invert_.store(invert, std::memory_order_relaxed);
    }

    void set_pdc_delay_samples(uint32_t samples) noexcept {
        if (samples > kMaxPdcSamples) samples = kMaxPdcSamples;
        pdc_delay_samples_.store(samples, std::memory_order_relaxed);
    }

    float in_trim_db() const noexcept { return in_trim_db_.load(std::memory_order_relaxed); }
    float out_trim_db() const noexcept { return out_trim_db_.load(std::memory_order_relaxed); }
    bool polarity_invert() const noexcept { return polarity_invert_.load(std::memory_order_relaxed); }
    uint32_t pdc_delay_samples() const noexcept { return pdc_delay_samples_.load(std::memory_order_relaxed); }

    void process_input(float* l, float* r, uint32_t nframes) noexcept {
        if (!l || !r || nframes == 0) return;
        const float target = db_to_linear_gain(in_trim_db_.load(std::memory_order_relaxed));
        const float step = (std::fabs(target - cur_in_gain_) > 1e-6f)
                               ? (target - cur_in_gain_) / static_cast<float>(ramp_samples_)
                               : 0.0f;
        if (step == 0.0f && std::fabs(target - 1.0f) <= 1e-6f) {
            cur_in_gain_ = 1.0f;
            return;
        }
        float g = cur_in_gain_;
        for (uint32_t i = 0; i < nframes; ++i) {
            if (step != 0.0f) {
                g += step;
                if ((step > 0.0f && g >= target) || (step < 0.0f && g <= target)) {
                    g = target;
                }
            }
            l[i] *= g;
            r[i] *= g;
        }
        cur_in_gain_ = g;
    }

    void process_output_and_pdc(float* l, float* r, uint32_t nframes) noexcept {
        if (!l || !r || nframes == 0) return;
        const float target = target_out_linear();
        const float step = (std::fabs(target - cur_out_gain_) > 1e-6f)
                               ? (target - cur_out_gain_) / static_cast<float>(ramp_samples_)
                               : 0.0f;
        const bool need_gain = (step != 0.0f || std::fabs(target - 1.0f) > 1e-6f);
        float g = cur_out_gain_;
        if (need_gain) {
            for (uint32_t i = 0; i < nframes; ++i) {
                if (step != 0.0f) {
                    g += step;
                    if ((step > 0.0f && g >= target) || (step < 0.0f && g <= target)) {
                        g = target;
                    }
                }
                l[i] *= g;
                r[i] *= g;
            }
            cur_out_gain_ = g;
        } else {
            cur_out_gain_ = 1.0f;
        }

        const uint32_t delay = pdc_delay_samples_.load(std::memory_order_relaxed);
        constexpr uint32_t kMask = kRingSize - 1U;
        if (delay == 0) {
            // Keep ring warm so enabling delay later avoids stale buffer transients.
            for (uint32_t i = 0; i < nframes; ++i) {
                pdc_l_[write_pos_] = l[i];
                pdc_r_[write_pos_] = r[i];
                write_pos_ = (write_pos_ + 1U) & kMask;
            }
            return;
        }
        for (uint32_t i = 0; i < nframes; ++i) {
            const float in_l = l[i];
            const float in_r = r[i];
            pdc_l_[write_pos_] = in_l;
            pdc_r_[write_pos_] = in_r;
            const uint32_t rd = (write_pos_ - delay) & kMask;
            l[i] = pdc_l_[rd];
            r[i] = pdc_r_[rd];
            write_pos_ = (write_pos_ + 1U) & kMask;
        }
    }

private:
    float target_out_linear() const noexcept {
        const float mag = db_to_linear_gain(out_trim_db_.load(std::memory_order_relaxed));
        return polarity_invert_.load(std::memory_order_relaxed) ? -mag : mag;
    }

    static constexpr uint32_t kRingSize = 4096U; // power of two >= kMaxPdcSamples + 1
    std::atomic<float> in_trim_db_{0.0f};
    std::atomic<float> out_trim_db_{0.0f};
    std::atomic<bool> polarity_invert_{false};
    std::atomic<uint32_t> pdc_delay_samples_{0U};

    uint32_t ramp_samples_{240U};
    float cur_in_gain_{1.0f};
    float cur_out_gain_{1.0f};
    uint32_t write_pos_{0U};
    float pdc_l_[kRingSize]{};
    float pdc_r_[kRingSize]{};
};

} // namespace olms::dsp

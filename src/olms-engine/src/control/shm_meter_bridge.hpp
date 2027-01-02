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

#ifndef OLMS_ENGINE_SHM_METER_BRIDGE_HPP
#define OLMS_ENGINE_SHM_METER_BRIDGE_HPP

#include <cstdint>
#include <string>

#include "control/control_protocol.hpp"

namespace olms::graph {
struct MeterSnapshot;
}

namespace olms::control {

// POSIX SHM SeqLock metering publisher (RT writer, zero syscalls, < 1 us).
class ShmMeterBridge {
public:
    ShmMeterBridge() noexcept = default;
    ~ShmMeterBridge();

    ShmMeterBridge(const ShmMeterBridge&) = delete;
    ShmMeterBridge& operator=(const ShmMeterBridge&) = delete;

    bool open_writer(const std::string& shm_name, uint32_t sample_rate) noexcept;
    void close() noexcept;
    bool is_open() const noexcept { return block_ != nullptr; }
    const std::string& shm_name() const noexcept { return shm_name_; }

    // RT-safe single-writer SeqLock publish (pure atomics + memcpy, zero syscalls).
    void publish_rt(const graph::MeterSnapshot& snap,
                    uint32_t active_tier_ch,
                    uint32_t engine_mode,
                    uint32_t sandbox_fault_mask,
                    uint64_t xrun_count,
                    float cpu_load_pct,
                    float cb_max_us_window = 0.0f,
                    uint64_t cb_spike_count = 0,
                    uint64_t sandbox_fault_count = 0,
                    uint64_t sandbox_restart_count = 0) noexcept;

private:
    int fd_{-1};
    ShmMeterBlock* block_{nullptr};
    std::string shm_name_{};
    uint32_t sample_rate_{48000};
};

// Read-only client helper for Phase B Rust Hub / diagnostic tools / CI tests.
class ShmMeterReader {
public:
    ShmMeterReader() noexcept = default;
    ~ShmMeterReader();

    ShmMeterReader(const ShmMeterReader&) = delete;
    ShmMeterReader& operator=(const ShmMeterReader&) = delete;

    bool open_reader(const std::string& shm_name) noexcept;
    void close() noexcept;
    bool is_open() const noexcept { return block_ != nullptr; }

    // Non-blocking tear-free SeqLock read. Returns false if writer active or torn.
    bool try_read(ShmMeterPayload& out) const noexcept;

private:
    int fd_{-1};
    const ShmMeterBlock* block_{nullptr};
};

} // namespace olms::control

#endif // OLMS_ENGINE_SHM_METER_BRIDGE_HPP

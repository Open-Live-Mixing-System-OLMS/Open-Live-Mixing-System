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

#ifndef OLMS_ENGINE_INSERT_MANAGER_HPP
#define OLMS_ENGINE_INSERT_MANAGER_HPP

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "control/console_state.hpp"
#include "dsp/insert_point.hpp"
#include "plugins/clap_host.hpp"
#include "plugins/lv2_host.hpp"
#include "plugins/plugin_host_common.hpp"
#include "sandbox/sandbox_host.hpp"

namespace olms::graph {
class MixerEngine;
}

namespace olms::control {

struct InsertAttachRequest {
    dsp::InsertPointId id{dsp::InsertPointId::CH_05};
    uint32_t index{0};
    plugins::PluginFormat format{plugins::PluginFormat::CLAP};
    bool sandboxed{false};
    sandbox::SandboxMode sandbox_mode{sandbox::SandboxMode::ZeroBlockSync};
    uint32_t plugin_index{0};
    std::string path_or_uri{};
};

// Core 0 owner of dynamically attached in-process CLAP/LV2 and sandboxed plugins.
class InsertManager {
public:
    InsertManager(graph::MixerEngine& engine,
                  double sample_rate,
                  uint32_t max_block) noexcept;
    ~InsertManager();

    InsertManager(const InsertManager&) = delete;
    InsertManager& operator=(const InsertManager&) = delete;

    void set_sandbox_bin(const std::string& bin) noexcept { sandbox_bin_ = bin; }
    const std::string& sandbox_bin() const noexcept { return sandbox_bin_; }

    static bool parse_insert_code(const std::string& code, dsp::InsertPointId& out_id) noexcept;
    static bool is_mono_insert(dsp::InsertPointId id) noexcept;

    ErrorCode attach(const InsertAttachRequest& req) noexcept;
    ErrorCode detach(dsp::InsertPointId id, uint32_t index) noexcept;
    void detach_all() noexcept;

    bool set_plugin_param(dsp::InsertPointId id,
                          uint32_t index,
                          uint32_t param_id,
                          float value) noexcept;

    uint32_t attached_count() const noexcept;
    uint32_t fault_mask() const noexcept;
    uint64_t total_sandbox_faults() const noexcept;
    uint64_t total_sandbox_restarts() const noexcept;

private:
    struct Entry {
        dsp::InsertPointId id{};
        uint32_t index{0};
        bool mono{true};
        bool sandboxed{false};
        plugins::PluginFormat format{plugins::PluginFormat::None};
        std::unique_ptr<plugins::ClapHost> clap{};
        std::unique_ptr<plugins::Lv2Host> lv2{};
        std::unique_ptr<sandbox::SandboxHost> sandbox{};
    };

    graph::MixerEngine& engine_;
    double sample_rate_{48000.0};
    uint32_t max_block_{64};
    std::string sandbox_bin_{};
    mutable std::mutex mu_{};
    std::vector<std::unique_ptr<Entry>> entries_{};
};

} // namespace olms::control

#endif // OLMS_ENGINE_INSERT_MANAGER_HPP

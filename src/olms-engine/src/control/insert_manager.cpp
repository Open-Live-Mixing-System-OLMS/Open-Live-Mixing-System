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

#include "control/insert_manager.hpp"

#include <cstdio>
#include <unistd.h>

#include "graph/mixer_engine.hpp"

namespace olms::control {

InsertManager::InsertManager(graph::MixerEngine& engine,
                             double sample_rate,
                             uint32_t max_block) noexcept
    : engine_(engine), sample_rate_(sample_rate), max_block_(max_block) {}

InsertManager::~InsertManager() {
    detach_all();
}

bool InsertManager::parse_insert_code(const std::string& code, dsp::InsertPointId& out_id) noexcept {
    static constexpr struct {
        const char* name;
        dsp::InsertPointId id;
    } kTable[] = {
        {"INS-CH-01",   dsp::InsertPointId::CH_01},
        {"INS-CH-02",   dsp::InsertPointId::CH_02},
        {"INS-CH-03",   dsp::InsertPointId::CH_03},
        {"INS-CH-04",   dsp::InsertPointId::CH_04},
        {"INS-CH-05",   dsp::InsertPointId::CH_05},
        {"INS-CH-06",   dsp::InsertPointId::CH_06},
        {"INS-SUM-01",  dsp::InsertPointId::SUM_01},
        {"INS-SUM-02",  dsp::InsertPointId::SUM_02},
        {"INS-AUX-01",  dsp::InsertPointId::AUX_01},
        {"INS-AUX-02",  dsp::InsertPointId::AUX_02},
        {"INS-GRP-01",  dsp::InsertPointId::GRP_01},
        {"INS-GRP-02",  dsp::InsertPointId::GRP_02},
        {"INS-FX-01",   dsp::InsertPointId::FX_01},
        {"INS-FX-02",   dsp::InsertPointId::FX_02},
        {"INS-MTX-01",  dsp::InsertPointId::MTX_01},
        {"INS-MTX-02",  dsp::InsertPointId::MTX_02},
        {"INS-MAIN-01", dsp::InsertPointId::MAIN_01},
        {"INS-MAIN-02", dsp::InsertPointId::MAIN_02},
        {"INS-MST-01",  dsp::InsertPointId::MST_01},
        {"INS-MST-02",  dsp::InsertPointId::MST_02},
        {"INS-MED-01",  dsp::InsertPointId::MED_01},
        {"INS-MED-02",  dsp::InsertPointId::MED_02},
        {"INS-TB-01",   dsp::InsertPointId::TB_01},
        {"INS-MON-01",    dsp::InsertPointId::MON_01},
        {"INS-MON-02",    dsp::InsertPointId::MON_02},
        {"INS-MON-CH-01", dsp::InsertPointId::MON_CH_01},
        {"INS-MON-CH-02", dsp::InsertPointId::MON_CH_02},
        {"INS-MON-CH-03", dsp::InsertPointId::MON_CH_03},
        {"INS-MON-CH-04", dsp::InsertPointId::MON_CH_04},
        {"INS-MON-CH-05", dsp::InsertPointId::MON_CH_05},
        {"INS-MON-CH-06", dsp::InsertPointId::MON_CH_06},
        {"INS-TB-B-01",   dsp::InsertPointId::TB_B_01},
        {"INS-MON-B-01",  dsp::InsertPointId::MON_B_01},
        {"INS-MON-B-02",  dsp::InsertPointId::MON_B_02},
    };
    for (const auto& kv : kTable) {
        if (code == kv.name) {
            out_id = kv.id;
            return true;
        }
    }
    return false;
}

bool InsertManager::is_mono_insert(dsp::InsertPointId id) noexcept {
    switch (id) {
        case dsp::InsertPointId::CH_01:
        case dsp::InsertPointId::CH_02:
        case dsp::InsertPointId::CH_03:
        case dsp::InsertPointId::CH_04:
        case dsp::InsertPointId::CH_05:
        case dsp::InsertPointId::CH_06:
        case dsp::InsertPointId::AUX_01:
        case dsp::InsertPointId::AUX_02:
        case dsp::InsertPointId::TB_01:
        case dsp::InsertPointId::MON_CH_01:
        case dsp::InsertPointId::MON_CH_02:
        case dsp::InsertPointId::MON_CH_03:
        case dsp::InsertPointId::MON_CH_04:
        case dsp::InsertPointId::MON_CH_05:
        case dsp::InsertPointId::MON_CH_06:
        case dsp::InsertPointId::TB_B_01:
            return true;
        default:
            return false;
    }
}

ErrorCode InsertManager::attach(const InsertAttachRequest& req) noexcept {
    // Structural plugin attachment is forbidden in SHOW MODE.
    if (engine_.mode() == EngineMode::SHOW) {
        return ErrorCode::LockedInShowMode;
    }
    if (req.id == dsp::InsertPointId::SUM_01 || req.id == dsp::InsertPointId::SUM_02) {
        return ErrorCode::InvalidArgument;
    }
    if (req.path_or_uri.empty()) {
        return ErrorCode::InvalidArgument;
    }

    const bool mono = is_mono_insert(req.id);
    const auto width = mono ? plugins::ChannelWidth::Mono : plugins::ChannelWidth::Stereo;

    // Detach any existing occupant at (id, index) first.
    detach(req.id, req.index);

    auto entry = std::make_unique<Entry>();
    entry->id = req.id;
    entry->index = req.index;
    entry->mono = mono;
    entry->sandboxed = req.sandboxed;
    entry->format = req.format;

    uint32_t lat = 0;
    dsp::MonoInsertFn mono_fn = nullptr;
    dsp::StereoInsertFn stereo_fn = nullptr;
    void* ctx = nullptr;

    if (req.sandboxed) {
        if (sandbox_bin_.empty()) {
            return ErrorCode::InvalidArgument;
        }
        sandbox::SandboxConfig scfg{};
        scfg.sandbox_bin = sandbox_bin_;
        scfg.format = req.format;
        scfg.path_or_uri = req.path_or_uri;
        scfg.plugin_index = req.plugin_index;
        scfg.width = width;
        scfg.mode = req.sandbox_mode;
        scfg.sample_rate = sample_rate_;
        scfg.max_block = max_block_;
        scfg.timeout_us = sandbox::kSandboxDefaultTimeoutUs;
        scfg.worker_rt_core = 0;
        scfg.worker_rt_prio = 0;

        entry->sandbox = std::make_unique<sandbox::SandboxHost>();
        if (!entry->sandbox->start(scfg)) {
            return ErrorCode::IoError;
        }
        lat = entry->sandbox->latency_samples();
        ctx = entry->sandbox.get();
        mono_fn = &sandbox::SandboxHost::rt_mono_thunk;
        stereo_fn = &sandbox::SandboxHost::rt_stereo_thunk;
    } else if (req.format == plugins::PluginFormat::CLAP) {
        entry->clap = std::make_unique<plugins::ClapHost>();
        if (!entry->clap->load(req.path_or_uri, req.plugin_index, sample_rate_, max_block_, width)) {
            return ErrorCode::IoError;
        }
        lat = entry->clap->latency_samples();
        ctx = entry->clap.get();
        mono_fn = &plugins::ClapHost::rt_mono_thunk;
        stereo_fn = &plugins::ClapHost::rt_stereo_thunk;
    } else if (req.format == plugins::PluginFormat::LV2) {
        entry->lv2 = std::make_unique<plugins::Lv2Host>();
        if (!entry->lv2->load(req.path_or_uri, sample_rate_, max_block_, width)) {
            return ErrorCode::IoError;
        }
        lat = entry->lv2->latency_samples();
        ctx = entry->lv2.get();
        mono_fn = &plugins::Lv2Host::rt_mono_thunk;
        stereo_fn = &plugins::Lv2Host::rt_stereo_thunk;
    } else {
        return ErrorCode::InvalidArgument;
    }

    ErrorCode rc = mono
                       ? engine_.attach_mono_insert(req.id, req.index, mono_fn, ctx, lat)
                       : engine_.attach_stereo_insert(req.id, req.index, stereo_fn, ctx, lat);
    if (rc != ErrorCode::Ok) {
        if (entry->sandbox) entry->sandbox->stop();
        if (entry->clap) entry->clap->unload();
        if (entry->lv2) entry->lv2->unload();
        return rc;
    }

    std::lock_guard<std::mutex> lock(mu_);
    entries_.push_back(std::move(entry));
    return ErrorCode::Ok;
}

ErrorCode InsertManager::detach(dsp::InsertPointId id, uint32_t index) noexcept {
    std::unique_ptr<Entry> removed;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if ((*it)->id == id && (*it)->index == index) {
                removed = std::move(*it);
                entries_.erase(it);
                break;
            }
        }
    }
    if (!removed) {
        return engine_.detach_insert(id, index);
    }

    const ErrorCode rc = engine_.detach_insert(id, index);
    // Allow any in-flight RT block to finish before tearing down plugin memory.
    usleep(3000);
    if (removed->sandbox) removed->sandbox->stop();
    if (removed->clap) removed->clap->unload();
    if (removed->lv2) removed->lv2->unload();
    return rc;
}

void InsertManager::detach_all() noexcept {
    std::vector<std::unique_ptr<Entry>> all;
    {
        std::lock_guard<std::mutex> lock(mu_);
        all.swap(entries_);
    }
    for (auto& e : all) {
        engine_.detach_insert(e->id, e->index);
    }
    if (!all.empty()) {
        usleep(3000);
    }
    for (auto& e : all) {
        if (e->sandbox) e->sandbox->stop();
        if (e->clap) e->clap->unload();
        if (e->lv2) e->lv2->unload();
    }
}

bool InsertManager::set_plugin_param(dsp::InsertPointId id,
                                     uint32_t index,
                                     uint32_t param_id,
                                     float value) noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& e : entries_) {
        if (e->id == id && e->index == index) {
            if (e->sandbox) return e->sandbox->set_param(param_id, value);
            if (e->clap) return e->clap->set_param(param_id, value);
            if (e->lv2) return e->lv2->set_param(param_id, value);
        }
    }
    return false;
}

uint32_t InsertManager::attached_count() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return static_cast<uint32_t>(entries_.size());
}

uint32_t InsertManager::fault_mask() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    uint32_t mask = 0;
    for (size_t i = 0; i < entries_.size() && i < 32; ++i) {
        if (entries_[i]->sandbox && !entries_[i]->sandbox->is_healthy()) {
            mask |= (1u << i);
        }
    }
    return mask;
}

uint64_t InsertManager::total_sandbox_faults() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    uint64_t total = 0;
    for (const auto& e : entries_) {
        if (e->sandbox) total += e->sandbox->fault_count();
    }
    return total;
}

uint64_t InsertManager::total_sandbox_restarts() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    uint64_t total = 0;
    for (const auto& e : entries_) {
        if (e->sandbox) total += e->sandbox->restart_count();
    }
    return total;
}

} // namespace olms::control

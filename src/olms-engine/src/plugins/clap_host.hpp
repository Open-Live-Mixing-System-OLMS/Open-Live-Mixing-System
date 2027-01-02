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

#ifndef OLMS_ENGINE_CLAP_HOST_HPP
#define OLMS_ENGINE_CLAP_HOST_HPP

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include <clap/clap.h>
#include <readerwriterqueue.h>

#include "plugins/plugin_host_common.hpp"

namespace olms::plugins {

// Headless clean-room CLAP C ABI host (zero clap-helpers, zero exceptions/RTTI).
// All loading/activation/state calls run strictly off-RT on Core 0.
// RT process_mono/process_stereo methods are zero-allocation and FTZ/DAZ-safe.
class ClapHost {
public:
    static constexpr uint32_t kMaxBlock = 256;
    static constexpr uint32_t kMaxEventsPerBlock = 64;

    ClapHost() noexcept;
    ~ClapHost();

    ClapHost(const ClapHost&) = delete;
    ClapHost& operator=(const ClapHost&) = delete;

    bool load(const std::string& path,
              uint32_t plugin_index,
              double sample_rate,
              uint32_t max_block,
              ChannelWidth width) noexcept;
    void unload() noexcept;

    bool is_loaded() const noexcept { return loaded_; }
    uint32_t latency_samples() const noexcept { return latency_samples_; }
    ChannelWidth width() const noexcept { return width_; }
    const std::string& plugin_id() const noexcept { return plugin_id_; }
    const std::string& plugin_name() const noexcept { return plugin_name_; }
    const std::vector<PluginParamInfo>& params() const noexcept { return params_; }

    // Off-RT parameter enqueue (lock-free SPSC -> RT process block).
    bool set_param(uint32_t param_id, float value) noexcept;

    // Off-RT state serialization (CLAP_EXT_STATE).
    bool save_state(std::vector<uint8_t>& out) noexcept;
    bool load_state(const uint8_t* data, size_t size) noexcept;

    // RT-safe processing (pre-allocated non-aliasing scratch + NaN scrub + FTZ/DAZ).
    uint32_t process_mono(float* buf, uint32_t nframes) noexcept;
    uint32_t process_stereo(float* buf_l, float* buf_r, uint32_t nframes) noexcept;

    // Canonical MixerEngine insert callbacks.
    static void rt_mono_thunk(void* ctx, float* buf, uint32_t nframes) noexcept;
    static void rt_stereo_thunk(void* ctx, float* buf_l, float* buf_r, uint32_t nframes) noexcept;

    uint64_t nan_sanitized_count() const noexcept {
        return nan_count_.load(std::memory_order_relaxed);
    }

private:
    static const void* host_get_extension(const clap_host_t* host, const char* extension_id) noexcept;
    static void host_request_restart(const clap_host_t* host) noexcept;
    static void host_request_process(const clap_host_t* host) noexcept;
    static void host_request_callback(const clap_host_t* host) noexcept;

    static uint32_t ev_in_size(const clap_input_events_t* list) noexcept;
    static const clap_event_header_t* ev_in_get(const clap_input_events_t* list, uint32_t index) noexcept;
    static bool ev_out_try_push(const clap_output_events_t* list, const clap_event_header_t* event) noexcept;

    uint32_t drain_param_events() noexcept;

    clap_host_t host_{};
    const clap_plugin_t* plugin_{nullptr};
    const clap_plugin_latency_t* ext_latency_{nullptr};
    const clap_plugin_params_t* ext_params_{nullptr};
    const clap_plugin_state_t* ext_state_{nullptr};
    const clap_plugin_audio_ports_t* ext_audio_ports_{nullptr};

    void* dl_handle_{nullptr};
    std::string lib_path_{};
    std::string plugin_id_{};
    std::string plugin_name_{};
    std::vector<PluginParamInfo> params_{};

    ChannelWidth width_{ChannelWidth::Stereo};
    uint32_t max_block_{kMaxBlock};
    uint32_t in_port_count_{1};
    uint32_t out_port_count_{1};
    uint32_t in_ch_count_{2};
    uint32_t out_ch_count_{2};
    uint32_t latency_samples_{0};
    bool activated_{false};
    bool processing_{false};
    bool loaded_{false};
    int64_t steady_time_{0};

    std::atomic<bool> req_restart_{false};
    std::atomic<bool> req_process_{false};
    std::atomic<bool> req_callback_{false};
    std::atomic<uint64_t> nan_count_{0};

    moodycamel::ReaderWriterQueue<ParamChange> param_queue_{128};

    // Pre-allocated RT event staging (zero heap alloc inside process).
    clap_event_param_value_t rt_events_[kMaxEventsPerBlock]{};
    uint32_t rt_event_count_{0};
    clap_input_events_t in_events_{};
    clap_output_events_t out_events_{};

    // Pre-allocated non-aliasing scratch audio buffers.
    alignas(64) float in_buf_[2][kMaxBlock]{};
    alignas(64) float out_buf_[2][kMaxBlock]{};
    alignas(64) float discard_buf_[kMaxBlock]{};
    float* in_ptrs_[2]{};
    float* out_ptrs_[2]{};
};

} // namespace olms::plugins

#endif // OLMS_ENGINE_CLAP_HOST_HPP

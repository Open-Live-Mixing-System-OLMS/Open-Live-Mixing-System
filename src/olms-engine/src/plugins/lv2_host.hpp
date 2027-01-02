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

#ifndef OLMS_ENGINE_LV2_HOST_HPP
#define OLMS_ENGINE_LV2_HOST_HPP

#include <atomic>
#include <cstdint>
#include <pthread.h>
#include <string>
#include <vector>

#include <lilv/lilv.h>
#include <lv2/atom/atom.h>
#include <lv2/core/lv2.h>
#include <lv2/options/options.h>
#include <lv2/urid/urid.h>
#include <lv2/worker/worker.h>
#include <readerwriterqueue.h>

#include "plugins/plugin_host_common.hpp"

namespace olms::plugins {

struct Lv2WorkMsg {
    uint32_t size{0};
    uint8_t data[4096]{};
};

// Headless LV2 host using system lilv-0 strictly off-RT (Core 0).
// RT audio thread ONLY calls raw LV2_Descriptor::run() and drains lock-free
// SPSC worker/parameter rings (zero lilv_* calls on RT).
class Lv2Host {
public:
    static constexpr uint32_t kMaxBlock = 256;
    static constexpr uint32_t kMaxControlPorts = 128;
    static constexpr uint32_t kMaxAtomPorts = 8;
    static constexpr uint32_t kAtomBufBytes = 4096;

    Lv2Host() noexcept = default;
    ~Lv2Host();

    Lv2Host(const Lv2Host&) = delete;
    Lv2Host& operator=(const Lv2Host&) = delete;

    bool load(const std::string& uri,
              double sample_rate,
              uint32_t max_block,
              ChannelWidth width) noexcept;
    void unload() noexcept;

    bool is_loaded() const noexcept { return loaded_; }
    uint32_t latency_samples() const noexcept { return latency_samples_; }
    ChannelWidth width() const noexcept { return width_; }
    const std::string& plugin_uri() const noexcept { return uri_; }
    const std::string& plugin_name() const noexcept { return name_; }
    const std::vector<PluginParamInfo>& params() const noexcept { return params_; }
    bool has_worker() const noexcept { return worker_iface_ != nullptr; }
    uint64_t worker_requests_handled() const noexcept {
        return worker_handled_.load(std::memory_order_relaxed);
    }
    uint64_t nan_sanitized_count() const noexcept {
        return nan_count_.load(std::memory_order_relaxed);
    }

    // Off-RT parameter enqueue (lock-free SPSC -> RT control_vals_[]).
    bool set_param(uint32_t port_index, float value) noexcept;
    float get_param(uint32_t port_index) const noexcept;

    // RT-safe processing (strictly ZERO lilv_* calls).
    uint32_t process_mono(float* buf, uint32_t nframes) noexcept;
    uint32_t process_stereo(float* buf_l, float* buf_r, uint32_t nframes) noexcept;

    static void rt_mono_thunk(void* ctx, float* buf, uint32_t nframes) noexcept;
    static void rt_stereo_thunk(void* ctx, float* buf_l, float* buf_r, uint32_t nframes) noexcept;

private:
    static LV2_URID urid_map_cb(LV2_URID_Map_Handle handle, const char* uri) noexcept;
    static const char* urid_unmap_cb(LV2_URID_Unmap_Handle handle, LV2_URID urid) noexcept;
    static LV2_Worker_Status schedule_work_cb(LV2_Worker_Schedule_Handle handle,
                                              uint32_t size,
                                              const void* data) noexcept;
    static LV2_Worker_Status worker_respond_cb(LV2_Worker_Respond_Handle handle,
                                               uint32_t size,
                                               const void* data) noexcept;
    static void* worker_thread_entry(void* arg) noexcept;
    void worker_loop() noexcept;
    bool start_worker() noexcept;
    void stop_worker() noexcept;
    void drain_params_rt() noexcept;
    void drain_worker_responses_rt() noexcept;
    void reset_atom_ports_rt() noexcept;

    std::string uri_{};
    std::string name_{};
    std::vector<PluginParamInfo> params_{};
    ChannelWidth width_{ChannelWidth::Stereo};
    uint32_t latency_samples_{0};
    int32_t latency_port_slot_{-1};

    LilvInstance* instance_{nullptr};
    const LV2_Descriptor* desc_{nullptr};
    LV2_Handle handle_{nullptr};
    const LV2_Worker_Interface* worker_iface_{nullptr};
    bool activated_{false};
    bool loaded_{false};

    // URID table (Core 0 only)
    std::vector<std::string> urid_strings_{};
    LV2_URID_Map urid_map_{};
    LV2_URID_Unmap urid_unmap_{};
    LV2_URID urid_atom_sequence_{0};
    LV2_URID urid_atom_chunk_{0};
    LV2_URID urid_atom_float_{0};
    LV2_URID urid_atom_int_{0};
    LV2_URID urid_buf_max_{0};
    LV2_URID urid_buf_min_{0};
    LV2_URID urid_buf_nom_{0};
    LV2_URID urid_sample_rate_{0};

    float opt_sample_rate_{48000.0f};
    int32_t opt_min_block_{1};
    int32_t opt_max_block_{static_cast<int32_t>(kMaxBlock)};
    int32_t opt_nom_block_{64};
    LV2_Options_Option options_[5]{};
    LV2_Worker_Schedule worker_schedule_{};

    // Audio & control bindings (pre-allocated, zero heap on RT)
    uint32_t num_audio_in_{0};
    uint32_t num_audio_out_{0};
    uint32_t num_control_slots_{0};
    int32_t port_to_control_slot_[256]{};
    uint32_t num_atom_in_{0};
    uint32_t num_atom_out_{0};

    alignas(64) float audio_in_[2][kMaxBlock]{};
    alignas(64) float audio_out_[2][kMaxBlock]{};
    alignas(64) float dummy_audio_in_[kMaxBlock]{};
    alignas(64) float dummy_audio_out_[kMaxBlock]{};
    alignas(64) float control_vals_[kMaxControlPorts]{};
    alignas(64) uint8_t atom_in_[kMaxAtomPorts][kAtomBufBytes]{};
    alignas(64) uint8_t atom_out_[kMaxAtomPorts][kAtomBufBytes]{};

    moodycamel::ReaderWriterQueue<ParamChange> param_queue_{128};
    moodycamel::ReaderWriterQueue<Lv2WorkMsg> rt_to_worker_{32};
    moodycamel::ReaderWriterQueue<Lv2WorkMsg> worker_to_rt_{32};

    pthread_t worker_thread_{};
    bool worker_running_{false};
    alignas(64) std::atomic<uint32_t> worker_wake_{0};
    alignas(64) std::atomic<uint32_t> worker_stop_{0};
    std::atomic<uint64_t> worker_handled_{0};
    std::atomic<uint64_t> nan_count_{0};
};

} // namespace olms::plugins

#endif // OLMS_ENGINE_LV2_HOST_HPP

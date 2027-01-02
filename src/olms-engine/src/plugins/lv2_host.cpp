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

#include "plugins/lv2_host.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <linux/futex.h>
#include <mutex>
#include <sys/syscall.h>
#include <unistd.h>

#include <lv2/atom/atom.h>
#include <lv2/buf-size/buf-size.h>
#include <lv2/parameters/parameters.h>
#include <lv2/urid/urid.h>

#include "rt/rt_utils.hpp"

namespace olms::plugins {

namespace {

std::mutex g_world_mu;
LilvWorld* g_world = nullptr;
uint32_t g_world_refs = 0;

LilvWorld* acquire_world() noexcept {
    std::lock_guard<std::mutex> lock(g_world_mu);
    if (!g_world) {
        g_world = lilv_world_new();
        if (!g_world) return nullptr;
        lilv_world_load_all(g_world);
    }
    ++g_world_refs;
    return g_world;
}

void release_world() noexcept {
    std::lock_guard<std::mutex> lock(g_world_mu);
    if (g_world_refs > 0 && --g_world_refs == 0 && g_world) {
        lilv_world_free(g_world);
        g_world = nullptr;
    }
}

void futex_wake_private(std::atomic<uint32_t>* addr) noexcept {
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

void futex_wait_private(std::atomic<uint32_t>* addr, uint32_t expected) noexcept {
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAIT_PRIVATE, expected, nullptr, nullptr, 0);
}

} // namespace

Lv2Host::~Lv2Host() {
    unload();
}

LV2_URID Lv2Host::urid_map_cb(LV2_URID_Map_Handle handle, const char* uri) noexcept {
    auto* self = static_cast<Lv2Host*>(handle);
    if (!self || !uri) return 0;
    for (size_t i = 0; i < self->urid_strings_.size(); ++i) {
        if (self->urid_strings_[i] == uri) {
            return static_cast<LV2_URID>(i + 1);
        }
    }
    self->urid_strings_.emplace_back(uri);
    return static_cast<LV2_URID>(self->urid_strings_.size());
}

const char* Lv2Host::urid_unmap_cb(LV2_URID_Unmap_Handle handle, LV2_URID urid) noexcept {
    auto* self = static_cast<Lv2Host*>(handle);
    if (!self || urid == 0 || urid > self->urid_strings_.size()) return nullptr;
    return self->urid_strings_[urid - 1].c_str();
}

LV2_Worker_Status Lv2Host::schedule_work_cb(LV2_Worker_Schedule_Handle handle,
                                            uint32_t size,
                                            const void* data) noexcept {
    auto* self = static_cast<Lv2Host*>(handle);
    if (!self || !data || size > sizeof(Lv2WorkMsg::data)) {
        return LV2_WORKER_ERR_NO_SPACE;
    }
    Lv2WorkMsg msg{};
    msg.size = size;
    if (size > 0) {
        std::memcpy(msg.data, data, size);
    }
    if (!self->rt_to_worker_.try_enqueue(msg)) {
        return LV2_WORKER_ERR_NO_SPACE;
    }
    self->worker_wake_.fetch_add(1, std::memory_order_release);
    futex_wake_private(&self->worker_wake_);
    return LV2_WORKER_SUCCESS;
}

LV2_Worker_Status Lv2Host::worker_respond_cb(LV2_Worker_Respond_Handle handle,
                                             uint32_t size,
                                             const void* data) noexcept {
    auto* self = static_cast<Lv2Host*>(handle);
    if (!self || !data || size > sizeof(Lv2WorkMsg::data)) {
        return LV2_WORKER_ERR_NO_SPACE;
    }
    Lv2WorkMsg resp{};
    resp.size = size;
    if (size > 0) {
        std::memcpy(resp.data, data, size);
    }
    if (!self->worker_to_rt_.try_enqueue(resp)) {
        return LV2_WORKER_ERR_NO_SPACE;
    }
    return LV2_WORKER_SUCCESS;
}

void* Lv2Host::worker_thread_entry(void* arg) noexcept {
    static_cast<Lv2Host*>(arg)->worker_loop();
    return nullptr;
}

void Lv2Host::worker_loop() noexcept {
    // Keep worker strictly off RT audio cores (Core 0 best-effort).
    rt::pin_thread_to_core(0);
    uint32_t seen = worker_wake_.load(std::memory_order_acquire);
    while (worker_stop_.load(std::memory_order_acquire) == 0) {
        Lv2WorkMsg msg{};
        bool did_work = false;
        while (rt_to_worker_.try_dequeue(msg)) {
            if (worker_iface_ && worker_iface_->work) {
                worker_iface_->work(handle_, &Lv2Host::worker_respond_cb, this, msg.size, msg.data);
                worker_handled_.fetch_add(1, std::memory_order_relaxed);
            }
            did_work = true;
        }
        if (did_work) {
            seen = worker_wake_.load(std::memory_order_acquire);
            continue;
        }
        if (worker_stop_.load(std::memory_order_acquire) != 0) break;
        futex_wait_private(&worker_wake_, seen);
        seen = worker_wake_.load(std::memory_order_acquire);
    }
}

bool Lv2Host::start_worker() noexcept {
    if (!worker_iface_ || !worker_iface_->work) return true;
    worker_stop_.store(0, std::memory_order_release);
    worker_wake_.store(0, std::memory_order_release);
    if (pthread_create(&worker_thread_, nullptr, &Lv2Host::worker_thread_entry, this) != 0) {
        return false;
    }
    worker_running_ = true;
    return true;
}

void Lv2Host::stop_worker() noexcept {
    if (!worker_running_) return;
    worker_stop_.store(1, std::memory_order_release);
    worker_wake_.fetch_add(1, std::memory_order_release);
    futex_wake_private(&worker_wake_);
    pthread_join(worker_thread_, nullptr);
    worker_running_ = false;
}

bool Lv2Host::load(const std::string& uri,
                   double sample_rate,
                   uint32_t max_block,
                   ChannelWidth width) noexcept {
    unload();

    LilvWorld* world = acquire_world();
    if (!world) {
        std::fprintf(stderr, "Lv2Host: failed to create LilvWorld\n");
        return false;
    }

    const LilvPlugins* all_plugins = lilv_world_get_all_plugins(world);
    LilvNode* uri_node = lilv_new_uri(world, uri.c_str());
    const LilvPlugin* plugin = lilv_plugins_get_by_uri(all_plugins, uri_node);
    lilv_node_free(uri_node);
    if (!plugin) {
        std::fprintf(stderr, "Lv2Host: plugin URI not found: %s\n", uri.c_str());
        release_world();
        return false;
    }

    uri_ = uri;
    LilvNode* name_node = lilv_plugin_get_name(plugin);
    if (name_node) {
        name_ = lilv_node_as_string(name_node);
        lilv_node_free(name_node);
    } else {
        name_ = uri;
    }

    width_ = width;
    urid_strings_.clear();
    urid_map_.handle = this;
    urid_map_.map = &Lv2Host::urid_map_cb;
    urid_unmap_.handle = this;
    urid_unmap_.unmap = &Lv2Host::urid_unmap_cb;

    urid_atom_sequence_ = urid_map_cb(this, LV2_ATOM__Sequence);
    urid_atom_chunk_ = urid_map_cb(this, LV2_ATOM__Chunk);
    urid_atom_float_ = urid_map_cb(this, LV2_ATOM__Float);
    urid_atom_int_ = urid_map_cb(this, LV2_ATOM__Int);
    urid_buf_max_ = urid_map_cb(this, LV2_BUF_SIZE__maxBlockLength);
    urid_buf_min_ = urid_map_cb(this, LV2_BUF_SIZE__minBlockLength);
    urid_buf_nom_ = urid_map_cb(this, LV2_BUF_SIZE__nominalBlockLength);
    urid_sample_rate_ = urid_map_cb(this, LV2_PARAMETERS__sampleRate);

    opt_sample_rate_ = static_cast<float>(sample_rate);
    opt_min_block_ = 1;
    opt_max_block_ = static_cast<int32_t>(std::min<uint32_t>(max_block, kMaxBlock));
    opt_nom_block_ = std::min<int32_t>(64, opt_max_block_);

    options_[0] = {LV2_OPTIONS_INSTANCE, 0, urid_buf_min_, sizeof(int32_t), urid_atom_int_, &opt_min_block_};
    options_[1] = {LV2_OPTIONS_INSTANCE, 0, urid_buf_max_, sizeof(int32_t), urid_atom_int_, &opt_max_block_};
    options_[2] = {LV2_OPTIONS_INSTANCE, 0, urid_buf_nom_, sizeof(int32_t), urid_atom_int_, &opt_nom_block_};
    options_[3] = {LV2_OPTIONS_INSTANCE, 0, urid_sample_rate_, sizeof(float), urid_atom_float_, &opt_sample_rate_};
    options_[4] = {LV2_OPTIONS_INSTANCE, 0, 0, 0, 0, nullptr};

    worker_schedule_.handle = this;
    worker_schedule_.schedule_work = &Lv2Host::schedule_work_cb;

    const LV2_Feature feat_map{LV2_URID__map, &urid_map_};
    const LV2_Feature feat_unmap{LV2_URID__unmap, &urid_unmap_};
    const LV2_Feature feat_opts{LV2_OPTIONS__options, options_};
    const LV2_Feature feat_bbl{LV2_BUF_SIZE__boundedBlockLength, nullptr};
    const LV2_Feature feat_sched{LV2_WORKER__schedule, &worker_schedule_};
    const LV2_Feature* features[] = {&feat_map, &feat_unmap, &feat_opts, &feat_bbl, &feat_sched, nullptr};

    instance_ = lilv_plugin_instantiate(plugin, sample_rate, features);
    if (!instance_) {
        std::fprintf(stderr, "Lv2Host: instantiate failed for %s\n", uri.c_str());
        release_world();
        return false;
    }

    desc_ = lilv_instance_get_descriptor(instance_);
    handle_ = lilv_instance_get_handle(instance_);
    if (desc_ && desc_->extension_data) {
        worker_iface_ = static_cast<const LV2_Worker_Interface*>(
            desc_->extension_data(LV2_WORKER__interface));
    }

    // Enumerate and connect ports (all lilv_* strictly here on Core 0).
    std::memset(audio_in_, 0, sizeof(audio_in_));
    std::memset(audio_out_, 0, sizeof(audio_out_));
    std::memset(dummy_audio_in_, 0, sizeof(dummy_audio_in_));
    std::memset(dummy_audio_out_, 0, sizeof(dummy_audio_out_));
    std::memset(control_vals_, 0, sizeof(control_vals_));
    std::memset(atom_in_, 0, sizeof(atom_in_));
    std::memset(atom_out_, 0, sizeof(atom_out_));
    for (int& m : port_to_control_slot_) m = -1;

    LilvNode* node_audio = lilv_new_uri(world, LV2_CORE__AudioPort);
    LilvNode* node_control = lilv_new_uri(world, LV2_CORE__ControlPort);
    LilvNode* node_atom = lilv_new_uri(world, LV2_ATOM__AtomPort);
    LilvNode* node_input = lilv_new_uri(world, LV2_CORE__InputPort);
    LilvNode* node_output = lilv_new_uri(world, LV2_CORE__OutputPort);
    LilvNode* node_latency = lilv_new_uri(world, LV2_CORE__reportsLatency);

    const uint32_t num_ports = lilv_plugin_get_num_ports(plugin);
    num_audio_in_ = 0;
    num_audio_out_ = 0;
    num_control_slots_ = 0;
    num_atom_in_ = 0;
    num_atom_out_ = 0;
    latency_port_slot_ = -1;
    params_.clear();

    for (uint32_t p = 0; p < num_ports; ++p) {
        const LilvPort* port = lilv_plugin_get_port_by_index(plugin, p);
        const bool is_in = lilv_port_is_a(plugin, port, node_input);
        const bool is_out = lilv_port_is_a(plugin, port, node_output);

        if (lilv_port_is_a(plugin, port, node_audio)) {
            if (is_in) {
                float* ptr = (num_audio_in_ < 2) ? audio_in_[num_audio_in_] : dummy_audio_in_;
                lilv_instance_connect_port(instance_, p, ptr);
                ++num_audio_in_;
            } else if (is_out) {
                float* ptr = (num_audio_out_ < 2) ? audio_out_[num_audio_out_] : dummy_audio_out_;
                lilv_instance_connect_port(instance_, p, ptr);
                ++num_audio_out_;
            }
        } else if (lilv_port_is_a(plugin, port, node_control)) {
            const uint32_t slot = num_control_slots_;
            if (slot < kMaxControlPorts) {
                LilvNode* def_n = nullptr;
                LilvNode* min_n = nullptr;
                LilvNode* max_n = nullptr;
                lilv_port_get_range(plugin, port, &def_n, &min_n, &max_n);
                const float def_v = def_n ? lilv_node_as_float(def_n) : 0.0f;
                const float min_v = min_n ? lilv_node_as_float(min_n) : 0.0f;
                const float max_v = max_n ? lilv_node_as_float(max_n) : 1.0f;
                control_vals_[slot] = std::isfinite(def_v) ? def_v : 0.0f;
                if (p < 256) port_to_control_slot_[p] = static_cast<int32_t>(slot);

                if (is_out && lilv_port_has_property(plugin, port, node_latency)) {
                    latency_port_slot_ = static_cast<int32_t>(slot);
                }

                PluginParamInfo pi{};
                pi.id = p;
                LilvNode* pname = lilv_port_get_name(plugin, port);
                if (pname) {
                    std::strncpy(pi.name, lilv_node_as_string(pname), sizeof(pi.name) - 1);
                    lilv_node_free(pname);
                }
                pi.min_val = min_v;
                pi.max_val = max_v;
                pi.def_val = control_vals_[slot];
                pi.is_output = is_out;
                params_.push_back(pi);

                lilv_instance_connect_port(instance_, p, &control_vals_[slot]);
                ++num_control_slots_;

                if (def_n) lilv_node_free(def_n);
                if (min_n) lilv_node_free(min_n);
                if (max_n) lilv_node_free(max_n);
            } else {
                static float s_sink = 0.0f;
                lilv_instance_connect_port(instance_, p, &s_sink);
            }
        } else if (lilv_port_is_a(plugin, port, node_atom)) {
            if (is_in && num_atom_in_ < kMaxAtomPorts) {
                auto* seq = reinterpret_cast<LV2_Atom_Sequence*>(atom_in_[num_atom_in_]);
                seq->atom.type = urid_atom_sequence_;
                seq->atom.size = sizeof(LV2_Atom_Sequence_Body);
                seq->body.unit = 0;
                seq->body.pad = 0;
                lilv_instance_connect_port(instance_, p, atom_in_[num_atom_in_]);
                ++num_atom_in_;
            } else if (is_out && num_atom_out_ < kMaxAtomPorts) {
                auto* seq = reinterpret_cast<LV2_Atom_Sequence*>(atom_out_[num_atom_out_]);
                seq->atom.type = urid_atom_sequence_;
                seq->atom.size = kAtomBufBytes - static_cast<uint32_t>(sizeof(LV2_Atom));
                seq->body.unit = 0;
                seq->body.pad = 0;
                lilv_instance_connect_port(instance_, p, atom_out_[num_atom_out_]);
                ++num_atom_out_;
            } else {
                lilv_instance_connect_port(instance_, p, atom_out_[0]);
            }
        }
    }

    lilv_node_free(node_audio);
    lilv_node_free(node_control);
    lilv_node_free(node_atom);
    lilv_node_free(node_input);
    lilv_node_free(node_output);
    lilv_node_free(node_latency);

    if (num_audio_in_ == 0 || num_audio_out_ == 0) {
        std::fprintf(stderr, "Lv2Host: plugin %s has no audio I/O ports\n", uri.c_str());
        unload();
        return false;
    }

    if (desc_ && desc_->activate) {
        desc_->activate(handle_);
        activated_ = true;
    }

    // Run one warm-up silence block off-RT to let latency output port settle.
    if (desc_ && desc_->run) {
        reset_atom_ports_rt();
        desc_->run(handle_, 64);
    }

    if (latency_port_slot_ >= 0) {
        const float lat = control_vals_[latency_port_slot_];
        latency_samples_ = (lat > 0.0f && std::isfinite(lat)) ? static_cast<uint32_t>(lat + 0.5f) : 0;
    } else {
        latency_samples_ = 0;
    }

    if (!start_worker()) {
        std::fprintf(stderr, "Lv2Host: failed to start LV2 worker thread for %s\n", uri.c_str());
        unload();
        return false;
    }

    loaded_ = true;
    return true;
}

void Lv2Host::unload() noexcept {
    stop_worker();
    if (instance_) {
        if (activated_ && desc_ && desc_->deactivate) {
            desc_->deactivate(handle_);
        }
        activated_ = false;
        lilv_instance_free(instance_);
        instance_ = nullptr;
        desc_ = nullptr;
        handle_ = nullptr;
        worker_iface_ = nullptr;
        release_world();
    }
    params_.clear();
    loaded_ = false;
    latency_samples_ = 0;
}

bool Lv2Host::set_param(uint32_t port_index, float value) noexcept {
    if (port_index >= 256 || port_to_control_slot_[port_index] < 0) return false;
    return param_queue_.try_enqueue(ParamChange{port_index, value});
}

float Lv2Host::get_param(uint32_t port_index) const noexcept {
    if (port_index >= 256 || port_to_control_slot_[port_index] < 0) return 0.0f;
    return control_vals_[port_to_control_slot_[port_index]];
}

void Lv2Host::drain_params_rt() noexcept {
    ParamChange pc{};
    while (param_queue_.try_dequeue(pc)) {
        if (pc.param_id < 256) {
            const int32_t slot = port_to_control_slot_[pc.param_id];
            if (slot >= 0) {
                control_vals_[slot] = pc.value;
            }
        }
    }
}

void Lv2Host::drain_worker_responses_rt() noexcept {
    if (__builtin_expect(worker_iface_ == nullptr, 1)) return;
    Lv2WorkMsg resp{};
    while (worker_to_rt_.try_dequeue(resp)) {
        if (worker_iface_->work_response) {
            worker_iface_->work_response(handle_, resp.size, resp.data);
        }
    }
    if (worker_iface_->end_run) {
        worker_iface_->end_run(handle_);
    }
}

void Lv2Host::reset_atom_ports_rt() noexcept {
    for (uint32_t i = 0; i < num_atom_in_; ++i) {
        auto* seq = reinterpret_cast<LV2_Atom_Sequence*>(atom_in_[i]);
        seq->atom.type = urid_atom_sequence_;
        seq->atom.size = sizeof(LV2_Atom_Sequence_Body);
        seq->body.unit = 0;
        seq->body.pad = 0;
    }
    for (uint32_t i = 0; i < num_atom_out_; ++i) {
        auto* seq = reinterpret_cast<LV2_Atom_Sequence*>(atom_out_[i]);
        seq->atom.type = urid_atom_sequence_;
        seq->atom.size = kAtomBufBytes - static_cast<uint32_t>(sizeof(LV2_Atom));
        seq->body.unit = 0;
        seq->body.pad = 0;
    }
}

uint32_t Lv2Host::process_mono(float* buf, uint32_t nframes) noexcept {
    if (__builtin_expect(!loaded_ || !desc_ || !desc_->run || nframes == 0, 0)) return 0;
    if (nframes > kMaxBlock) nframes = kMaxBlock;

    drain_params_rt();
    reset_atom_ports_rt();
    std::memcpy(audio_in_[0], buf, nframes * sizeof(float));
    if (num_audio_in_ > 1) {
        std::memcpy(audio_in_[1], buf, nframes * sizeof(float));
    }

    desc_->run(handle_, nframes);
    drain_worker_responses_rt();
    rt::enable_ftz_daz();

    const uint32_t bad = sanitize_audio(audio_out_[0], nframes);
    if (bad > 0) nan_count_.fetch_add(bad, std::memory_order_relaxed);
    std::memcpy(buf, audio_out_[0], nframes * sizeof(float));
    return bad;
}

uint32_t Lv2Host::process_stereo(float* buf_l, float* buf_r, uint32_t nframes) noexcept {
    if (__builtin_expect(!loaded_ || !desc_ || !desc_->run || nframes == 0, 0)) return 0;
    if (nframes > kMaxBlock) nframes = kMaxBlock;

    drain_params_rt();
    reset_atom_ports_rt();
    std::memcpy(audio_in_[0], buf_l, nframes * sizeof(float));
    if (num_audio_in_ > 1) {
        std::memcpy(audio_in_[1], buf_r, nframes * sizeof(float));
    }

    desc_->run(handle_, nframes);
    drain_worker_responses_rt();
    rt::enable_ftz_daz();

    uint32_t bad = sanitize_audio(audio_out_[0], nframes);
    if (num_audio_out_ > 1) {
        bad += sanitize_audio(audio_out_[1], nframes);
        std::memcpy(buf_l, audio_out_[0], nframes * sizeof(float));
        std::memcpy(buf_r, audio_out_[1], nframes * sizeof(float));
    } else {
        std::memcpy(buf_l, audio_out_[0], nframes * sizeof(float));
        std::memcpy(buf_r, audio_out_[0], nframes * sizeof(float));
    }
    if (bad > 0) nan_count_.fetch_add(bad, std::memory_order_relaxed);
    return bad;
}

void Lv2Host::rt_mono_thunk(void* ctx, float* buf, uint32_t nframes) noexcept {
    static_cast<Lv2Host*>(ctx)->process_mono(buf, nframes);
}

void Lv2Host::rt_stereo_thunk(void* ctx, float* buf_l, float* buf_r, uint32_t nframes) noexcept {
    static_cast<Lv2Host*>(ctx)->process_stereo(buf_l, buf_r, nframes);
}

} // namespace olms::plugins

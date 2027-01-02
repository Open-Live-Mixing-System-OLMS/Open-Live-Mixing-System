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

#include "plugins/clap_host.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <unordered_map>

#include "rt/rt_utils.hpp"

namespace olms::plugins {

namespace {

struct SharedClapLib {
    void* dl_handle{nullptr};
    const clap_plugin_entry_t* entry{nullptr};
    uint32_t ref_count{0};
};

std::mutex g_clap_lib_mu;
std::unordered_map<std::string, SharedClapLib> g_clap_libs;

const clap_plugin_entry_t* acquire_clap_lib(const std::string& path, void** out_dl) noexcept {
    std::lock_guard<std::mutex> lock(g_clap_lib_mu);
    auto it = g_clap_libs.find(path);
    if (it != g_clap_libs.end()) {
        ++it->second.ref_count;
        if (out_dl) *out_dl = it->second.dl_handle;
        return it->second.entry;
    }

    void* dl = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!dl) {
        std::fprintf(stderr, "ClapHost: dlopen(%s) failed: %s\n", path.c_str(), dlerror());
        return nullptr;
    }

    auto* entry = static_cast<const clap_plugin_entry_t*>(dlsym(dl, "clap_entry"));
    if (!entry) {
        std::fprintf(stderr, "ClapHost: missing clap_entry in %s\n", path.c_str());
        dlclose(dl);
        return nullptr;
    }

    if (!entry->init(path.c_str())) {
        std::fprintf(stderr, "ClapHost: clap_entry->init(%s) failed\n", path.c_str());
        dlclose(dl);
        return nullptr;
    }

    SharedClapLib lib{};
    lib.dl_handle = dl;
    lib.entry = entry;
    lib.ref_count = 1;
    g_clap_libs.emplace(path, lib);
    if (out_dl) *out_dl = dl;
    return entry;
}

void release_clap_lib(const std::string& path) noexcept {
    if (path.empty()) return;
    std::lock_guard<std::mutex> lock(g_clap_lib_mu);
    auto it = g_clap_libs.find(path);
    if (it == g_clap_libs.end()) return;
    if (--it->second.ref_count == 0) {
        if (it->second.entry && it->second.entry->deinit) {
            it->second.entry->deinit();
        }
        if (it->second.dl_handle) {
            dlclose(it->second.dl_handle);
        }
        g_clap_libs.erase(it);
    }
}

void host_log(const clap_host_t*, clap_log_severity severity, const char* msg) noexcept {
    if (!msg) return;
    if (severity >= CLAP_LOG_WARNING) {
        std::fprintf(stderr, "CLAP[%d]: %s\n", static_cast<int>(severity), msg);
    }
}

const clap_host_log_t g_host_log = {
    host_log,
};

void host_latency_changed(const clap_host_t*) noexcept {}

const clap_host_latency_t g_host_latency = {
    host_latency_changed,
};

void host_params_rescan(const clap_host_t*, clap_param_rescan_flags) noexcept {}
void host_params_clear(const clap_host_t*, clap_id, clap_param_clear_flags) noexcept {}
void host_params_request_flush(const clap_host_t*) noexcept {}

const clap_host_params_t g_host_params = {
    host_params_rescan,
    host_params_clear,
    host_params_request_flush,
};

bool host_is_main_thread(const clap_host_t*) noexcept { return true; }
bool host_is_audio_thread(const clap_host_t*) noexcept { return true; }

const clap_host_thread_check_t g_host_thread_check = {
    host_is_main_thread,
    host_is_audio_thread,
};

struct VecOutStreamCtx {
    std::vector<uint8_t>* buf{nullptr};
};

int64_t vec_stream_write(const clap_ostream_t* stream, const void* buffer, uint64_t size) noexcept {
    auto* ctx = static_cast<VecOutStreamCtx*>(stream->ctx);
    if (!ctx || !ctx->buf) return -1;
    if (size == 0) return 0;
    const auto* bytes = static_cast<const uint8_t*>(buffer);
    ctx->buf->insert(ctx->buf->end(), bytes, bytes + size);
    return static_cast<int64_t>(size);
}

struct MemInStreamCtx {
    const uint8_t* data{nullptr};
    size_t size{0};
    size_t pos{0};
};

int64_t mem_stream_read(const clap_istream_t* stream, void* buffer, uint64_t size) noexcept {
    auto* ctx = static_cast<MemInStreamCtx*>(stream->ctx);
    if (!ctx) return -1;
    const size_t avail = ctx->size - ctx->pos;
    const size_t to_read = std::min<size_t>(avail, static_cast<size_t>(size));
    if (to_read > 0) {
        std::memcpy(buffer, ctx->data + ctx->pos, to_read);
        ctx->pos += to_read;
    }
    return static_cast<int64_t>(to_read);
}

} // namespace

ClapHost::ClapHost() noexcept {
    host_.clap_version = CLAP_VERSION_INIT;
    host_.host_data = this;
    host_.name = "olms-engine";
    host_.vendor = "Open Live Mixing System";
    host_.url = "https://openlivemixingsystem.org";
    host_.version = "0.3.0";
    host_.get_extension = &ClapHost::host_get_extension;
    host_.request_restart = &ClapHost::host_request_restart;
    host_.request_process = &ClapHost::host_request_process;
    host_.request_callback = &ClapHost::host_request_callback;

    in_events_.ctx = this;
    in_events_.size = &ClapHost::ev_in_size;
    in_events_.get = &ClapHost::ev_in_get;

    out_events_.ctx = this;
    out_events_.try_push = &ClapHost::ev_out_try_push;

    in_ptrs_[0] = in_buf_[0];
    in_ptrs_[1] = in_buf_[1];
    out_ptrs_[0] = out_buf_[0];
    out_ptrs_[1] = out_buf_[1];
}

ClapHost::~ClapHost() {
    unload();
}

const void* ClapHost::host_get_extension(const clap_host_t*, const char* extension_id) noexcept {
    if (!extension_id) return nullptr;
    if (std::strcmp(extension_id, CLAP_EXT_LOG) == 0) return &g_host_log;
    if (std::strcmp(extension_id, CLAP_EXT_LATENCY) == 0) return &g_host_latency;
    if (std::strcmp(extension_id, CLAP_EXT_PARAMS) == 0) return &g_host_params;
    if (std::strcmp(extension_id, CLAP_EXT_THREAD_CHECK) == 0) return &g_host_thread_check;
    return nullptr;
}

void ClapHost::host_request_restart(const clap_host_t* host) noexcept {
    auto* self = static_cast<ClapHost*>(host->host_data);
    if (self) self->req_restart_.store(true, std::memory_order_release);
}

void ClapHost::host_request_process(const clap_host_t* host) noexcept {
    auto* self = static_cast<ClapHost*>(host->host_data);
    if (self) self->req_process_.store(true, std::memory_order_release);
}

void ClapHost::host_request_callback(const clap_host_t* host) noexcept {
    auto* self = static_cast<ClapHost*>(host->host_data);
    if (self) self->req_callback_.store(true, std::memory_order_release);
}

uint32_t ClapHost::ev_in_size(const clap_input_events_t* list) noexcept {
    const auto* self = static_cast<const ClapHost*>(list->ctx);
    return self ? self->rt_event_count_ : 0;
}

const clap_event_header_t* ClapHost::ev_in_get(const clap_input_events_t* list, uint32_t index) noexcept {
    const auto* self = static_cast<const ClapHost*>(list->ctx);
    if (!self || index >= self->rt_event_count_) return nullptr;
    return &self->rt_events_[index].header;
}

bool ClapHost::ev_out_try_push(const clap_output_events_t*, const clap_event_header_t*) noexcept {
    return true;
}

bool ClapHost::load(const std::string& path,
                    uint32_t plugin_index,
                    double sample_rate,
                    uint32_t max_block,
                    ChannelWidth width) noexcept {
    unload();

    const clap_plugin_entry_t* entry = acquire_clap_lib(path, &dl_handle_);
    if (!entry) return false;
    lib_path_ = path;

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        entry->get_factory ? entry->get_factory(CLAP_PLUGIN_FACTORY_ID) : nullptr);
    if (!factory) {
        std::fprintf(stderr, "ClapHost: no plugin factory in %s\n", path.c_str());
        unload();
        return false;
    }

    const uint32_t count = factory->get_plugin_count(factory);
    if (plugin_index >= count) {
        std::fprintf(stderr, "ClapHost: plugin index %u >= count %u in %s\n",
                     plugin_index, count, path.c_str());
        unload();
        return false;
    }

    const clap_plugin_descriptor_t* desc = factory->get_plugin_descriptor(factory, plugin_index);
    if (!desc || !desc->id) {
        unload();
        return false;
    }

    plugin_id_ = desc->id;
    plugin_name_ = desc->name ? desc->name : desc->id;

    plugin_ = factory->create_plugin(factory, &host_, desc->id);
    if (!plugin_) {
        std::fprintf(stderr, "ClapHost: create_plugin(%s) failed\n", desc->id);
        unload();
        return false;
    }

    if (!plugin_->init(plugin_)) {
        std::fprintf(stderr, "ClapHost: plugin->init(%s) failed\n", desc->id);
        plugin_->destroy(plugin_);
        plugin_ = nullptr;
        unload();
        return false;
    }

    ext_latency_ = static_cast<const clap_plugin_latency_t*>(
        plugin_->get_extension ? plugin_->get_extension(plugin_, CLAP_EXT_LATENCY) : nullptr);
    ext_params_ = static_cast<const clap_plugin_params_t*>(
        plugin_->get_extension ? plugin_->get_extension(plugin_, CLAP_EXT_PARAMS) : nullptr);
    ext_state_ = static_cast<const clap_plugin_state_t*>(
        plugin_->get_extension ? plugin_->get_extension(plugin_, CLAP_EXT_STATE) : nullptr);
    ext_audio_ports_ = static_cast<const clap_plugin_audio_ports_t*>(
        plugin_->get_extension ? plugin_->get_extension(plugin_, CLAP_EXT_AUDIO_PORTS) : nullptr);

    width_ = width;
    max_block_ = std::min<uint32_t>(max_block, kMaxBlock);

    in_port_count_ = 1;
    out_port_count_ = 1;
    in_ch_count_ = static_cast<uint32_t>(width_);
    out_ch_count_ = static_cast<uint32_t>(width_);

    if (ext_audio_ports_) {
        const uint32_t nip = ext_audio_ports_->count(plugin_, true);
        const uint32_t nop = ext_audio_ports_->count(plugin_, false);
        if (nip > 0) {
            clap_audio_port_info_t info{};
            if (ext_audio_ports_->get(plugin_, 0, true, &info)) {
                in_ch_count_ = std::min<uint32_t>(info.channel_count, 2);
            }
        }
        if (nop > 0) {
            clap_audio_port_info_t info{};
            if (ext_audio_ports_->get(plugin_, 0, false, &info)) {
                out_ch_count_ = std::min<uint32_t>(info.channel_count, 2);
            }
        }
    }

    params_.clear();
    if (ext_params_) {
        const uint32_t np = ext_params_->count(plugin_);
        params_.reserve(np);
        for (uint32_t i = 0; i < np; ++i) {
            clap_param_info_t pinfo{};
            if (!ext_params_->get_info(plugin_, i, &pinfo)) continue;
            PluginParamInfo pi{};
            pi.id = pinfo.id;
            std::strncpy(pi.name, pinfo.name, sizeof(pi.name) - 1);
            pi.min_val = static_cast<float>(pinfo.min_value);
            pi.max_val = static_cast<float>(pinfo.max_value);
            pi.def_val = static_cast<float>(pinfo.default_value);
            pi.is_output = (pinfo.flags & CLAP_PARAM_IS_READONLY) != 0;
            params_.push_back(pi);
        }
    }

    if (!plugin_->activate(plugin_, sample_rate, 1, max_block_)) {
        std::fprintf(stderr, "ClapHost: plugin->activate(%s) failed\n", desc->id);
        unload();
        return false;
    }
    activated_ = true;

    latency_samples_ = (ext_latency_ && ext_latency_->get) ? ext_latency_->get(plugin_) : 0;

    if (plugin_->start_processing) {
        if (!plugin_->start_processing(plugin_)) {
            std::fprintf(stderr, "ClapHost: plugin->start_processing(%s) failed\n", desc->id);
            unload();
            return false;
        }
        processing_ = true;
    }

    std::memset(in_buf_, 0, sizeof(in_buf_));
    std::memset(out_buf_, 0, sizeof(out_buf_));
    std::memset(discard_buf_, 0, sizeof(discard_buf_));
    steady_time_ = 0;
    loaded_ = true;
    return true;
}

void ClapHost::unload() noexcept {
    if (plugin_) {
        if (processing_ && plugin_->stop_processing) {
            plugin_->stop_processing(plugin_);
        }
        processing_ = false;
        if (activated_ && plugin_->deactivate) {
            plugin_->deactivate(plugin_);
        }
        activated_ = false;
        if (plugin_->destroy) {
            plugin_->destroy(plugin_);
        }
        plugin_ = nullptr;
    }
    ext_latency_ = nullptr;
    ext_params_ = nullptr;
    ext_state_ = nullptr;
    ext_audio_ports_ = nullptr;
    params_.clear();

    if (!lib_path_.empty()) {
        release_clap_lib(lib_path_);
        lib_path_.clear();
    }
    dl_handle_ = nullptr;
    loaded_ = false;
    latency_samples_ = 0;
}

bool ClapHost::set_param(uint32_t param_id, float value) noexcept {
    ParamChange pc{param_id, value};
    return param_queue_.try_enqueue(pc);
}

bool ClapHost::save_state(std::vector<uint8_t>& out) noexcept {
    if (!loaded_ || !ext_state_ || !ext_state_->save) return false;
    out.clear();
    VecOutStreamCtx ctx{&out};
    clap_ostream_t stream{};
    stream.ctx = &ctx;
    stream.write = &vec_stream_write;
    return ext_state_->save(plugin_, &stream);
}

bool ClapHost::load_state(const uint8_t* data, size_t size) noexcept {
    if (!loaded_ || !ext_state_ || !ext_state_->load || !data) return false;
    MemInStreamCtx ctx{data, size, 0};
    clap_istream_t stream{};
    stream.ctx = &ctx;
    stream.read = &mem_stream_read;
    return ext_state_->load(plugin_, &stream);
}

uint32_t ClapHost::drain_param_events() noexcept {
    rt_event_count_ = 0;
    ParamChange pc{};
    while (rt_event_count_ < kMaxEventsPerBlock && param_queue_.try_dequeue(pc)) {
        auto& ev = rt_events_[rt_event_count_++];
        ev.header.size = sizeof(clap_event_param_value_t);
        ev.header.time = 0;
        ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        ev.header.type = CLAP_EVENT_PARAM_VALUE;
        ev.header.flags = 0;
        ev.param_id = pc.param_id;
        ev.cookie = nullptr;
        ev.note_id = -1;
        ev.port_index = -1;
        ev.channel = -1;
        ev.key = -1;
        ev.value = static_cast<double>(pc.value);
    }
    return rt_event_count_;
}

uint32_t ClapHost::process_mono(float* buf, uint32_t nframes) noexcept {
    if (__builtin_expect(!loaded_ || !plugin_ || nframes == 0, 0)) return 0;
    if (nframes > kMaxBlock) nframes = kMaxBlock;

    std::memcpy(in_buf_[0], buf, nframes * sizeof(float));
    if (in_ch_count_ > 1) {
        std::memcpy(in_buf_[1], buf, nframes * sizeof(float));
    }
    std::memset(out_buf_[0], 0, nframes * sizeof(float));
    std::memset(out_buf_[1], 0, nframes * sizeof(float));

    drain_param_events();

    clap_audio_buffer_t ain{};
    ain.data32 = in_ptrs_;
    ain.channel_count = in_ch_count_;

    clap_audio_buffer_t aout{};
    aout.data32 = out_ptrs_;
    aout.channel_count = out_ch_count_;

    clap_process_t proc{};
    proc.steady_time = steady_time_;
    proc.frames_count = nframes;
    proc.transport = nullptr;
    proc.audio_inputs = &ain;
    proc.audio_inputs_count = 1;
    proc.audio_outputs = &aout;
    proc.audio_outputs_count = 1;
    proc.in_events = &in_events_;
    proc.out_events = &out_events_;

    plugin_->process(plugin_, &proc);
    rt::enable_ftz_daz();
    steady_time_ += static_cast<int64_t>(nframes);

    const uint32_t bad = sanitize_audio(out_buf_[0], nframes);
    if (bad > 0) nan_count_.fetch_add(bad, std::memory_order_relaxed);
    std::memcpy(buf, out_buf_[0], nframes * sizeof(float));
    return bad;
}

uint32_t ClapHost::process_stereo(float* buf_l, float* buf_r, uint32_t nframes) noexcept {
    if (__builtin_expect(!loaded_ || !plugin_ || nframes == 0, 0)) return 0;
    if (nframes > kMaxBlock) nframes = kMaxBlock;

    std::memcpy(in_buf_[0], buf_l, nframes * sizeof(float));
    std::memcpy(in_buf_[1], buf_r, nframes * sizeof(float));
    std::memset(out_buf_[0], 0, nframes * sizeof(float));
    std::memset(out_buf_[1], 0, nframes * sizeof(float));

    drain_param_events();

    clap_audio_buffer_t ain{};
    ain.data32 = in_ptrs_;
    ain.channel_count = in_ch_count_;

    clap_audio_buffer_t aout{};
    aout.data32 = out_ptrs_;
    aout.channel_count = out_ch_count_;

    clap_process_t proc{};
    proc.steady_time = steady_time_;
    proc.frames_count = nframes;
    proc.transport = nullptr;
    proc.audio_inputs = &ain;
    proc.audio_inputs_count = 1;
    proc.audio_outputs = &aout;
    proc.audio_outputs_count = 1;
    proc.in_events = &in_events_;
    proc.out_events = &out_events_;

    plugin_->process(plugin_, &proc);
    rt::enable_ftz_daz();
    steady_time_ += static_cast<int64_t>(nframes);

    uint32_t bad = sanitize_audio(out_buf_[0], nframes);
    if (out_ch_count_ > 1) {
        bad += sanitize_audio(out_buf_[1], nframes);
        std::memcpy(buf_l, out_buf_[0], nframes * sizeof(float));
        std::memcpy(buf_r, out_buf_[1], nframes * sizeof(float));
    } else {
        std::memcpy(buf_l, out_buf_[0], nframes * sizeof(float));
        std::memcpy(buf_r, out_buf_[0], nframes * sizeof(float));
    }
    if (bad > 0) nan_count_.fetch_add(bad, std::memory_order_relaxed);
    return bad;
}

void ClapHost::rt_mono_thunk(void* ctx, float* buf, uint32_t nframes) noexcept {
    static_cast<ClapHost*>(ctx)->process_mono(buf, nframes);
}

void ClapHost::rt_stereo_thunk(void* ctx, float* buf_l, float* buf_r, uint32_t nframes) noexcept {
    static_cast<ClapHost*>(ctx)->process_stereo(buf_l, buf_r, nframes);
}

} // namespace olms::plugins

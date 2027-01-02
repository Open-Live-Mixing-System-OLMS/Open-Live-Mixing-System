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

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <time.h>

#include <clap/clap.h>

namespace {

constexpr clap_id kParamGain = 0;
constexpr clap_id kParamFaultMode = 1; // 0=normal, 1=SIGSEGV, 2=hang 5ms, 3=NaN/Inf, 4=denormal
constexpr uint32_t kStateMagic = 0x4F4C4D46u; // "OLMF"

struct FaultStateData {
    uint32_t magic;
    double gain;
};

struct FaultPlugin {
    clap_plugin_t plugin{};
    const clap_host_t* host{nullptr};
    std::atomic<double> gain{1.0};
    std::atomic<int> fault_mode{0};
};

const char* const kFeatures[] = {
    CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,
    CLAP_PLUGIN_FEATURE_UTILITY,
    nullptr,
};

const clap_plugin_descriptor_t kDescriptor = {
    CLAP_VERSION_INIT,
    "org.openlivemixingsystem.test-fault",
    "OLMS Test Fault Injector",
    "Open Live Mixing System",
    "https://openlivemixingsystem.org",
    "",
    "",
    "0.3.0",
    "Fault-injection CLAP plugin for olms-plugin-sandbox torture testing.",
    kFeatures,
};

bool init_plugin(const clap_plugin_t*) noexcept { return true; }
void destroy_plugin(const clap_plugin_t* p) noexcept { delete static_cast<FaultPlugin*>(p->plugin_data); }
bool activate_plugin(const clap_plugin_t*, double, uint32_t, uint32_t) noexcept { return true; }
void deactivate_plugin(const clap_plugin_t*) noexcept {}
bool start_processing(const clap_plugin_t*) noexcept { return true; }
void stop_processing(const clap_plugin_t*) noexcept {}
void reset_plugin(const clap_plugin_t*) noexcept {}

void apply_events(FaultPlugin* fp, const clap_input_events_t* in_events) noexcept {
    if (!in_events) return;
    const uint32_t n = in_events->size(in_events);
    for (uint32_t i = 0; i < n; ++i) {
        const clap_event_header_t* hdr = in_events->get(in_events, i);
        if (!hdr || hdr->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
        if (hdr->type == CLAP_EVENT_PARAM_VALUE) {
            const auto* ev = reinterpret_cast<const clap_event_param_value_t*>(hdr);
            if (ev->param_id == kParamGain) {
                fp->gain.store(std::clamp(ev->value, 0.0, 4.0), std::memory_order_relaxed);
            } else if (ev->param_id == kParamFaultMode) {
                fp->fault_mode.store(static_cast<int>(ev->value + 0.5), std::memory_order_relaxed);
            }
        }
    }
}

clap_process_status process_plugin(const clap_plugin_t* p, const clap_process_t* proc) noexcept {
    auto* fp = static_cast<FaultPlugin*>(p->plugin_data);
    apply_events(fp, proc->in_events);

    const int mode = fp->fault_mode.load(std::memory_order_relaxed);
    if (mode == 1) {
        volatile int* boom = nullptr;
        *boom = 42; // intentional SIGSEGV
    } else if (mode == 2) {
        struct timespec ts{0, 5000000L}; // 5 ms hang (> 400 us timeout)
        nanosleep(&ts, nullptr);
    }

    const float g = static_cast<float>(fp->gain.load(std::memory_order_relaxed));
    const auto& ain = proc->audio_inputs[0];
    const auto& aout = proc->audio_outputs[0];
    const uint32_t nframes = proc->frames_count;
    for (uint32_t ch = 0; ch < aout.channel_count; ++ch) {
        const float* src = (ch < ain.channel_count) ? ain.data32[ch] : ain.data32[0];
        float* dst = aout.data32[ch];
        for (uint32_t i = 0; i < nframes; ++i) {
            if (mode == 3) {
                dst[i] = (i & 1u) ? std::numeric_limits<float>::quiet_NaN()
                                  : std::numeric_limits<float>::infinity();
            } else if (mode == 4) {
                dst[i] = 1e-40f; // subnormal/denormal
            } else {
                dst[i] = src[i] * g;
            }
        }
    }
    return CLAP_PROCESS_CONTINUE;
}

uint32_t audio_ports_count(const clap_plugin_t*, bool) noexcept { return 1; }
bool audio_ports_get(const clap_plugin_t*, uint32_t idx, bool is_in, clap_audio_port_info_t* info) noexcept {
    if (idx != 0 || !info) return false;
    std::memset(info, 0, sizeof(*info));
    info->id = is_in ? 0 : 1;
    std::snprintf(info->name, sizeof(info->name), "%s", is_in ? "In" : "Out");
    info->channel_count = 2;
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    info->port_type = CLAP_PORT_STEREO;
    info->in_place_pair = is_in ? 1 : 0;
    return true;
}
const clap_plugin_audio_ports_t kExtAudioPorts = {audio_ports_count, audio_ports_get};

uint32_t params_count(const clap_plugin_t*) noexcept { return 2; }
bool params_get_info(const clap_plugin_t*, uint32_t idx, clap_param_info_t* info) noexcept {
    if (!info) return false;
    std::memset(info, 0, sizeof(*info));
    if (idx == 0) {
        info->id = kParamGain;
        info->flags = CLAP_PARAM_IS_AUTOMATABLE;
        std::snprintf(info->name, sizeof(info->name), "Gain");
        info->min_value = 0.0;
        info->max_value = 4.0;
        info->default_value = 1.0;
        return true;
    }
    if (idx == 1) {
        info->id = kParamFaultMode;
        info->flags = CLAP_PARAM_IS_STEPPED;
        std::snprintf(info->name, sizeof(info->name), "Fault Mode");
        info->min_value = 0.0;
        info->max_value = 4.0;
        info->default_value = 0.0;
        return true;
    }
    return false;
}
bool params_get_value(const clap_plugin_t* p, clap_id id, double* out) noexcept {
    if (!out) return false;
    const auto* fp = static_cast<const FaultPlugin*>(p->plugin_data);
    if (id == kParamGain) { *out = fp->gain.load(std::memory_order_relaxed); return true; }
    if (id == kParamFaultMode) { *out = fp->fault_mode.load(std::memory_order_relaxed); return true; }
    return false;
}
bool params_value_to_text(const clap_plugin_t*, clap_id, double v, char* out, uint32_t cap) noexcept {
    if (!out || cap == 0) return false;
    std::snprintf(out, cap, "%.2f", v);
    return true;
}
bool params_text_to_value(const clap_plugin_t*, clap_id, const char* txt, double* out) noexcept {
    if (!txt || !out) return false;
    *out = std::strtod(txt, nullptr);
    return true;
}
void params_flush(const clap_plugin_t* p, const clap_input_events_t* in, const clap_output_events_t*) noexcept {
    apply_events(static_cast<FaultPlugin*>(p->plugin_data), in);
}
const clap_plugin_params_t kExtParams = {
    params_count, params_get_info, params_get_value, params_value_to_text, params_text_to_value, params_flush
};

bool state_save(const clap_plugin_t* p, const clap_ostream_t* s) noexcept {
    const auto* fp = static_cast<const FaultPlugin*>(p->plugin_data);
    FaultStateData d{kStateMagic, fp->gain.load(std::memory_order_relaxed)};
    return s && s->write && s->write(s, &d, sizeof(d)) == static_cast<int64_t>(sizeof(d));
}
bool state_load(const clap_plugin_t* p, const clap_istream_t* s) noexcept {
    FaultStateData d{};
    if (!s || !s->read || s->read(s, &d, sizeof(d)) != static_cast<int64_t>(sizeof(d))) return false;
    if (d.magic != kStateMagic) return false;
    static_cast<FaultPlugin*>(p->plugin_data)->gain.store(d.gain, std::memory_order_relaxed);
    return true;
}
const clap_plugin_state_t kExtState = {state_save, state_load};

uint32_t latency_get(const clap_plugin_t*) noexcept { return 0; }
const clap_plugin_latency_t kExtLatency = {latency_get};

const void* get_extension(const clap_plugin_t*, const char* id) noexcept {
    if (!id) return nullptr;
    if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0) return &kExtAudioPorts;
    if (std::strcmp(id, CLAP_EXT_PARAMS) == 0) return &kExtParams;
    if (std::strcmp(id, CLAP_EXT_STATE) == 0) return &kExtState;
    if (std::strcmp(id, CLAP_EXT_LATENCY) == 0) return &kExtLatency;
    return nullptr;
}
void on_main_thread(const clap_plugin_t*) noexcept {}

uint32_t factory_count(const clap_plugin_factory_t*) noexcept { return 1; }
const clap_plugin_descriptor_t* factory_desc(const clap_plugin_factory_t*, uint32_t i) noexcept {
    return (i == 0) ? &kDescriptor : nullptr;
}
const clap_plugin_t* factory_create(const clap_plugin_factory_t*, const clap_host_t* h, const char* id) noexcept {
    if (!h || !id || std::strcmp(id, kDescriptor.id) != 0) return nullptr;
    auto* fp = new (std::nothrow) FaultPlugin();
    if (!fp) return nullptr;
    fp->host = h;
    fp->plugin.desc = &kDescriptor;
    fp->plugin.plugin_data = fp;
    fp->plugin.init = &init_plugin;
    fp->plugin.destroy = &destroy_plugin;
    fp->plugin.activate = &activate_plugin;
    fp->plugin.deactivate = &deactivate_plugin;
    fp->plugin.start_processing = &start_processing;
    fp->plugin.stop_processing = &stop_processing;
    fp->plugin.reset = &reset_plugin;
    fp->plugin.process = &process_plugin;
    fp->plugin.get_extension = &get_extension;
    fp->plugin.on_main_thread = &on_main_thread;
    return &fp->plugin;
}
const clap_plugin_factory_t kFactory = {factory_count, factory_desc, factory_create};

bool entry_init(const char*) noexcept { return true; }
void entry_deinit() noexcept {}
const void* entry_get_factory(const char* id) noexcept {
    return (id && std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0) ? &kFactory : nullptr;
}

} // namespace

extern "C" {
__attribute__((visibility("default")))
const clap_plugin_entry_t clap_entry = {
    CLAP_VERSION_INIT,
    &entry_init,
    &entry_deinit,
    &entry_get_factory,
};
}

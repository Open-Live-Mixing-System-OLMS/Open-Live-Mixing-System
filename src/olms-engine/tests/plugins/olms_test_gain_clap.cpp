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

#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#include <pmmintrin.h>
#endif
#include <clap/clap.h>

namespace {

constexpr clap_id kParamGain = 0;
constexpr clap_id kParamInvert = 1;
constexpr uint32_t kStateMagic = 0x4F4C4D47u; // "OLMG"
constexpr uint32_t kStateVersion = 1;

struct GainStateData {
    uint32_t magic;
    uint32_t version;
    double gain;
    double invert;
};

struct GainPlugin {
    clap_plugin_t plugin{};
    const clap_host_t* host{nullptr};
    std::atomic<double> gain{1.0};
    std::atomic<double> invert{0.0};
    bool activated{false};
};

const char* const kFeatures[] = {
    CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,
    CLAP_PLUGIN_FEATURE_UTILITY,
    CLAP_PLUGIN_FEATURE_STEREO,
    nullptr,
};

const clap_plugin_descriptor_t kDescriptor = {
    CLAP_VERSION_INIT,
    "org.openlivemixingsystem.test-gain",
    "OLMS Test Gain",
    "Open Live Mixing System",
    "https://openlivemixingsystem.org",
    "",
    "",
    "0.3.0",
    "Clean-room zero-latency CLAP test plugin for olms-engine Gate 3 CI.",
    kFeatures,
};

bool init_plugin(const clap_plugin_t*) noexcept { return true; }

void destroy_plugin(const clap_plugin_t* p) noexcept {
    delete static_cast<GainPlugin*>(p->plugin_data);
}

bool activate_plugin(const clap_plugin_t* p, double, uint32_t, uint32_t) noexcept {
    static_cast<GainPlugin*>(p->plugin_data)->activated = true;
    return true;
}

void deactivate_plugin(const clap_plugin_t* p) noexcept {
    static_cast<GainPlugin*>(p->plugin_data)->activated = false;
}

bool start_processing(const clap_plugin_t*) noexcept { return true; }
void stop_processing(const clap_plugin_t*) noexcept {}
void reset_plugin(const clap_plugin_t*) noexcept {}

void apply_events(GainPlugin* gp, const clap_input_events_t* in_events) noexcept {
    if (!in_events) return;
    const uint32_t count = in_events->size(in_events);
    for (uint32_t i = 0; i < count; ++i) {
        const clap_event_header_t* hdr = in_events->get(in_events, i);
        if (!hdr || hdr->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
        if (hdr->type == CLAP_EVENT_PARAM_VALUE) {
            const auto* ev = reinterpret_cast<const clap_event_param_value_t*>(hdr);
            if (ev->param_id == kParamGain) {
                gp->gain.store(std::clamp(ev->value, 0.0, 4.0), std::memory_order_relaxed);
            } else if (ev->param_id == kParamInvert) {
                gp->invert.store(ev->value >= 0.5 ? 1.0 : 0.0, std::memory_order_relaxed);
            }
        }
    }
}

clap_process_status process_plugin(const clap_plugin_t* p, const clap_process_t* proc) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    const unsigned int prev_mxcsr = _mm_getcsr();
    const bool need_mxcsr = (prev_mxcsr & 0x8040u) != 0x8040u;
    if (need_mxcsr) _mm_setcsr(prev_mxcsr | 0x8040u);
    struct MxcsrGuard {
        unsigned int prev;
        bool active;
        ~MxcsrGuard() noexcept { if (active) _mm_setcsr(prev); }
    } mxcsr_guard{prev_mxcsr, need_mxcsr};
#endif
    auto* gp = static_cast<GainPlugin*>(p->plugin_data);
    apply_events(gp, proc->in_events);

    if (proc->audio_inputs_count == 0 || proc->audio_outputs_count == 0) {
        return CLAP_PROCESS_SLEEP;
    }

    const float g = static_cast<float>(gp->gain.load(std::memory_order_relaxed));
    const float sign = (gp->invert.load(std::memory_order_relaxed) >= 0.5) ? -1.0f : 1.0f;
    const float mult = g * sign;

    const auto& ain = proc->audio_inputs[0];
    const auto& aout = proc->audio_outputs[0];
    const uint32_t nframes = proc->frames_count;
    const uint32_t out_ch = aout.channel_count;
    const uint32_t in_ch = ain.channel_count;

    if (ain.data32 && aout.data32) {
        for (uint32_t ch = 0; ch < out_ch; ++ch) {
            const float* src = (ch < in_ch) ? ain.data32[ch] : ain.data32[0];
            float* dst = aout.data32[ch];
            if (!src || !dst) continue;
            for (uint32_t i = 0; i < nframes; ++i) {
                dst[i] = src[i] * mult;
            }
        }
    }
    return CLAP_PROCESS_CONTINUE;
}

uint32_t audio_ports_count(const clap_plugin_t*, bool) noexcept { return 1; }

bool audio_ports_get(const clap_plugin_t*, uint32_t index, bool is_input, clap_audio_port_info_t* info) noexcept {
    if (index != 0 || !info) return false;
    std::memset(info, 0, sizeof(*info));
    info->id = is_input ? 0 : 1;
    std::snprintf(info->name, sizeof(info->name), "%s", is_input ? "Main In" : "Main Out");
    info->channel_count = 2;
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    info->port_type = CLAP_PORT_STEREO;
    info->in_place_pair = is_input ? 1 : 0;
    return true;
}

const clap_plugin_audio_ports_t kExtAudioPorts = {
    audio_ports_count,
    audio_ports_get,
};

uint32_t params_count(const clap_plugin_t*) noexcept { return 2; }

bool params_get_info(const clap_plugin_t*, uint32_t idx, clap_param_info_t* info) noexcept {
    if (!info) return false;
    std::memset(info, 0, sizeof(*info));
    if (idx == 0) {
        info->id = kParamGain;
        info->flags = CLAP_PARAM_IS_AUTOMATABLE;
        info->cookie = nullptr;
        std::snprintf(info->name, sizeof(info->name), "Gain");
        std::snprintf(info->module, sizeof(info->module), "Main");
        info->min_value = 0.0;
        info->max_value = 4.0;
        info->default_value = 1.0;
        return true;
    }
    if (idx == 1) {
        info->id = kParamInvert;
        info->flags = CLAP_PARAM_IS_AUTOMATABLE | CLAP_PARAM_IS_STEPPED;
        info->cookie = nullptr;
        std::snprintf(info->name, sizeof(info->name), "Polarity Invert");
        std::snprintf(info->module, sizeof(info->module), "Main");
        info->min_value = 0.0;
        info->max_value = 1.0;
        info->default_value = 0.0;
        return true;
    }
    return false;
}

bool params_get_value(const clap_plugin_t* p, clap_id id, double* out_val) noexcept {
    if (!out_val) return false;
    const auto* gp = static_cast<const GainPlugin*>(p->plugin_data);
    if (id == kParamGain) {
        *out_val = gp->gain.load(std::memory_order_relaxed);
        return true;
    }
    if (id == kParamInvert) {
        *out_val = gp->invert.load(std::memory_order_relaxed);
        return true;
    }
    return false;
}

bool params_value_to_text(const clap_plugin_t*, clap_id id, double val, char* out, uint32_t cap) noexcept {
    if (!out || cap == 0) return false;
    if (id == kParamGain) {
        std::snprintf(out, cap, "%.3f", val);
        return true;
    }
    if (id == kParamInvert) {
        std::snprintf(out, cap, "%s", val >= 0.5 ? "Inv" : "Norm");
        return true;
    }
    return false;
}

bool params_text_to_value(const clap_plugin_t*, clap_id id, const char* text, double* out_val) noexcept {
    if (!text || !out_val) return false;
    if (id == kParamGain) {
        char* end = nullptr;
        const double v = std::strtod(text, &end);
        if (end == text) return false;
        *out_val = std::clamp(v, 0.0, 4.0);
        return true;
    }
    if (id == kParamInvert) {
        if (std::strcmp(text, "Inv") == 0 || std::strcmp(text, "1") == 0) {
            *out_val = 1.0;
            return true;
        }
        if (std::strcmp(text, "Norm") == 0 || std::strcmp(text, "0") == 0) {
            *out_val = 0.0;
            return true;
        }
        return false;
    }
    return false;
}

void params_flush(const clap_plugin_t* p, const clap_input_events_t* in, const clap_output_events_t*) noexcept {
    apply_events(static_cast<GainPlugin*>(p->plugin_data), in);
}

const clap_plugin_params_t kExtParams = {
    params_count,
    params_get_info,
    params_get_value,
    params_value_to_text,
    params_text_to_value,
    params_flush,
};

bool state_save(const clap_plugin_t* p, const clap_ostream_t* stream) noexcept {
    if (!stream || !stream->write) return false;
    const auto* gp = static_cast<const GainPlugin*>(p->plugin_data);
    GainStateData s{};
    s.magic = kStateMagic;
    s.version = kStateVersion;
    s.gain = gp->gain.load(std::memory_order_relaxed);
    s.invert = gp->invert.load(std::memory_order_relaxed);
    const auto* ptr = reinterpret_cast<const uint8_t*>(&s);
    size_t written = 0;
    while (written < sizeof(s)) {
        const int64_t n = stream->write(stream, ptr + written, sizeof(s) - written);
        if (n <= 0) return false;
        written += static_cast<size_t>(n);
    }
    return true;
}

bool state_load(const clap_plugin_t* p, const clap_istream_t* stream) noexcept {
    if (!stream || !stream->read) return false;
    GainStateData s{};
    auto* ptr = reinterpret_cast<uint8_t*>(&s);
    size_t got = 0;
    while (got < sizeof(s)) {
        const int64_t n = stream->read(stream, ptr + got, sizeof(s) - got);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    if (s.magic != kStateMagic || s.version != kStateVersion) return false;
    auto* gp = static_cast<GainPlugin*>(p->plugin_data);
    gp->gain.store(std::clamp(s.gain, 0.0, 4.0), std::memory_order_relaxed);
    gp->invert.store(s.invert >= 0.5 ? 1.0 : 0.0, std::memory_order_relaxed);
    if (gp->host && gp->host->get_extension) {
        const auto* hp = static_cast<const clap_host_params_t*>(
            gp->host->get_extension(gp->host, CLAP_EXT_PARAMS));
        if (hp && hp->rescan) {
            hp->rescan(gp->host, CLAP_PARAM_RESCAN_VALUES);
        }
    }
    return true;
}

const clap_plugin_state_t kExtState = {
    state_save,
    state_load,
};

uint32_t latency_get(const clap_plugin_t*) noexcept { return 0; }

const clap_plugin_latency_t kExtLatency = {
    latency_get,
};

const void* get_extension(const clap_plugin_t*, const char* id) noexcept {
    if (!id) return nullptr;
    if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0) return &kExtAudioPorts;
    if (std::strcmp(id, CLAP_EXT_PARAMS) == 0) return &kExtParams;
    if (std::strcmp(id, CLAP_EXT_STATE) == 0) return &kExtState;
    if (std::strcmp(id, CLAP_EXT_LATENCY) == 0) return &kExtLatency;
    return nullptr;
}

void on_main_thread(const clap_plugin_t*) noexcept {}

uint32_t factory_get_plugin_count(const clap_plugin_factory_t*) noexcept { return 1; }

const clap_plugin_descriptor_t* factory_get_descriptor(const clap_plugin_factory_t*, uint32_t idx) noexcept {
    return (idx == 0) ? &kDescriptor : nullptr;
}

const clap_plugin_t* factory_create_plugin(const clap_plugin_factory_t*,
                                           const clap_host_t* host,
                                           const char* plugin_id) noexcept {
    if (!host || !plugin_id || std::strcmp(plugin_id, kDescriptor.id) != 0) return nullptr;
    auto* gp = new (std::nothrow) GainPlugin();
    if (!gp) return nullptr;
    gp->host = host;
    gp->plugin.desc = &kDescriptor;
    gp->plugin.plugin_data = gp;
    gp->plugin.init = &init_plugin;
    gp->plugin.destroy = &destroy_plugin;
    gp->plugin.activate = &activate_plugin;
    gp->plugin.deactivate = &deactivate_plugin;
    gp->plugin.start_processing = &start_processing;
    gp->plugin.stop_processing = &stop_processing;
    gp->plugin.reset = &reset_plugin;
    gp->plugin.process = &process_plugin;
    gp->plugin.get_extension = &get_extension;
    gp->plugin.on_main_thread = &on_main_thread;
    return &gp->plugin;
}

const clap_plugin_factory_t kFactory = {
    factory_get_plugin_count,
    factory_get_descriptor,
    factory_create_plugin,
};

bool entry_init(const char*) noexcept { return true; }
void entry_deinit() noexcept {}

const void* entry_get_factory(const char* factory_id) noexcept {
    if (factory_id && std::strcmp(factory_id, CLAP_PLUGIN_FACTORY_ID) == 0) {
        return &kFactory;
    }
    return nullptr;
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

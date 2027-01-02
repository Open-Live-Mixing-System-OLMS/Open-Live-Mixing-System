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

#ifndef OLMS_ENGINE_MIXER_ENGINE_HPP
#define OLMS_ENGINE_MIXER_ENGINE_HPP

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

#include <crill/seqlock_object.h>

#include "backend/audio_backend.hpp"
#include "control/console_state.hpp"
#include "dsp/bus_strip.hpp"
#include "dsp/channel_strip.hpp"
#include "dsp/insert_point.hpp"
#include "dsp/net_insert_guard.hpp"
#include "fx/stereo_fx_rack.hpp"
#include "graph/futex_worker.hpp"
#include "matrix/sparse_matrix.hpp"
#include "recorder/rf64_player.hpp"
#include "recorder/rf64_recorder.hpp"

namespace olms::control {
class ShmMeterBridge;
}

namespace olms::graph {

struct EngineConfig {
    uint32_t sample_rate{48000};
    uint32_t max_block{64};
    bool dual_core{true};
    int worker_core{3};
    int worker_fifo_prio{70};
    int io_core{0};
    bool passthrough_ch0{false};
    bool buses_active_default{true}; // true for full-load benchmarks, false per strict jack-routing initial state
    control::EngineMode initial_mode{control::EngineMode::SHOW};
    uint8_t initial_tier_channels{48};
    bool start_muted{false};
};

struct MeterSnapshot {
    uint64_t block_counter{0};
    uint64_t scene_generation{0};
    float ch_peak[48]{};
    float ch_gate_gr[48]{};
    float ch_comp_gr[48]{};
    float aux_peak[16]{};
    float grp_peak[16]{};
    float mtx_peak[8]{};
    float media_a_peak[2]{};
    float media_b_peak[2]{};
    float talkback_peak{0.0f};
    float main_l_peak{0.0f};
    float main_r_peak{0.0f};
    float master_l_peak{0.0f};
    float master_r_peak{0.0f};
    float master_lim_gr{1.0f};
    float monitor_l_peak{0.0f};
    float monitor_r_peak{0.0f};
    // Dormant ADR-014 internal telemetry (ShmMeterPayload ABI v1 remains unchanged)
    float ch_mon_peak[48]{};
    float talkback_b_peak{0.0f};
    float monitor_b_l_peak{0.0f};
    float monitor_b_r_peak{0.0f};
};

// Complete 48ch/48bus clean-room OLMS Gate 2.5 RT audio graph:
//   - Reorderable 6-permutation {Gate, EQ, Comp} strip behind fixed TPT SVF f64 HPF/LPF
//   - 25 canonical zero-cost coded insert points (insert-points.md)
//   - float64 AVX2 FMA SparseMatrix summing + INS-SUM-01/02 boundaries
//   - Stage-level PDC (0 cycles when all inserts report 0 latency)
class MixerEngine {
public:
    static constexpr uint32_t kNumChannels = 48;
    static constexpr uint32_t kNumAux = 16;
    static constexpr uint32_t kNumGroups = 16;
    static constexpr uint32_t kNumFx = 8;
    static constexpr uint32_t kNumMatrix = 8;
    static constexpr uint32_t kMaxBlock = 256;
    static constexpr uint32_t kMaxPdcDelaySamples = 512; // power of 2
    static constexpr uint32_t kDefaultVscRampSamples = 384; // 8 ms @ 48 kHz
    static constexpr uint32_t kSafetyMuteRampSamples = 240; // 5 ms @ 48 kHz

    MixerEngine() = default;
    ~MixerEngine();

    MixerEngine(const MixerEngine&) = delete;
    MixerEngine& operator=(const MixerEngine&) = delete;

    bool init(const EngineConfig& cfg) noexcept;
    bool start_workers() noexcept;
    void stop_workers() noexcept;

    bool start_recording(const std::string& path) noexcept;
    void stop_recording() noexcept;
    void set_recorder_checkpoint_ms(uint32_t ms) noexcept {
        recorder_.set_checkpoint_interval_ms(ms);
    }

    // Virtual Soundcheck (Core 0 RF64 playback + click-free 5-10 ms crossfade)
    bool open_vsc(const std::string& path, bool auto_heal = true) noexcept;
    void play_vsc() noexcept { vsc_player_.play(); }
    void pause_vsc() noexcept { vsc_player_.pause(); }
    void close_vsc() noexcept { vsc_player_.close(); }
    bool seek_vsc(uint64_t frame) noexcept { return vsc_player_.seek(frame); }
    bool is_recording() const noexcept { return recorder_.is_recording(); }
    bool vsc_is_open() const noexcept { return vsc_player_.is_open(); }
    bool vsc_is_playing() const noexcept { return vsc_player_.is_playing(); }
    uint64_t vsc_position_frame() const noexcept { return vsc_player_.position_frame(); }
    uint64_t vsc_total_frames() const noexcept { return vsc_player_.total_frames(); }
    uint32_t sample_rate() const noexcept { return cfg_.sample_rate; }
    void set_vsc_channel(uint32_t ch, bool playback) noexcept;
    void set_vsc_all(bool playback) noexcept;
    void set_vsc_ramp_samples(uint32_t samples) noexcept;

    // SHOW / CONFIG structural safety locks (system-rt.md §4)
    control::EngineMode mode() const noexcept {
        return mode_.load(std::memory_order_acquire);
    }
    void set_mode(control::EngineMode m) noexcept;
    control::ErrorCode set_tier_channels(uint8_t ch_tier) noexcept;
    control::ErrorCode set_bus_active(uint32_t bus_kind, uint32_t bus_idx, bool active) noexcept;
    control::ErrorCode reconfigure_sample_rate(uint32_t sample_rate) noexcept;
    uint8_t active_tier_channels() const noexcept { return active_tier_ch_.load(std::memory_order_relaxed); }
    uint32_t max_block() const noexcept { return cfg_.max_block; }

    // Canonical 25-point coded insert attach/detach API (insert-points.md §3 enforced).
    control::ErrorCode attach_mono_insert(dsp::InsertPointId id,
                                          uint32_t index,
                                          dsp::MonoInsertFn fn,
                                          void* ctx,
                                          uint32_t latency_samples = 0) noexcept;
    control::ErrorCode attach_stereo_insert(dsp::InsertPointId id,
                                            uint32_t index,
                                            dsp::StereoInsertFn fn,
                                            void* ctx,
                                            uint32_t latency_samples = 0) noexcept;
    control::ErrorCode attach_sum_enc(uint32_t src_idx,
                                      dsp::SumEncFn fn,
                                      void* ctx,
                                      uint32_t latency_samples = 0) noexcept;
    control::ErrorCode attach_sum_dec(uint32_t dst_idx,
                                      dsp::SumDecFn fn,
                                      void* ctx,
                                      uint32_t latency_samples = 0) noexcept;
    control::ErrorCode detach_insert(dsp::InsertPointId id, uint32_t index = 0) noexcept;

    // P3-01 DSP Farm network insert guard API (maps slots 0..7 to FX 1..8)
    void set_net_insert_enabled(uint32_t slot, bool enabled) noexcept {
        if (slot < kNumFx) net_inserts_[slot].enabled.store(enabled, std::memory_order_release);
    }
    void set_net_insert_health(uint32_t slot, bool primary_ok, bool standby_ok) noexcept {
        if (slot < kNumFx) {
            net_inserts_[slot].primary_healthy.store(primary_ok, std::memory_order_release);
            net_inserts_[slot].standby_healthy.store(standby_ok, std::memory_order_release);
        }
    }
    uint8_t net_insert_route(uint32_t slot) const noexcept {
        return (slot < kNumFx) ? net_inserts_[slot].active_route.load(std::memory_order_relaxed) : 0u;
    }
    uint32_t net_insert_fallback_events(uint32_t slot) const noexcept {
        return (slot < kNumFx) ? net_inserts_[slot].fallback_events.load(std::memory_order_relaxed) : 0u;
    }

    // Dormant ADR-014 FOH/MON Split & latency metadata helpers
    void clone_foh_to_mon(uint32_t ch) noexcept;
    void clone_all_foh_to_mon() noexcept;
    uint32_t get_insert_latency_samples(dsp::InsertPointId id, uint32_t index) const noexcept;
    bool channel_has_active_aux_send(uint32_t ch) const noexcept;
    bool is_channel_aux_unprotected(uint32_t ch) const noexcept;
    uint64_t mon_split_mask_rt() const noexcept { return mon_split_mask_rt_; }
    uint64_t mon_active_mask_rt() const noexcept { return mon_active_mask_rt_; }

    bool is_main_stage_pdc_active() const noexcept { return stage_main_pdc_active_; }
    uint32_t main_stage_max_latency() const noexcept { return main_stage_max_lat_; }
    uint32_t mtx_stage_max_latency() const noexcept { return mtx_stage_max_lat_; }

    // Graceful click-free output fade to digital silence for SIGTERM teardown (< 2 s).
    void request_graceful_mute() noexcept {
        graceful_mute_req_.store(true, std::memory_order_release);
    }
    bool is_output_silenced() const noexcept {
        return output_silenced_.load(std::memory_order_acquire);
    }

    // Off-RT atomic scene staging & commit (12 VCA, 12 MG, Stereo Link, StripOrder, PanLaw, Matrix sends)
    control::ConsoleScene& stage_scene() noexcept { return scene_staging_.staging(); }
    uint64_t commit_scene(bool apply_matrix_gains = true) noexcept {
        return scene_staging_.commit(apply_matrix_gains);
    }
    uint64_t committed_scene_generation() const noexcept {
        return scene_staging_.committed_generation();
    }

    // Full Gate 2.5 RT block entry (strictly zero allocation).
    void process_block(const backend::ProcessBuffers& bufs, uint32_t nframes) noexcept;

    // Gate 1 compatibility overload (maps inputs -> ch_in, out_l/out_r -> master_out).
    void process_block(const float* const* inputs,
                       float* out_l,
                       float* out_r,
                       uint32_t nframes) noexcept;

    bool try_read_meters(MeterSnapshot& out) const noexcept { return meters_.try_load(out); }
    void set_shm_meter_bridge(control::ShmMeterBridge* bridge) noexcept { shm_meter_bridge_ = bridge; }
    void set_xrun_count(uint64_t n) noexcept { xrun_count_.store(n, std::memory_order_relaxed); }
    void set_cpu_load_pct(float pct) noexcept { cpu_load_pct_.store(pct, std::memory_order_relaxed); }
    void set_sandbox_fault_mask(uint32_t mask) noexcept { sandbox_fault_mask_.store(mask, std::memory_order_relaxed); }
    void set_cb_max_us_window(float us) noexcept { cb_max_us_window_.store(us, std::memory_order_relaxed); }
    void set_cb_spike_count(uint64_t n) noexcept { cb_spike_count_.store(n, std::memory_order_relaxed); }
    void set_sandbox_telemetry(uint32_t mask, uint64_t faults, uint64_t restarts) noexcept {
        sandbox_fault_mask_.store(mask, std::memory_order_relaxed);
        sandbox_fault_count_.store(faults, std::memory_order_relaxed);
        sandbox_restart_count_.store(restarts, std::memory_order_relaxed);
    }
    uint64_t xrun_count() const noexcept { return xrun_count_.load(std::memory_order_relaxed); }
    float cpu_load_pct() const noexcept { return cpu_load_pct_.load(std::memory_order_relaxed); }
    uint32_t sandbox_fault_mask() const noexcept { return sandbox_fault_mask_.load(std::memory_order_relaxed); }
    float cb_max_us_window() const noexcept { return cb_max_us_window_.load(std::memory_order_relaxed); }
    uint64_t cb_spike_count() const noexcept { return cb_spike_count_.load(std::memory_order_relaxed); }
    uint64_t sandbox_fault_count() const noexcept { return sandbox_fault_count_.load(std::memory_order_relaxed); }
    uint64_t sandbox_restart_count() const noexcept { return sandbox_restart_count_.load(std::memory_order_relaxed); }
    uint64_t recorder_dropped_blocks() const noexcept { return recorder_.dropped_blocks(); }
    uint64_t recorder_frames_written() const noexcept { return recorder_.frames_written(); }
    uint64_t vsc_underrun_blocks() const noexcept { return vsc_player_.underrun_blocks(); }
    bool vsc_eof() const noexcept { return vsc_player_.eof_reached(); }
    int io_core_actual() const noexcept { return recorder_.io_core_actual(); }
    WorkerInfo worker_info() const noexcept { return worker_.worker_info(); }
    size_t matrix_send_count() const noexcept { return matrix_.send_count(); }
    size_t logical_send_count() const noexcept { return logical_sends_; }

    // Accessors for targeted unit tests
    dsp::ChannelStrip& strip(uint32_t ch) noexcept { return strips_[ch]; }
    dsp::ChannelStrip& mon_strip(uint32_t ch) noexcept { return mon_strips_[ch]; }
    dsp::BusStrip& aux_strip(uint32_t i) noexcept { return aux_strips_[i]; }
    dsp::BusStrip& grp_strip(uint32_t i) noexcept { return grp_strips_[i]; }
    dsp::BusStrip& mtx_strip(uint32_t i) noexcept { return mtx_strips_[i]; }
    dsp::BusStrip& main_strip() noexcept { return main_strip_; }
    dsp::BusStrip& master_strip() noexcept { return master_strip_; }
    dsp::BusStrip& media_a_strip() noexcept { return media_a_strip_; }
    dsp::BusStrip& media_b_strip() noexcept { return media_b_strip_; }
    dsp::BusStrip& talkback_strip() noexcept { return talkback_strip_; }
    dsp::BusStrip& talkback_b_strip() noexcept { return talkback_b_strip_; }
    dsp::BusStrip& monitor_strip() noexcept { return monitor_strip_; }
    dsp::BusStrip& monitor_b_strip() noexcept { return monitor_b_strip_; }
    matrix::SparseMatrix& matrix() noexcept { return matrix_; }
    fx::StereoFxRack& fx_rack() noexcept { return fx_rack_; }

private:
    struct FixedDelayLine {
        static constexpr uint32_t kMask = kMaxPdcDelaySamples - 1;
        alignas(64) float ring[kMaxPdcDelaySamples]{};
        uint32_t write_pos{0};
        uint32_t delay_samples{0};

        void set_delay(uint32_t d) noexcept {
            const uint32_t clamped = (d < kMaxPdcDelaySamples) ? d : (kMaxPdcDelaySamples - 1);
            if (clamped != delay_samples) {
                delay_samples = clamped;
                write_pos = 0;
                std::memset(ring, 0, sizeof(ring));
            }
        }

        void process(const float* in, float* out, uint32_t nframes) noexcept {
            if (delay_samples == 0) {
                if (out != in) std::memcpy(out, in, sizeof(float) * nframes);
                return;
            }
            uint32_t wp = write_pos;
            const uint32_t d = delay_samples;
            for (uint32_t i = 0; i < nframes; ++i) {
                ring[wp] = in[i];
                out[i] = ring[(wp - d) & kMask];
                wp = (wp + 1) & kMask;
            }
            write_pos = wp;
        }
    };

    static void worker_stage1(void* ctx, uint32_t nframes) noexcept;
    static void worker_stage2(void* ctx, uint32_t nframes) noexcept;
    void run_stage1_range(uint32_t pair_begin, uint32_t pair_end, uint32_t nframes) noexcept;
    void run_system_inputs(uint32_t nframes) noexcept;
    void run_fx_range(uint32_t begin, uint32_t end, uint32_t nframes) noexcept;
    void apply_scene_rt(const control::ConsoleScene& sc) noexcept;
    void mix_vsc_input(uint32_t ch, const float* live, float* dst, uint32_t nframes) noexcept;
    void update_output_safety_ramp(float target, uint32_t nframes) noexcept;
    void recompute_stage_pdc() noexcept;
    control::ErrorCode check_latency_policy(dsp::InsertPointId id,
                                            uint32_t index,
                                            uint32_t latency_samples) const noexcept;
    void run_split_xfade_channel(uint32_t ch, const float* foh_aux_src, uint32_t nframes) noexcept;
    void update_fx_mon_main_mask() noexcept;
    void recompute_sc_masks() noexcept;
    const float* resolve_sc_ptr(uint8_t source, control::ScTapMode tap) const noexcept;
    void prepare_sc_pre_taps(const backend::ProcessBuffers& bufs, uint32_t nframes) noexcept;
    void capture_sc_post_taps(uint32_t nframes) noexcept;
    void apply_fx_tempo_rt(const control::ConsoleScene& sc) noexcept;

    EngineConfig cfg_{};
    size_t logical_sends_{0};
    uint64_t block_counter_{0};
    uint64_t active_scene_gen_{0};
    bool initialized_{false};

    const backend::ProcessBuffers* cur_bufs_{nullptr};

    // Control plane state
    control::SceneStaging scene_staging_{};
    uint32_t ch_stereo_link_rt_{0};
    uint8_t aux_stereo_link_rt_{0};
    std::atomic<control::EngineMode> mode_{control::EngineMode::SHOW};
    std::atomic<uint8_t> active_tier_ch_{48};
    std::atomic<bool> graceful_mute_req_{false};
    std::atomic<bool> output_silenced_{false};
    float safety_cur_{1.0f};
    float safety_tgt_{1.0f};
    float safety_step_{0.0f};
    uint32_t safety_rem_{0};
    float safety_buf_[kMaxBlock]{};

    // Virtual Soundcheck per-channel crossfade state
    std::atomic<uint32_t> vsc_ramp_samples_{kDefaultVscRampSamples};
    float vsc_cur_[kNumChannels]{};
    float vsc_tgt_[kNumChannels]{};
    float vsc_step_[kNumChannels]{};
    uint32_t vsc_rem_[kNumChannels]{};

    // Dormant ADR-014 FOH/MON Split & Dual-Desk RT state (0% CPU when unused)
    uint64_t mon_split_mask_rt_{0};
    uint64_t mon_active_mask_rt_{0}; // stays set during 5-10 ms fade-out
    float split_xfade_cur_[kNumChannels]{};
    float split_xfade_tgt_[kNumChannels]{};
    float split_xfade_step_[kNumChannels]{};
    uint32_t split_xfade_rem_[kNumChannels]{};
    control::AuxTapPoint aux_tap_rt_[kNumChannels]{};
    control::SlaveTapPoint slave_tap_rt_[kNumChannels]{};
    control::StripDspConfig prev_foh_dsp_[kNumChannels]{};
    control::MonChannelConfig prev_mon_cfg_[kNumChannels]{};
    std::atomic<uint64_t> pending_mon_clone_mask_{0};
    control::ConsoleMode console_mode_rt_{control::ConsoleMode::SingleEngineer};
    uint8_t fx_mon_mask_rt_{0};
    uint16_t aux_mon_mask_rt_{0xFFFFu};
    bool monitor_b_active_rt_{false};
    bool talkback_b_active_rt_{false};
    bool intercom_foh_to_mon_rt_{false};
    bool intercom_mon_to_foh_rt_{false};

    // Block 3 Sidechain & Tempo Sync RT state (0% CPU when unused)
    control::GateSidechainConfig prev_foh_gate_sc_[kNumChannels]{};
    control::CompSidechainConfig prev_foh_comp_sc_[kNumChannels]{};
    control::FxTempoConfig prev_fx_delay_cfg_{};
    float prev_global_bpm_{120.0f};
    uint64_t sc_pre_ch_mask_{0};
    uint8_t sc_pre_media_mask_{0};
    uint64_t sc_post_ch_mask_{0};
    uint16_t sc_post_aux_mask_{0};
    uint16_t sc_post_grp_mask_{0};
    uint8_t sc_post_fx_mask_{0};
    uint8_t sc_post_media_mask_{0};
    uint64_t pre_vsc_mixed_mask_{0};
    bool sc_any_post_active_{false};
    bool sc_any_listen_active_{false};
    bool sc_any_xfading_{false};

    // DSP objects (all pre-allocated off-RT)
    alignas(64) std::array<dsp::ChannelStrip, kNumChannels> strips_{};
    alignas(64) std::array<dsp::ChannelStrip, kNumChannels> mon_strips_{};
    alignas(64) std::array<dsp::BusStrip, kNumAux> aux_strips_{};
    alignas(64) std::array<dsp::BusStrip, kNumGroups> grp_strips_{};
    alignas(64) std::array<dsp::BusStrip, kNumMatrix> mtx_strips_{};
    dsp::BusStrip main_strip_{};
    dsp::BusStrip master_strip_{};
    dsp::BusStrip media_a_strip_{};
    dsp::BusStrip media_b_strip_{};
    dsp::BusStrip talkback_strip_{};
    dsp::BusStrip talkback_b_strip_{};
    dsp::BusStrip monitor_strip_{};
    dsp::BusStrip monitor_b_strip_{};

    std::array<dsp::StereoInsertSlot, kNumFx> fx_pre_insert_{};
    std::array<dsp::StereoInsertSlot, kNumFx> fx_post_insert_{};
    std::array<dsp::NetInsertGuard, kNumFx> net_inserts_{};

    // Stage-level PDC state (0 cycles when inactive)
    bool stage_main_pdc_active_{false};
    bool stage_mtx_pdc_active_{false};
    uint32_t main_stage_max_lat_{0};
    uint32_t mtx_stage_max_lat_{0};
    std::array<FixedDelayLine, kNumChannels> pdc_ch_{};
    std::array<FixedDelayLine, kNumGroups * 2> pdc_grp_{};
    std::array<FixedDelayLine, 2> pdc_media_a_{};
    std::array<FixedDelayLine, 2> pdc_media_b_{};
    std::array<FixedDelayLine, kNumMatrix * 2> pdc_mtx_{};

    matrix::SparseMatrix matrix_{};
    fx::StereoFxRack fx_rack_{};
    recorder::Rf64Recorder recorder_{};
    recorder::Rf64Player vsc_player_{};
    FutexWorker worker_{};
    alignas(64) crill::seqlock_object<MeterSnapshot> meters_{};
    control::ShmMeterBridge* shm_meter_bridge_{nullptr};
    std::atomic<uint64_t> xrun_count_{0};
    std::atomic<float> cpu_load_pct_{0.0f};
    std::atomic<uint32_t> sandbox_fault_mask_{0};
    std::atomic<float> cb_max_us_window_{0.0f};
    std::atomic<uint64_t> cb_spike_count_{0};
    std::atomic<uint64_t> sandbox_fault_count_{0};
    std::atomic<uint64_t> sandbox_restart_count_{0};

    // Pre-allocated, cache-line-aligned audio buffers (zero runtime alloc)
    alignas(64) float vsc_buf_[kNumChannels][kMaxBlock]{};
    alignas(64) float ch_mix_in_[kNumChannels][kMaxBlock]{};
    alignas(64) float ch_pre_[kNumChannels][kMaxBlock]{};
    alignas(64) float ch_pre_ins_[kNumChannels][kMaxBlock]{};
    alignas(64) float ch_post_[kNumChannels][kMaxBlock]{};
    alignas(64) float ch_post_pdc_[kNumChannels][kMaxBlock]{};
    alignas(64) float ch_mon_pre_[kNumChannels][kMaxBlock]{};
    alignas(64) float ch_mon_post_[kNumChannels][kMaxBlock]{};
    alignas(64) float ch_aux_blend_[kNumChannels][kMaxBlock]{};
    alignas(64) float media_a_post_[2][kMaxBlock]{};
    alignas(64) float media_a_pdc_[2][kMaxBlock]{};
    alignas(64) float media_b_post_[2][kMaxBlock]{};
    alignas(64) float media_b_pdc_[2][kMaxBlock]{};
    alignas(64) float talkback_post_[kMaxBlock]{};
    alignas(64) float talkback_b_post_[kMaxBlock]{};
    alignas(64) float aux_in_[kNumAux][kMaxBlock]{};
    alignas(64) float aux_post_[kNumAux][kMaxBlock]{};
    alignas(64) float grp_in_[kNumGroups * 2][kMaxBlock]{};
    alignas(64) float grp_post_[kNumGroups * 2][kMaxBlock]{};
    alignas(64) float grp_post_pdc_[kNumGroups * 2][kMaxBlock]{};
    alignas(64) float fx_in_[kNumFx * 2][kMaxBlock]{};
    alignas(64) float fx_out_[kNumFx * 2][kMaxBlock]{};
    alignas(64) float mtx_in_[kNumMatrix * 2][kMaxBlock]{};
    alignas(64) float mtx_post_[kNumMatrix * 2][kMaxBlock]{};
    alignas(64) float main_in_[2][kMaxBlock]{};
    alignas(64) float main_post_[2][kMaxBlock]{};
    alignas(64) float master_post_[2][kMaxBlock]{};
    alignas(64) float mon_in_[2][kMaxBlock]{};
    alignas(64) float mon_post_[2][kMaxBlock]{};
    alignas(64) float mon_b_in_[2][kMaxBlock]{};
    alignas(64) float mon_b_post_[2][kMaxBlock]{};
    alignas(64) float silence_buf_[kMaxBlock]{};

    // Pre-allocated Block 3 Sidechain detector & Key Listen buffers (zero runtime alloc)
    alignas(64) float sc_pre_ch_[kNumChannels][kMaxBlock]{};
    alignas(64) float sc_pre_media_[2][kMaxBlock]{};
    alignas(64) float sc_prev_ch_[kNumChannels][kMaxBlock]{};
    alignas(64) float sc_prev_aux_[kNumAux][kMaxBlock]{};
    alignas(64) float sc_prev_grp_[kNumGroups][kMaxBlock]{};
    alignas(64) float sc_prev_fx_[kNumFx][kMaxBlock]{};
    alignas(64) float sc_prev_media_[2][kMaxBlock]{};
    alignas(64) float ch_sc_listen_[kNumChannels][kMaxBlock]{};
    alignas(64) float ch_mon_sc_listen_[kNumChannels][kMaxBlock]{};

    const float* matrix_src_ptrs_[matrix::layout::kNumSrc]{};
    const float* matrix_src_ptrs_aux_[matrix::layout::kNumSrc]{};
    const float* matrix_src_ptrs_foh_aux_[matrix::layout::kNumSrc]{};
    const float* matrix_src_ptrs_fx_mon_[matrix::layout::kNumSrc]{};
    const float* matrix_src_ptrs_main_[matrix::layout::kNumSrc]{};
    float* matrix_dst_ptrs_[matrix::layout::kNumDst]{};
};

} // namespace olms::graph

#endif // OLMS_ENGINE_MIXER_ENGINE_HPP

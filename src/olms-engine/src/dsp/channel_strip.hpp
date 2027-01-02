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

#ifndef OLMS_ENGINE_CHANNEL_STRIP_HPP
#define OLMS_ENGINE_CHANNEL_STRIP_HPP

#include <cstdint>

#include "control/console_state.hpp"
#include "dsp/insert_point.hpp"
#include "dsp/tpt_svf.hpp"

#include <lsp-plug.in/dsp-units/dynamics/Compressor.h>
#include <lsp-plug.in/dsp-units/dynamics/Gate.h>

namespace olms::dsp {

// Zero-latency mono channel strip with reorderable DSP topology & 6 coded inserts:
//   INS-CH-01 -> Trim*Polarity -> Fixed HPF/LPF (TPT SVF f64) -> INS-CH-02
//   -> Slot 1 -> INS-CH-03 -> Slot 2 -> INS-CH-04 -> Slot 3 (6 perms of {Gate,EQ,Comp})
//   -> Order-Swap Anti-Click Envelope -> INS-CH-05 -> Pre-Fader Tap
//   -> Smoothed Fader (with VCA/MG folded in) -> INS-CH-06 -> Post-Fader Tap.
class ChannelStrip {
public:
    static constexpr uint32_t kMaxBlock = 256;
    static constexpr uint32_t kEqBands = TptSvfEq8::kNumBands;
    static constexpr uint32_t kNumInserts = 6;
    static constexpr uint32_t kDefaultRampSamples = 240; // 5 ms @ 48 kHz
    static constexpr uint32_t kDefaultOrderHalfSamples = 120; // 2.5 ms out + 2.5 ms in = 5 ms

    bool init(double sample_rate) noexcept;
    void destroy() noexcept;

    // Legacy single-output RT processing (post-fader).
    void process(const float* in, float* out, uint32_t nframes) noexcept;

    // Full pre-fader + post-fader mono processing (strictly zero-alloc RT path).
    // Optional out_pre_insert captures a strictly 0-latency tap before the earliest
    // non-zero-latency insert slot (zero cost when nullptr).
    // Optional external sidechain detector inputs & Key Listen output (zero cost when nullptr).
    struct SidechainInputs {
        const float* gate_cur{nullptr};
        const float* gate_prev{nullptr};
        const float* comp_cur{nullptr};
        const float* comp_prev{nullptr};
        float* out_listen{nullptr};
    };

    void process_pre_post(const float* in,
                          float* out_pre,
                          float* out_post,
                          uint32_t nframes,
                          float* out_pre_insert = nullptr,
                          float* out_slave_tap = nullptr,
                          bool slave_tap_post_inst_fx = false,
                          const SidechainInputs* sc_in = nullptr) noexcept;

    // Stereo-linked pair processing: L/R share max(|L|, |R|) sidechain detector
    // for both Gate and Compressor while keeping independent EQ/HPF/LPF and fader ramps.
    static void process_stereo_linked(ChannelStrip& left,
                                      ChannelStrip& right,
                                      const float* in_l,
                                      const float* in_r,
                                      float* pre_l,
                                      float* pre_r,
                                      float* post_l,
                                      float* post_r,
                                      uint32_t nframes,
                                      float* pre_ins_l = nullptr,
                                      float* pre_ins_r = nullptr,
                                      float* slave_tap_l = nullptr,
                                      float* slave_tap_r = nullptr,
                                      bool slave_tap_post_inst_fx_l = false,
                                      bool slave_tap_post_inst_fx_r = false,
                                      const SidechainInputs* sc_in = nullptr) noexcept;

    static constexpr size_t latency_samples() noexcept { return 0; }

    // Off-RT / RT-safe parameter configuration (EQ / HPF-LPF / Gate / Compressor).
    void set_eq_band(uint32_t band,
                     const EqBandParams& params,
                     uint32_t smooth_samples = kDefaultRampSamples) noexcept;
    void set_hpf_lpf(const control::HpfLpfConfig& cfg,
                     uint32_t smooth_samples = kDefaultRampSamples) noexcept;
    void set_gate(float open_db, float close_db, float reduction_db,
                  float attack_ms, float hold_ms, float release_ms) noexcept;
    void set_comp(float thresh_db, float knee_db, float ratio,
                  float attack_ms, float release_ms, float hold_ms) noexcept;
    void set_gate_sidechain(const control::GateSidechainConfig& cfg,
                            uint32_t smooth_samples = kDefaultRampSamples) noexcept;
    void set_comp_sidechain(const control::CompSidechainConfig& cfg,
                            uint32_t smooth_samples = kDefaultRampSamples) noexcept;

    const control::GateSidechainConfig& gate_sidechain() const noexcept { return gate_sc_; }
    const control::CompSidechainConfig& comp_sidechain() const noexcept { return comp_sc_; }
    bool gate_sc_xfading() const noexcept { return gate_sc_xfade_.rem > 0; }
    bool comp_sc_xfading() const noexcept { return comp_sc_xfade_.rem > 0; }
    uint8_t gate_sc_prev_source() const noexcept { return gate_sc_prev_src_; }
    uint8_t comp_sc_prev_source() const noexcept { return comp_sc_prev_src_; }
    control::ScTapMode gate_sc_prev_tap() const noexcept { return gate_sc_prev_tap_; }
    control::ScTapMode comp_sc_prev_tap() const noexcept { return comp_sc_prev_tap_; }
    bool sc_listen_active() const noexcept {
        return gate_sc_.listen || comp_sc_.listen || listen_ramp_.rem > 0 || listen_ramp_.cur > 0.0f;
    }
    bool gate_sc_any_active() const noexcept {
        return gate_sc_.source != control::kScSrcInternal ||
               gate_sc_xfade_.rem > 0 ||
               gate_sc_.filter_mode != control::ScFilterMode::Off ||
               gate_sc_svf_.is_smoothing() ||
               gate_sc_.listen ||
               gate_sc_.duck ||
               listen_ramp_.rem > 0;
    }
    bool comp_sc_any_active() const noexcept {
        return comp_sc_.source != control::kScSrcInternal ||
               comp_sc_xfade_.rem > 0 ||
               comp_sc_.filter_mode != control::ScFilterMode::Off ||
               comp_sc_svf_.is_smoothing() ||
               comp_sc_.listen ||
               comp_min_gr_ > 0.0f ||
               listen_ramp_.rem > 0;
    }

    // Reorderable {Gate, EQ, Comp} topology (click-free 5 ms live SHOW MODE swap).
    void set_order(control::StripOrder order) noexcept;
    control::StripOrder active_order() const noexcept { return active_order_; }
    control::StripOrder target_order() const noexcept { return target_order_; }

    // Zero-cost coded insert slots (0..5 = INS-CH-01..06 or INS-MON-CH-01..06).
    MonoInsertSlot& insert_slot(uint32_t idx) noexcept { return ins_ch_[idx]; }
    const MonoInsertSlot& insert_slot(uint32_t idx) const noexcept { return ins_ch_[idx]; }
    uint32_t total_insert_latency() const noexcept {
        uint32_t total = 0;
        for (uint32_t i = 0; i < kNumInserts; ++i) {
            if (ins_ch_[i].is_active()) total += ins_ch_[i].latency_samples;
        }
        return total;
    }

    // Wait-free, zero-alloc DSP clone for ADR-014 Clone FOH -> MON.
    void clone_dsp_from(const ChannelStrip& src, uint32_t smooth_samples = 0) noexcept;

    // RT-safe smoothed target updates (click-free linear ramps).
    void set_gain(float linear_gain, uint32_t ramp_samples = kDefaultRampSamples) noexcept;
    void set_trim(float linear_trim, uint32_t ramp_samples = kDefaultRampSamples) noexcept;
    void set_polarity_invert(bool invert) noexcept { polarity_ = invert ? -1.0f : 1.0f; }
    void set_mute(bool muted, uint32_t ramp_samples = kDefaultRampSamples) noexcept;
    void set_pan(float pan, uint32_t ramp_samples = kDefaultRampSamples) noexcept;
    void set_pan_law(control::PanLaw law) noexcept;
    void set_solo(bool pfl, bool afl) noexcept {
        solo_pfl_ = pfl;
        solo_afl_ = afl;
    }

    // Atomic scene-commit helper applying all strip gain & topology targets synchronously.
    void apply_targets(float trim_linear,
                       bool polarity_invert,
                       float effective_post_gain,
                       float pan,
                       bool solo_pfl,
                       bool solo_afl,
                       control::StripOrder order,
                       const control::HpfLpfConfig& hpf_lpf,
                       control::PanLaw pan_law,
                       uint32_t ramp_samples) noexcept;

    float current_gain() const noexcept { return fader_cur_; }
    float target_gain() const noexcept { return fader_tgt_; }
    float current_trim() const noexcept { return trim_cur_; }
    float polarity() const noexcept { return polarity_; }
    float pan() const noexcept { return pan_cur_; }
    control::PanLaw pan_law() const noexcept { return pan_law_; }
    float pan_l() const noexcept { return pan_l_; }
    float pan_r() const noexcept { return pan_r_; }
    bool is_muted() const noexcept { return muted_; }
    bool solo_pfl() const noexcept { return solo_pfl_; }
    bool solo_afl() const noexcept { return solo_afl_; }

    float peak_level() const noexcept { return peak_; }
    float pre_peak_level() const noexcept { return pre_peak_; }
    float rms_level() const noexcept { return rms_; }
    float gate_gr() const noexcept { return gate_gr_; }
    float comp_gr() const noexcept { return comp_gr_; }

private:
    enum class OrderSwapPhase : uint8_t {
        Idle = 0,
        FadeOut = 1,
        FadeIn = 2,
    };

    struct RampState {
        float cur{1.0f};
        float tgt{1.0f};
        float step{0.0f};
        uint32_t rem{0};

        void set(float target, uint32_t samples) noexcept {
            if (samples == 0) {
                cur = target;
                tgt = target;
                step = 0.0f;
                rem = 0;
                return;
            }
            if (target == tgt && rem > 0) {
                return;
            }
            if (target == cur && rem == 0) {
                tgt = target;
                step = 0.0f;
                return;
            }
            tgt = target;
            step = (target - cur) / static_cast<float>(samples);
            rem = samples;
        }

        inline float next() noexcept {
            if (rem == 0) {
                return cur;
            }
            cur += step;
            --rem;
            if (rem == 0) {
                cur = tgt;
                step = 0.0f;
            }
            return cur;
        }
    };

    void update_pan_gains() noexcept;
    void apply_order_swap_env(float* buf_l, float* buf_r, uint32_t nframes) noexcept;
    void build_sc_detector(float* dst,
                           const float* self_sig,
                           const float* ext_cur,
                           const float* ext_prev,
                           RampState& xfade,
                           uint32_t nframes) noexcept;
    void capture_key_listen(float* dst_listen,
                            const float* sig,
                            bool& listen_written,
                            uint32_t nframes) noexcept;
    void advance_listen_ramp_if_unused(bool listen_written, uint32_t nframes) noexcept;

    lsp::dspu::Gate gate_;
    TptSvfHpfLpf hpf_lpf_{};
    TptSvfEq8 eq_{};
    lsp::dspu::Compressor comp_;
    TptSvfSection gate_sc_svf_{};
    TptSvfSection comp_sc_svf_{};

    struct GateParams {
        float open_db{-42.0f};
        float close_db{-48.0f};
        float reduction_db{-24.0f};
        float attack_ms{1.5f};
        float hold_ms{25.0f};
        float release_ms{120.0f};
    };
    struct CompParams {
        float thresh_db{-18.0f};
        float knee_db{6.0f};
        float ratio{3.0f};
        float attack_ms{5.0f};
        float release_ms{80.0f};
        float hold_ms{0.0f};
    };

    EqBandParams eq_params_[kEqBands]{};
    GateParams gate_params_{};
    CompParams comp_params_{};

    MonoInsertSlot ins_ch_[kNumInserts]{};
    control::HpfLpfConfig cur_hpf_lpf_{};
    control::GateSidechainConfig gate_sc_{};
    control::CompSidechainConfig comp_sc_{};
    uint8_t gate_sc_prev_src_{control::kScSrcInternal};
    uint8_t comp_sc_prev_src_{control::kScSrcInternal};
    control::ScTapMode gate_sc_prev_tap_{control::ScTapMode::PreDsp};
    control::ScTapMode comp_sc_prev_tap_{control::ScTapMode::PreDsp};
    RampState gate_sc_xfade_{1.0f, 1.0f, 0.0f, 0};
    RampState comp_sc_xfade_{1.0f, 1.0f, 0.0f, 0};
    RampState listen_ramp_{0.0f, 0.0f, 0.0f, 0};
    float comp_min_gr_{0.0f};

    control::StripOrder active_order_{control::StripOrder::GEC};
    control::StripOrder target_order_{control::StripOrder::GEC};
    OrderSwapPhase order_phase_{OrderSwapPhase::Idle};
    float order_env_{1.0f};
    float order_step_{0.0f};
    uint32_t order_rem_{0};
    uint32_t order_half_samples_{kDefaultOrderHalfSamples};

    RampState trim_ramp_{};
    RampState fader_ramp_{};
    RampState pan_ramp_{};

    float trim_cur_{1.0f};
    float fader_cur_{1.0f};
    float fader_tgt_{1.0f};
    float pan_cur_{0.0f};
    control::PanLaw pan_law_{control::PanLaw::Neg4_5dB};
    float pan_l_{0.59460356f};
    float pan_r_{0.59460356f};
    float polarity_{1.0f};
    float last_unmuted_gain_{1.0f};
    bool muted_{false};
    bool solo_pfl_{false};
    bool solo_afl_{false};

    float peak_{0.0f};
    float pre_peak_{0.0f};
    float rms_{0.0f};
    float gate_gr_{1.0f};
    float comp_gr_{1.0f};

    alignas(64) float scratch_a_[kMaxBlock]{};
    alignas(64) float gr_buf_[kMaxBlock]{};
    alignas(64) float env_buf_[kMaxBlock]{};
    alignas(64) float sc_buf_[kMaxBlock]{};
};

} // namespace olms::dsp

#endif // OLMS_ENGINE_CHANNEL_STRIP_HPP

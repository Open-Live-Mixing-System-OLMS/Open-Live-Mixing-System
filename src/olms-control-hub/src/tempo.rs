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

//! Authoritative Core 0 Tap Tempo & External Clock Sync manager.
//!
//! Guarantees loss-of-clock BPM freeze (never resets to 0 or 120 BPM) and
//! debounced tap-tempo tracking for manual UI, MIDI Note/CC, USB HID pedals,
//! OSC, MIDI Clock (0xF8), and optional Ableton Link.

use std::collections::VecDeque;
use std::sync::{Arc, RwLock};
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

pub const MIN_BPM: f32 = 30.0;
pub const MAX_BPM: f32 = 300.0;
pub const DEFAULT_BPM: f32 = 120.0;
pub const TAP_DEBOUNCE_MS: u64 = 150;
pub const TAP_RESET_GAP_MS: u64 = 2500;
pub const CLOCK_TIMEOUT_MS: u64 = 1500;
pub const CLOCK_DEADBAND_BPM: f32 = 0.15;
pub const NUM_FX_SLOTS: usize = 8;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum TempoSource {
    Manual,
    MidiClock,
    Osc,
    Link,
}

impl TempoSource {
    pub fn parse(s: &str) -> Option<Self> {
        match s.trim().to_ascii_lowercase().as_str() {
            "manual" => Some(Self::Manual),
            "midi_clock" | "midiclock" | "midi" => Some(Self::MidiClock),
            "osc" => Some(Self::Osc),
            "link" | "ableton_link" => Some(Self::Link),
            _ => None,
        }
    }

    pub fn is_external_clock(self) -> bool {
        matches!(self, Self::MidiClock | Self::Link)
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct FxTempoState {
    pub slot: u8, // 0-based (0..7)
    pub enabled: bool,
    pub subdivision: u8, // 0=1/4, 1=1/8d, 2=1/8, 3=1/16, 4=1/4t
    pub delay_ms: f32,
    pub feedback: f32,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct TempoState {
    pub bpm: f32,
    pub source: TempoSource,
    pub clock_locked: bool,
    pub clock_lost: bool,
    pub last_valid_bpm: f32,
    pub link_available: bool,
    pub fx_sync: Vec<FxTempoState>,
}

struct Inner {
    bpm: f32,
    last_valid_bpm: f32,
    source: TempoSource,
    clock_locked: bool,
    clock_lost: bool,
    last_clock_ms: u64,
    last_tap_ms: Option<u64>,
    tap_intervals_ms: VecDeque<u64>,
    link_available: bool,
    fx_sync: [FxTempoState; NUM_FX_SLOTS],
}

impl Inner {
    fn snapshot(&self) -> TempoState {
        TempoState {
            bpm: self.bpm,
            source: self.source,
            clock_locked: self.clock_locked,
            clock_lost: self.clock_lost,
            last_valid_bpm: self.last_valid_bpm,
            link_available: self.link_available,
            fx_sync: self.fx_sync.to_vec(),
        }
    }
}

#[derive(Clone)]
pub struct TempoManager {
    inner: Arc<RwLock<Inner>>,
}

impl TempoManager {
    pub fn new(link_available: bool) -> Self {
        let fx_sync = std::array::from_fn(|i| FxTempoState {
            slot: i as u8,
            enabled: false,
            subdivision: 0,
            delay_ms: 250.0,
            feedback: 0.35,
        });
        Self {
            inner: Arc::new(RwLock::new(Inner {
                bpm: DEFAULT_BPM,
                last_valid_bpm: DEFAULT_BPM,
                source: TempoSource::Manual,
                clock_locked: false,
                clock_lost: false,
                last_clock_ms: 0,
                last_tap_ms: None,
                tap_intervals_ms: VecDeque::with_capacity(4),
                link_available,
                fx_sync,
            })),
        }
    }

    pub fn now_ms() -> u64 {
        SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_millis() as u64)
            .unwrap_or(0)
    }

    pub fn state(&self) -> TempoState {
        self.inner.read().unwrap().snapshot()
    }

    /// Records a tap trigger at `now_ms`. Rejects mechanical bounce (< 150 ms)
    /// and resets history after > 2.5 s inactivity.
    /// Returns `(Option<new_bpm>, current_state)`.
    pub fn record_tap(&self, now_ms: u64) -> (Option<f32>, TempoState) {
        let mut g = self.inner.write().unwrap();
        if let Some(prev) = g.last_tap_ms {
            if now_ms < prev {
                g.last_tap_ms = Some(now_ms);
                return (None, g.snapshot());
            }
            let dt = now_ms - prev;
            if dt < TAP_DEBOUNCE_MS {
                return (None, g.snapshot());
            }
            if dt > TAP_RESET_GAP_MS {
                g.tap_intervals_ms.clear();
                g.last_tap_ms = Some(now_ms);
                return (None, g.snapshot());
            }
            if g.tap_intervals_ms.len() >= 4 {
                g.tap_intervals_ms.pop_front();
            }
            g.tap_intervals_ms.push_back(dt);
            g.last_tap_ms = Some(now_ms);

            let sum: u64 = g.tap_intervals_ms.iter().sum();
            let avg_ms = sum as f32 / g.tap_intervals_ms.len() as f32;
            let new_bpm = (60_000.0 / avg_ms).clamp(MIN_BPM, MAX_BPM);
            g.bpm = new_bpm;
            g.last_valid_bpm = new_bpm;
            return (Some(new_bpm), g.snapshot());
        }
        g.last_tap_ms = Some(now_ms);
        (None, g.snapshot())
    }

    pub fn set_bpm(&self, raw_bpm: f32) -> (f32, TempoState) {
        let clamped = if raw_bpm.is_finite() {
            raw_bpm.clamp(MIN_BPM, MAX_BPM)
        } else {
            DEFAULT_BPM
        };
        let mut g = self.inner.write().unwrap();
        g.bpm = clamped;
        g.last_valid_bpm = clamped;
        (clamped, g.snapshot())
    }

    /// Switches active tempo source WITHOUT resetting BPM.
    pub fn set_source(&self, source: TempoSource) -> TempoState {
        let mut g = self.inner.write().unwrap();
        if g.source != source {
            g.source = source;
            if source.is_external_clock() {
                g.clock_locked = false;
                g.clock_lost = false;
            } else {
                g.clock_locked = false;
                g.clock_lost = false;
            }
        }
        g.snapshot()
    }

    /// Ingests an external clock BPM (`MidiClock` or `Link`).
    /// Returns `(Option<bpm_if_engine_update_needed>, state_changed, state)`.
    pub fn ingest_external_clock_bpm(
        &self,
        source: TempoSource,
        raw_bpm: f32,
        now_ms: u64,
    ) -> (Option<f32>, bool, TempoState) {
        if !raw_bpm.is_finite() || raw_bpm < MIN_BPM || raw_bpm > MAX_BPM {
            return (None, false, self.state());
        }
        let mut g = self.inner.write().unwrap();
        if g.source != source {
            return (None, false, g.snapshot());
        }
        let prev_locked = g.clock_locked;
        let prev_lost = g.clock_lost;
        g.clock_locked = true;
        g.clock_lost = false;
        g.last_clock_ms = now_ms;

        let bpm_changed = (raw_bpm - g.bpm).abs() >= CLOCK_DEADBAND_BPM;
        let update_bpm = if bpm_changed {
            g.bpm = raw_bpm;
            g.last_valid_bpm = raw_bpm;
            Some(raw_bpm)
        } else {
            None
        };
        let state_changed = bpm_changed || !prev_locked || prev_lost;
        (update_bpm, state_changed, g.snapshot())
    }

    /// Checks whether active external clock has timed out (> 1.5 s).
    /// On timeout: marks `clock_lost = true` and FREEZES `bpm = last_valid_bpm`.
    pub fn check_clock_timeout(&self, now_ms: u64) -> Option<TempoState> {
        let mut g = self.inner.write().unwrap();
        if !g.source.is_external_clock() || !g.clock_locked {
            return None;
        }
        if now_ms.saturating_sub(g.last_clock_ms) > CLOCK_TIMEOUT_MS {
            g.clock_locked = false;
            g.clock_lost = true;
            g.bpm = g.last_valid_bpm; // explicit freeze: never 0, never default 120
            return Some(g.snapshot());
        }
        None
    }

    pub fn set_fx_sync(
        &self,
        slot: u8,
        enabled: bool,
        subdivision: u8,
        delay_ms: Option<f32>,
        feedback: Option<f32>,
    ) -> Option<TempoState> {
        let idx = slot as usize;
        if idx >= NUM_FX_SLOTS {
            return None;
        }
        let mut g = self.inner.write().unwrap();
        let entry = &mut g.fx_sync[idx];
        entry.enabled = enabled;
        entry.subdivision = subdivision.min(4);
        if let Some(ms) = delay_ms {
            if ms.is_finite() {
                entry.delay_ms = ms.clamp(10.0, 2500.0);
            }
        }
        if let Some(fb) = feedback {
            if fb.is_finite() {
                entry.feedback = fb.clamp(0.0, 0.95);
            }
        }
        Some(g.snapshot())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn tap_tempo_debounce_average_and_reset() {
        let mgr = TempoManager::new(false);
        assert_eq!(mgr.record_tap(1000).0, None);
        // Bounce (< 150 ms) ignored
        assert_eq!(mgr.record_tap(1080).0, None);
        // 500 ms -> 120 BPM
        let (b1, _) = mgr.record_tap(1500);
        assert!((b1.unwrap() - 120.0).abs() < 0.1);
        // 500 ms -> still 120 BPM
        let (b2, _) = mgr.record_tap(2000);
        assert!((b2.unwrap() - 120.0).abs() < 0.1);
        // Gap > 2500 ms resets history without changing current BPM
        let (b3, st3) = mgr.record_tap(5000);
        assert_eq!(b3, None);
        assert!((st3.bpm - 120.0).abs() < 0.1);
        // 400 ms -> 150 BPM
        let (b4, _) = mgr.record_tap(5400);
        assert!((b4.unwrap() - 150.0).abs() < 0.1);
    }

    #[test]
    fn external_clock_timeout_freezes_last_valid_bpm() {
        let mgr = TempoManager::new(false);
        mgr.set_source(TempoSource::MidiClock);
        let (upd, changed, st) = mgr.ingest_external_clock_bpm(TempoSource::MidiClock, 138.4, 10_000);
        assert!(changed);
        assert!((upd.unwrap() - 138.4).abs() < 0.01);
        assert!(st.clock_locked);
        assert!(!st.clock_lost);

        // Deadband (< 0.15 BPM) refreshes heartbeat without thrashing engine
        let (upd2, changed2, _) = mgr.ingest_external_clock_bpm(TempoSource::MidiClock, 138.45, 11_000);
        assert_eq!(upd2, None);
        assert!(!changed2);

        // Still within 1500 ms timeout
        assert!(mgr.check_clock_timeout(12_400).is_none());

        // Timeout > 1500 ms triggers clock_lost and FREEZES BPM at 138.4 (not 0, not 120)
        let lost = mgr.check_clock_timeout(12_600).expect("must freeze on timeout");
        assert!(lost.clock_lost);
        assert!(!lost.clock_locked);
        assert!((lost.bpm - 138.4).abs() < 0.01);
        assert!((lost.last_valid_bpm - 138.4).abs() < 0.01);

        // Switching back to manual preserves frozen BPM
        let manual = mgr.set_source(TempoSource::Manual);
        assert!(!manual.clock_lost);
        assert!((manual.bpm - 138.4).abs() < 0.01);
    }

    #[test]
    fn ignores_wrong_external_clock_source() {
        let mgr = TempoManager::new(false);
        mgr.set_source(TempoSource::MidiClock);
        let (upd, changed, st) = mgr.ingest_external_clock_bpm(TempoSource::Link, 95.0, 1000);
        assert_eq!(upd, None);
        assert!(!changed);
        assert!((st.bpm - DEFAULT_BPM).abs() < 0.01);
    }
}

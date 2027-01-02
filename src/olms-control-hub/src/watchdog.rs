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

//! External Core 0 watchdog supervising `sandbox_fault_mask`, `control.sock`, and SHM heartbeat.

use std::fs::{self, File};
use std::io::Write;
use std::path::PathBuf;
use std::time::{SystemTime, UNIX_EPOCH};

use serde::Serialize;

#[derive(Debug, Clone, Serialize)]
pub struct HubStatusFile {
    pub connected: bool,
    pub engine_mode: u32,
    pub active_tier_ch: u32,
    pub ws_clients: usize,
    pub sandbox_fault_mask: u32,
    pub xrun_count: u64,
    pub cpu_load_pct: f32,
    pub cb_max_us_window: f32,
    pub cb_spike_count: u64,
    pub sandbox_fault_count: u64,
    pub sandbox_restart_count: u64,
    pub shm_seq: u64,
    pub block_counter: u64,
    pub scene_generation: u64,
    pub stalled: bool,
    pub uptime_s: u64,
    pub updated_at: u64,
}

/// Atomically writes `/run/olms/control-hub.json` (tmp + rename).
pub fn write_status_file(path: &PathBuf, status: &HubStatusFile) {
    let mut s = status.clone();
    s.updated_at = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let Ok(json) = serde_json::to_vec_pretty(&s) else {
        return;
    };
    if let Some(parent) = path.parent() {
        let _ = fs::create_dir_all(parent);
    }
    let tmp = path.with_extension("json.tmp");
    if let Ok(mut f) = File::create(&tmp) {
        if f.write_all(&json).is_ok() {
            drop(f);
            let _ = fs::rename(&tmp, path);
        }
    }
}

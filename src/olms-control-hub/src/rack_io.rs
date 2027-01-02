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

//! Core 0 Slave-Host Analog Insert & Link-Aware Hybrid I/O API (ADR-016).
//! Zero new crates; executes fixed allowlisted argv with zero shell invocation.

use std::path::PathBuf;
use std::process::Command;

use serde::Deserialize;
use serde_json::{json, Value};

pub const VALID_IO_MODES: &[&str] = &["aoip-only", "local-only", "hybrid-aoip", "hybrid-local"];
pub const VALID_SLAVE_ROLES: &[&str] = &["plugin-rack", "dsp-node"];
pub const VALID_SAMPLE_RATES: &[u32] = &[44100, 48000, 88200, 96000];
pub const VALID_INSERT_ROLES: &[&str] = &[
    "serial_insert",
    "parallel_fx",
    "bus_insert",
    "outboard_hw_loop",
];
pub const VALID_TRANSPORTS: &[&str] = &["aoip", "local"];
pub const VALID_NOMINAL_LEVELS: &[&str] = &["+4dBu", "0dBu_insert", "-10dBV", "digital"];

pub fn validate_io_mode(raw: &str) -> Result<&'static str, &'static str> {
    let norm = match raw.trim() {
        "aoip-only" | "aoip_only" => "aoip-only",
        "local-only" | "local_only" => "local-only",
        "hybrid-aoip" | "hybrid_aoip_primary" | "hybrid-aoip-primary" => "hybrid-aoip",
        "hybrid-local" | "hybrid_local_primary" | "hybrid-local-primary" => "hybrid-local",
        _ => return Err("invalid_io_mode"),
    };
    Ok(norm)
}

pub fn validate_slave_role(raw: &str) -> Result<&'static str, &'static str> {
    for &r in VALID_SLAVE_ROLES {
        if raw.trim() == r {
            return Ok(r);
        }
    }
    Err("invalid_slave_role")
}

pub fn validate_sample_rate(sr: u32) -> Result<u32, &'static str> {
    if VALID_SAMPLE_RATES.contains(&sr) {
        Ok(sr)
    } else {
        Err("invalid_sample_rate")
    }
}

pub fn validate_slot_id(id: u32) -> Result<u32, &'static str> {
    if (1..=32).contains(&id) {
        Ok(id)
    } else {
        Err("invalid_slot_id")
    }
}

pub fn validate_trim_db(db: f32) -> Result<f32, &'static str> {
    if db.is_finite() && (-24.0..=24.0).contains(&db) {
        Ok(db)
    } else {
        Err("invalid_trim_db")
    }
}

pub fn validate_insert_role(raw: &str) -> Result<&'static str, &'static str> {
    for &r in VALID_INSERT_ROLES {
        if raw.trim() == r {
            return Ok(r);
        }
    }
    Err("invalid_insert_role")
}

pub fn validate_transport(raw: &str) -> Result<&'static str, &'static str> {
    for &t in VALID_TRANSPORTS {
        if raw.trim() == t {
            return Ok(t);
        }
    }
    Err("invalid_transport")
}

pub fn validate_nominal_level(raw: &str) -> Result<&'static str, &'static str> {
    for &n in VALID_NOMINAL_LEVELS {
        if raw.trim() == n {
            return Ok(n);
        }
    }
    Err("invalid_nominal_level")
}

pub fn validate_ident(raw: &str) -> Result<(), &'static str> {
    if raw.is_empty() || raw.len() > 64 || !raw.is_ascii() {
        return Err("invalid_identifier");
    }
    if raw
        .bytes()
        .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'_' | b'.' | b':' | b'-'))
    {
        Ok(())
    } else {
        Err("invalid_identifier")
    }
}

#[derive(Debug, Clone, Deserialize)]
pub struct SetRackIoModeRequest {
    #[serde(default)]
    pub mode: String,
    #[serde(default)]
    pub role: Option<String>,
    #[serde(default)]
    pub device: Option<String>,
    #[serde(default)]
    pub sample_rate: Option<u32>,
    #[serde(default)]
    pub replace: bool,
    #[serde(default)]
    pub integrate: bool,
    #[serde(default)]
    pub hw_clock_synced: bool,
    #[serde(default)]
    pub profile_name: Option<String>,
    #[serde(default)]
    pub revert_aoip: bool,
    #[serde(default)]
    pub apply: bool,
}

#[derive(Debug, Clone, Default, Deserialize)]
pub struct UpdateRackSlotRequest {
    // Live-safe fields (allowed in SHOW MODE)
    #[serde(default)]
    pub in_trim_db: Option<f32>,
    #[serde(default)]
    pub out_trim_db: Option<f32>,
    #[serde(default)]
    pub polarity_invert: Option<bool>,
    #[serde(default)]
    pub bypass: Option<bool>,
    // Structural fields (CONFIG MODE only -> 423 Locked in SHOW MODE)
    #[serde(default)]
    pub transport: Option<String>,
    #[serde(default)]
    pub insert_role: Option<String>,
    #[serde(default)]
    pub nominal_level: Option<String>,
    #[serde(default)]
    pub pdc_group: Option<u32>,
}

impl UpdateRackSlotRequest {
    pub fn has_structural_fields(&self) -> bool {
        self.transport.is_some()
            || self.insert_role.is_some()
            || self.nominal_level.is_some()
            || self.pdc_group.is_some()
    }
}

#[derive(Debug, Clone, Default, Deserialize)]
pub struct CalibrateSlotRequest {
    #[serde(default)]
    pub apply_unity: bool,
}

#[derive(Debug, Clone)]
pub enum RackIoRunner {
    SudoOlms,
    CustomBin(PathBuf),
}

#[derive(Clone)]
pub struct RackIoState {
    pub status_path: PathBuf,
    pub runner: RackIoRunner,
}

impl RackIoState {
    pub fn from_env() -> Self {
        let status_path = std::env::var("OLMS_RACK_IO_STATUS")
            .map(PathBuf::from)
            .unwrap_or_else(|_| PathBuf::from("/run/olms/rack-io.json"));
        let runner = match std::env::var("OLMS_RACK_IO_RUNNER") {
            Ok(p) if !p.trim().is_empty() => RackIoRunner::CustomBin(PathBuf::from(p.trim())),
            _ => RackIoRunner::SudoOlms,
        };
        Self {
            status_path,
            runner,
        }
    }

    pub fn read_status(&self) -> Value {
        if let Ok(raw) = std::fs::read_to_string(&self.status_path) {
            if let Ok(val) = serde_json::from_str::<Value>(&raw) {
                if val.is_object() {
                    return val;
                }
            }
        }
        json!({
            "schema_version": 1,
            "host_role": "plugin-rack",
            "configured_mode": "aoip_only",
            "active_mode": "aoip_only",
            "show_mode_locked": false,
            "hotplug_suppressed": false,
            "aoip_link_up": false,
            "auto_fallback_local": false,
            "detected_local_devices": [],
            "asrc_paths": [],
            "redundancy": {
                "configured_mode": "off",
                "effective_mode": "off",
                "demoted": false,
                "audio_failover": false
            },
            "slots": [],
            "unpatched_overflow_slots": [],
            "saved_profiles": [],
            "revert_aoip_available": false,
            "gate": "YELLOW",
            "remediations": ["rack_io_not_initialized"]
        })
    }

    fn run_args(&self, args: &[String]) -> Result<String, String> {
        let output = match &self.runner {
            RackIoRunner::SudoOlms => Command::new("sudo")
                .args(["-n", "/usr/bin/olms"])
                .args(args)
                .output(),
            RackIoRunner::CustomBin(bin) => Command::new(bin).args(args).output(),
        }
        .map_err(|e| format!("failed to spawn rack-io runner: {e}"))?;

        if output.status.success() {
            Ok(String::from_utf8_lossy(&output.stdout).trim().to_string())
        } else {
            let err = String::from_utf8_lossy(&output.stderr).trim().to_string();
            let out = String::from_utf8_lossy(&output.stdout).trim().to_string();
            let detail = if !err.is_empty() { err } else { out };
            Err(if detail.is_empty() {
                format!("rack-io runner exited with status {}", output.status)
            } else {
                detail
            })
        }
    }

    pub fn apply_mode_sync(&self, args: &[String]) -> Result<String, String> {
        self.run_args(args)
    }

    pub fn update_slot_sync(&self, args: &[String]) -> Result<String, String> {
        self.run_args(args)
    }

    pub fn calibrate_slot_sync(&self, slot_id: u32, apply_unity: bool) -> Result<String, String> {
        let mut args = vec![
            "rack-io".to_string(),
            "calibrate-slot".to_string(),
            slot_id.to_string(),
        ];
        if apply_unity {
            args.push("--apply-unity".to_string());
        }
        self.run_args(&args)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn validators_accept_valid_and_reject_injection() {
        for m in VALID_IO_MODES {
            assert!(validate_io_mode(m).is_ok());
        }
        assert_eq!(validate_io_mode("hybrid_local_primary"), Ok("hybrid-local"));
        assert!(validate_io_mode("aoip;id").is_err());

        assert!(validate_slave_role("plugin-rack").is_ok());
        assert!(validate_slave_role("dsp-node").is_ok());
        assert!(validate_slave_role("master").is_err());

        assert_eq!(validate_sample_rate(48000), Ok(48000));
        assert_eq!(validate_sample_rate(96000), Ok(96000));
        assert!(validate_sample_rate(192000).is_err());

        assert_eq!(validate_slot_id(1), Ok(1));
        assert_eq!(validate_slot_id(32), Ok(32));
        assert!(validate_slot_id(0).is_err());
        assert!(validate_slot_id(33).is_err());

        assert!(validate_trim_db(-24.0).is_ok());
        assert!(validate_trim_db(24.0).is_ok());
        assert!(validate_trim_db(24.5).is_err());
        assert!(validate_trim_db(f32::NAN).is_err());

        assert!(validate_insert_role("serial_insert").is_ok());
        assert!(validate_insert_role("parallel_fx").is_ok());
        assert!(validate_insert_role("hacked").is_err());

        assert!(validate_transport("aoip").is_ok());
        assert!(validate_transport("local").is_ok());
        assert!(validate_transport("usb").is_err());

        assert!(validate_nominal_level("+4dBu").is_ok());
        assert!(validate_nominal_level("0dBu_insert").is_ok());
        assert!(validate_nominal_level("bad").is_err());

        assert!(validate_ident("club_analog_16ch").is_ok());
        assert!(validate_ident("bad name;id").is_err());
    }

    #[test]
    fn structural_field_detection() {
        let live_only = UpdateRackSlotRequest {
            in_trim_db: Some(3.0),
            out_trim_db: Some(-3.0),
            polarity_invert: Some(true),
            bypass: Some(false),
            ..Default::default()
        };
        assert!(!live_only.has_structural_fields());

        let structural = UpdateRackSlotRequest {
            transport: Some("local".to_string()),
            ..Default::default()
        };
        assert!(structural.has_structural_fields());
    }

    #[test]
    fn default_status_is_safe() {
        let st = RackIoState {
            status_path: PathBuf::from("/tmp/olms-nonexistent-rack-io.json"),
            runner: RackIoRunner::CustomBin(PathBuf::from("/bin/false")),
        };
        let v = st.read_status();
        assert_eq!(v["active_mode"], "aoip_only");
        assert_eq!(v["redundancy"]["audio_failover"], false);
    }
}

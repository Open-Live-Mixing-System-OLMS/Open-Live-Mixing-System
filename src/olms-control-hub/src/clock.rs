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

//! Core 0 unified Master Clock Source status & safe CONFIG-MODE setter (P3-01).
//! Zero new crates; executes fixed allowlisted argv with zero shell invocation.

use std::path::PathBuf;
use std::process::Command;

use serde::Deserialize;
use serde_json::{json, Value};

pub const VALID_CLOCK_SOURCES: &[&str] = &["auto", "local", "ptp-aes67", "word-clock", "hw-bridge"];
pub const VALID_CLOCK_FALLBACKS: &[&str] = &["local", "strict"];
const MAX_DEVICE_LEN: usize = 64;

const DEFAULT_UNINIT_MSG: &str =
    "Master Clock status not initialized yet; external PTPv2/Word-Clock/Bridge sources are NOT LAB-CERTIFIED.";

pub fn validate_clock_source(s: &str) -> Result<&'static str, &'static str> {
    for &valid in VALID_CLOCK_SOURCES {
        if s == valid {
            return Ok(valid);
        }
    }
    Err("invalid_clock_source")
}

pub fn validate_fallback(fb: &str) -> Result<&'static str, &'static str> {
    for &valid in VALID_CLOCK_FALLBACKS {
        if fb == valid {
            return Ok(valid);
        }
    }
    Err("invalid_clock_fallback")
}

/// Strict pure-Rust validation matching `^hw:[A-Za-z0-9_]+(,[0-9]+)?$` (max 64 bytes).
pub fn validate_alsa_device(dev: &str) -> Result<(), &'static str> {
    if dev.is_empty() || dev.len() > MAX_DEVICE_LEN || !dev.is_ascii() {
        return Err("invalid_alsa_device");
    }
    let Some(rest) = dev.strip_prefix("hw:") else {
        return Err("invalid_alsa_device");
    };
    if rest.is_empty() {
        return Err("invalid_alsa_device");
    }
    let (card, subdev) = match rest.split_once(',') {
        Some((c, s)) => (c, Some(s)),
        None => (rest, None),
    };
    if card.is_empty()
        || !card
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_')
    {
        return Err("invalid_alsa_device");
    }
    if let Some(sub) = subdev {
        if sub.is_empty() || !sub.bytes().all(|b| b.is_ascii_digit()) {
            return Err("invalid_alsa_device");
        }
    }
    Ok(())
}

#[derive(Debug, Clone, Deserialize)]
pub struct SetClockRequest {
    pub source: String,
    #[serde(default)]
    pub device: Option<String>,
    #[serde(default)]
    pub fallback: Option<String>,
    #[serde(default)]
    pub apply: bool,
}

#[derive(Debug, Clone)]
pub enum ClockRunner {
    SudoOlms,
    CustomBin(PathBuf),
}

#[derive(Clone)]
pub struct ClockState {
    pub status_path: PathBuf,
    pub clock_select_bin: PathBuf,
    pub runner: ClockRunner,
}

impl ClockState {
    pub fn from_env() -> Self {
        let status_path = std::env::var("OLMS_CLOCK_STATUS_FILE")
            .map(PathBuf::from)
            .unwrap_or_else(|_| PathBuf::from("/run/olms/clock.json"));
        let clock_select_bin = std::env::var("OLMS_CLOCK_SELECT_BIN")
            .map(PathBuf::from)
            .unwrap_or_else(|_| PathBuf::from("/usr/lib/olms/clock-select.py"));
        let runner = match std::env::var("OLMS_SET_CLOCK_RUNNER") {
            Ok(p) if !p.trim().is_empty() => ClockRunner::CustomBin(PathBuf::from(p.trim())),
            _ => ClockRunner::SudoOlms,
        };
        Self {
            status_path,
            clock_select_bin,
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
            "configured_source": "auto",
            "configured_device": "",
            "fallback_policy": "local",
            "timeout_s": 8,
            "active_source": "unknown",
            "active_device": "",
            "ptp_locked": false,
            "ptp_port_state": "NONE",
            "ravenna_present": false,
            "fallback_active": false,
            "fallback_reason": "",
            "lab_certified": false,
            "certification_warning": DEFAULT_UNINIT_MSG
        })
    }

    pub fn list_candidates_sync(&self) -> Value {
        if !self.clock_select_bin.is_file() {
            return json!([]);
        }
        let out = Command::new("python3")
            .arg(&self.clock_select_bin)
            .args(["list", "--json"])
            .output();
        match out {
            Ok(res) if res.status.success() => serde_json::from_slice::<Value>(&res.stdout)
                .ok()
                .filter(Value::is_array)
                .unwrap_or_else(|| json!([])),
            _ => json!([]),
        }
    }

    pub fn apply_source_sync(
        &self,
        source: &str,
        device: Option<&str>,
        fallback: Option<&str>,
        apply: bool,
    ) -> Result<String, String> {
        let mut args: Vec<String> = vec!["set-clock".to_string(), source.to_string()];
        if let Some(dev) = device {
            if !dev.is_empty() {
                args.push("--device".to_string());
                args.push(dev.to_string());
            }
        }
        if let Some(fb) = fallback {
            args.push("--fallback".to_string());
            args.push(fb.to_string());
        }
        if apply {
            args.push("--apply".to_string());
        }

        let output = match &self.runner {
            ClockRunner::SudoOlms => Command::new("sudo")
                .args(["-n", "/usr/bin/olms"])
                .args(&args)
                .output(),
            ClockRunner::CustomBin(bin) => Command::new(bin).args(&args).output(),
        }
        .map_err(|e| format!("failed to spawn clock runner: {e}"))?;

        if output.status.success() {
            Ok(String::from_utf8_lossy(&output.stdout).trim().to_string())
        } else {
            let err = String::from_utf8_lossy(&output.stderr).trim().to_string();
            let out = String::from_utf8_lossy(&output.stdout).trim().to_string();
            let detail = if !err.is_empty() { err } else { out };
            Err(if detail.is_empty() {
                format!("clock runner exited with status {}", output.status)
            } else {
                detail
            })
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn clock_source_and_fallback_validation() {
        for s in VALID_CLOCK_SOURCES {
            assert_eq!(validate_clock_source(s), Ok(*s));
        }
        assert!(validate_clock_source("dante").is_err());
        assert!(validate_clock_source("auto;id").is_err());
        assert!(validate_clock_source("").is_err());

        assert_eq!(validate_fallback("local"), Ok("local"));
        assert_eq!(validate_fallback("strict"), Ok("strict"));
        assert!(validate_fallback("ignore").is_err());
    }

    #[test]
    fn alsa_device_regex_rejects_injection() {
        assert!(validate_alsa_device("hw:RAVENNA").is_ok());
        assert!(validate_alsa_device("hw:1,0").is_ok());
        assert!(validate_alsa_device("hw:CODEC_1,2").is_ok());
        assert!(validate_alsa_device("hw:0").is_ok());

        for bad in [
            "",
            "hw:",
            "hw:1,",
            "hw:1,a",
            "hw:1,0,1",
            "plughw:0",
            "hw:1;rm -rf /",
            "hw:1,0 && id",
            "hw:../etc",
            "hw:1 0",
            "hw:a-b",
        ] {
            assert!(validate_alsa_device(bad).is_err(), "expected reject for '{bad}'");
        }
        let too_long = format!("hw:{}", "A".repeat(65));
        assert!(validate_alsa_device(&too_long).is_err());
    }

    #[test]
    fn read_status_returns_safe_default_when_missing() {
        let base = std::env::temp_dir().join(format!("olms_clk_test_{}", std::process::id()));
        let cs = ClockState {
            status_path: base.join("missing-clock.json"),
            clock_select_bin: base.join("missing-clock-select.py"),
            runner: ClockRunner::CustomBin(PathBuf::from("/bin/false")),
        };
        let st = cs.read_status();
        assert_eq!(st["configured_source"], "auto");
        assert_eq!(st["lab_certified"], false);
        assert!(st["certification_warning"]
            .as_str()
            .unwrap()
            .contains("NOT LAB-CERTIFIED"));
    }
}

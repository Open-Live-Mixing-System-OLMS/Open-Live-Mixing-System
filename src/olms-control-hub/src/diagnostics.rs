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

//! Core 0 diagnostics state: bounded Web UI error ring buffer, crash-state reader,
//! and sanitized `olms bug-report` runner (zero RT impact, zero new crates).

use std::collections::VecDeque;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::Arc;
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use tokio::sync::RwLock;

pub const MAX_CLIENT_ERRORS: usize = 128;
pub const MAX_MSG_BYTES: usize = 512;
pub const MAX_STACK_BYTES: usize = 2048;
pub const MAX_META_BYTES: usize = 256;

const VALID_CATEGORIES: &[&str] = &["audio", "plugin", "ui", "network", "hardware", "other"];

fn truncate_utf8(s: &str, max_bytes: usize) -> String {
    if s.len() <= max_bytes {
        return s.to_string();
    }
    let mut end = max_bytes;
    while end > 0 && !s.is_char_boundary(end) {
        end -= 1;
    }
    s[..end].to_string()
}

#[derive(Debug, Clone, Deserialize)]
pub struct ClientErrorInput {
    pub message: String,
    #[serde(default)]
    pub stack: String,
    #[serde(default)]
    pub kind: String,
    #[serde(default)]
    pub client_meta: String,
}

#[derive(Debug, Clone, Serialize)]
pub struct ClientErrorEntry {
    pub ts: u64,
    pub role: String,
    pub kind: String,
    pub message: String,
    pub stack: String,
    pub client_meta: String,
}

#[derive(Clone)]
pub struct DiagnosticsState {
    pub client_errors: Arc<RwLock<VecDeque<ClientErrorEntry>>>,
    pub crash_state_path: PathBuf,
    pub status_json_path: PathBuf,
    pub bug_report_bin: PathBuf,
    pub crash_recorder_bin: PathBuf,
}

impl DiagnosticsState {
    pub fn from_env() -> Self {
        let crash_state_path = std::env::var("OLMS_CRASH_STATE_FILE")
            .map(PathBuf::from)
            .unwrap_or_else(|_| PathBuf::from("/run/olms/crash-state.json"));
        let status_json_path = std::env::var("OLMS_STATUS_FILE")
            .map(PathBuf::from)
            .unwrap_or_else(|_| PathBuf::from("/run/olms/status.json"));
        let bug_report_bin = std::env::var("OLMS_BUG_REPORT_BIN")
            .map(PathBuf::from)
            .unwrap_or_else(|_| PathBuf::from("/usr/share/olms/tools/olms-bug-report.sh"));
        let crash_recorder_bin = std::env::var("OLMS_CRASH_RECORDER_BIN")
            .map(PathBuf::from)
            .unwrap_or_else(|_| PathBuf::from("/usr/lib/olms/crash-recorder.sh"));
        Self {
            client_errors: Arc::new(RwLock::new(VecDeque::with_capacity(MAX_CLIENT_ERRORS))),
            crash_state_path,
            status_json_path,
            bug_report_bin,
            crash_recorder_bin,
        }
    }

    pub async fn push_client_error(&self, role: &str, input: ClientErrorInput) -> usize {
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let entry = ClientErrorEntry {
            ts,
            role: truncate_utf8(role, 32),
            kind: truncate_utf8(
                if input.kind.is_empty() {
                    "js_error"
                } else {
                    input.kind.as_str()
                },
                64,
            ),
            message: truncate_utf8(&input.message, MAX_MSG_BYTES),
            stack: truncate_utf8(&input.stack, MAX_STACK_BYTES),
            client_meta: truncate_utf8(&input.client_meta, MAX_META_BYTES),
        };
        let mut ring = self.client_errors.write().await;
        if ring.len() >= MAX_CLIENT_ERRORS {
            ring.pop_front();
        }
        ring.push_back(entry);
        ring.len()
    }

    pub async fn list_client_errors(&self) -> Vec<ClientErrorEntry> {
        let ring = self.client_errors.read().await;
        ring.iter().cloned().collect()
    }

    pub fn read_crash_state(&self) -> Value {
        if let Ok(raw) = std::fs::read_to_string(&self.crash_state_path) {
            if let Ok(val) = serde_json::from_str::<Value>(&raw) {
                return val;
            }
        }
        json!({
            "unclean_exit": false,
            "acknowledged": true,
            "crash_count": 0
        })
    }

    pub fn status_op_state_is_config(&self) -> bool {
        let Ok(raw) = std::fs::read_to_string(&self.status_json_path) else {
            return false;
        };
        let Ok(val) = serde_json::from_str::<Value>(&raw) else {
            return false;
        };
        val.get("op_state")
            .and_then(Value::as_str)
            .map(|s| s.eq_ignore_ascii_case("config"))
            .unwrap_or(false)
    }

    pub fn ack_crash_state_sync(&self) -> Result<Value, String> {
        if self.crash_recorder_bin.is_file() {
            let out = Command::new(&self.crash_recorder_bin)
                .arg("ack")
                .output()
                .map_err(|e| format!("failed to run crash-recorder: {e}"))?;
            if !out.status.success() {
                return Err(format!(
                    "crash-recorder ack failed: {}",
                    String::from_utf8_lossy(&out.stderr).trim()
                ));
            }
            if let Ok(val) = serde_json::from_slice::<Value>(&out.stdout) {
                return Ok(val);
            }
        }
        // Direct atomic fallback if helper script is absent (e.g., isolated unit test).
        let now_ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let prev = self.read_crash_state();
        let next = json!({
            "unclean_exit": false,
            "acknowledged": true,
            "acknowledged_at": now_ts,
            "last_crash_at": prev.get("last_crash_at").cloned().unwrap_or(Value::Null),
            "failed_unit": prev.get("failed_unit").cloned().unwrap_or(Value::Null),
            "crash_count": prev.get("crash_count").and_then(Value::as_u64).unwrap_or(0),
        });
        if let Some(parent) = self.crash_state_path.parent() {
            let _ = std::fs::create_dir_all(parent);
        }
        let tmp = self.crash_state_path.with_extension("json.tmp");
        let bytes = serde_json::to_vec_pretty(&next).map_err(|e| e.to_string())?;
        std::fs::write(&tmp, &bytes).map_err(|e| e.to_string())?;
        std::fs::rename(&tmp, &self.crash_state_path).map_err(|e| e.to_string())?;
        Ok(next)
    }

    pub fn run_bug_report_preview_sync(&self) -> Result<Value, String> {
        if !self.bug_report_bin.is_file() {
            return Err(format!(
                "bug-report tool missing: {}",
                self.bug_report_bin.display()
            ));
        }
        let out = Command::new(&self.bug_report_bin)
            .args(["--preview", "--json"])
            .output()
            .map_err(|e| format!("failed to run bug-report preview: {e}"))?;
        if !out.status.success() {
            return Err(format!(
                "bug-report preview failed: {}",
                String::from_utf8_lossy(&out.stderr).trim()
            ));
        }
        serde_json::from_slice::<Value>(&out.stdout)
            .map_err(|e| format!("invalid preview JSON: {e}"))
    }

    pub fn run_bug_report_export_sync(
        &self,
        note: &str,
        category: &str,
        ack_crash: bool,
    ) -> Result<(String, Vec<u8>), String> {
        if !self.bug_report_bin.is_file() {
            return Err(format!(
                "bug-report tool missing: {}",
                self.bug_report_bin.display()
            ));
        }
        let cat = if VALID_CATEGORIES.contains(&category) {
            category
        } else {
            "other"
        };
        let mut cmd = Command::new(&self.bug_report_bin);
        cmd.args(["--json", "--category", cat]);
        if !note.trim().is_empty() {
            cmd.arg("--note").arg(truncate_utf8(note.trim(), 2048));
        }
        if ack_crash {
            cmd.arg("--ack-crash");
        }
        let out = cmd
            .output()
            .map_err(|e| format!("failed to execute bug-report: {e}"))?;
        if !out.status.success() {
            return Err(format!(
                "bug-report failed: {}",
                String::from_utf8_lossy(&out.stderr).trim()
            ));
        }
        let meta: Value = serde_json::from_slice(&out.stdout)
            .map_err(|e| format!("invalid bug-report JSON: {e}"))?;
        let path_str = meta
            .get("archive_path")
            .and_then(Value::as_str)
            .ok_or_else(|| "missing archive_path in bug-report output".to_string())?;
        let path = Path::new(path_str);
        let filename = path
            .file_name()
            .and_then(|n| n.to_str())
            .unwrap_or("olms-bug-report.tar.gz")
            .to_string();
        let data = std::fs::read(path).map_err(|e| format!("failed to read archive: {e}"))?;
        Ok((filename, data))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn client_error_ring_caps_and_truncates() {
        let diag = DiagnosticsState {
            client_errors: Arc::new(RwLock::new(VecDeque::new())),
            crash_state_path: PathBuf::from("/tmp/olms_diag_unused_crash.json"),
            status_json_path: PathBuf::from("/tmp/olms_diag_unused_status.json"),
            bug_report_bin: PathBuf::from("/bin/false"),
            crash_recorder_bin: PathBuf::from("/bin/false"),
        };
        for i in 0..(MAX_CLIENT_ERRORS + 25) {
            diag.push_client_error(
                "musician",
                ClientErrorInput {
                    message: format!("err-{i}-{}", "x".repeat(800)),
                    stack: "s".repeat(3000),
                    kind: "ws_disconnect".to_string(),
                    client_meta: "m".repeat(400),
                },
            )
            .await;
        }
        let items = diag.list_client_errors().await;
        assert_eq!(items.len(), MAX_CLIENT_ERRORS);
        assert!(items[0].message.starts_with("err-25-"));
        assert_eq!(items[0].message.len(), MAX_MSG_BYTES);
        assert_eq!(items[0].stack.len(), MAX_STACK_BYTES);
        assert_eq!(items[0].client_meta.len(), MAX_META_BYTES);
    }

    #[test]
    fn crash_state_read_and_ack_roundtrip() {
        let base = std::env::temp_dir().join(format!("olms_diag_cs_{}", std::process::id()));
        let _ = std::fs::create_dir_all(&base);
        let cs = base.join("crash-state.json");
        let diag = DiagnosticsState {
            client_errors: Arc::new(RwLock::new(VecDeque::new())),
            crash_state_path: cs.clone(),
            status_json_path: base.join("status.json"),
            bug_report_bin: PathBuf::from("/bin/false"),
            crash_recorder_bin: base.join("nonexistent-recorder.sh"),
        };
        assert_eq!(diag.read_crash_state()["unclean_exit"], false);

        std::fs::write(
            &cs,
            r#"{"unclean_exit":true,"acknowledged":false,"failed_unit":"olms-engine.service","crash_count":2}"#,
        )
        .unwrap();
        assert_eq!(diag.read_crash_state()["unclean_exit"], true);
        let acked = diag.ack_crash_state_sync().unwrap();
        assert_eq!(acked["unclean_exit"], false);
        assert_eq!(acked["acknowledged"], true);
        assert_eq!(acked["crash_count"], 2);
        let _ = std::fs::remove_dir_all(&base);
    }
}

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

//! Dynamic `/run/olms/nodes.json` registry for Master OSC Proxy routing (zero hardcoded IPs).

use std::net::IpAddr;
use std::path::{Path, PathBuf};
use std::sync::{Arc, RwLock};
use std::time::SystemTime;

use serde::{Deserialize, Serialize};
use serde_json::{Map, Value};

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct NodeEntry {
    pub node_id: String,
    #[serde(default)]
    pub role: String,
    #[serde(default)]
    pub transport: String,
    #[serde(default)]
    pub ip: String,
    #[serde(default)]
    pub osc_port: Option<u16>,
    #[serde(default)]
    pub local_channels: Vec<u8>,
    #[serde(default)]
    pub return_aux: Option<u8>,
    #[serde(default)]
    pub state: String,
    #[serde(flatten)]
    pub extra: Map<String, Value>,
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct NodesDocument {
    #[serde(default)]
    pub updated_at: f64,
    #[serde(default)]
    pub self_node_id: String,
    #[serde(default)]
    pub self_role: String,
    #[serde(default)]
    pub aoip_active: bool,
    #[serde(default)]
    pub nodes: Vec<NodeEntry>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NodeTarget {
    pub node_id: String,
    pub ip: IpAddr,
    pub osc_port: u16,
    pub role: String,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NodeResolveError {
    NotFound,
    SelfLoop,
    Offline,
    InvalidEndpoint,
}

impl NodeResolveError {
    pub fn as_str(&self) -> &'static str {
        match self {
            Self::NotFound => "node_not_found",
            Self::SelfLoop => "node_self_loop",
            Self::Offline => "node_offline",
            Self::InvalidEndpoint => "node_invalid_endpoint",
        }
    }
}

/// Default OSC UDP port per OLMS node role (`0` when role has no OSC surface).
pub fn default_osc_port_for_role(role: &str) -> u16 {
    match role {
        "master" | "slave-stagebox" => 3819,
        "plugin-rack" => 8098,
        _ => 0,
    }
}

struct NodesCache {
    mtime: Option<SystemTime>,
    doc: NodesDocument,
}

#[derive(Clone)]
pub struct NodesRegistry {
    path: PathBuf,
    cache: Arc<RwLock<NodesCache>>,
}

impl NodesRegistry {
    pub fn new(path: impl Into<PathBuf>) -> Self {
        let reg = Self {
            path: path.into(),
            cache: Arc::new(RwLock::new(NodesCache {
                mtime: None,
                doc: NodesDocument::default(),
            })),
        };
        reg.reload_if_changed(true);
        reg
    }

    #[allow(dead_code)]
    pub fn from_json_str(json: &str) -> Result<Self, serde_json::Error> {
        let doc: NodesDocument = serde_json::from_str(json)?;
        Ok(Self {
            path: PathBuf::new(),
            cache: Arc::new(RwLock::new(NodesCache { mtime: None, doc })),
        })
    }

    #[allow(dead_code)]
    pub fn path(&self) -> &Path {
        &self.path
    }

    /// Lazy mtime-gated reload; silently clears cache when file is absent (USB-only single-PC mode).
    pub fn reload_if_changed(&self, force: bool) -> bool {
        if self.path.as_os_str().is_empty() {
            return false;
        }
        let mtime = match std::fs::metadata(&self.path).and_then(|m| m.modified()) {
            Ok(mt) => mt,
            Err(_) => {
                if let Ok(mut guard) = self.cache.write() {
                    if guard.mtime.is_some() || !guard.doc.nodes.is_empty() {
                        guard.mtime = None;
                        guard.doc = NodesDocument::default();
                        return true;
                    }
                }
                return false;
            }
        };
        if !force {
            if let Ok(guard) = self.cache.read() {
                if guard.mtime == Some(mtime) {
                    return false;
                }
            }
        }
        let Ok(raw) = std::fs::read_to_string(&self.path) else {
            return false;
        };
        let Ok(doc) = serde_json::from_str::<NodesDocument>(&raw) else {
            return false;
        };
        if let Ok(mut guard) = self.cache.write() {
            guard.mtime = Some(mtime);
            guard.doc = doc;
            return true;
        }
        false
    }

    pub fn snapshot(&self) -> NodesDocument {
        self.reload_if_changed(false);
        self.cache
            .read()
            .map(|g| g.doc.clone())
            .unwrap_or_default()
    }

    fn entry_to_target(doc: &NodesDocument, entry: &NodeEntry) -> Result<NodeTarget, NodeResolveError> {
        if !doc.self_node_id.is_empty() && entry.node_id == doc.self_node_id {
            return Err(NodeResolveError::SelfLoop);
        }
        if entry.state != "online" && entry.state != "discovered" {
            return Err(NodeResolveError::Offline);
        }
        let ip: IpAddr = entry
            .ip
            .trim()
            .parse()
            .map_err(|_| NodeResolveError::InvalidEndpoint)?;
        if ip.is_unspecified() {
            return Err(NodeResolveError::InvalidEndpoint);
        }
        let osc_port = entry
            .osc_port
            .unwrap_or_else(|| default_osc_port_for_role(&entry.role));
        if osc_port == 0 {
            return Err(NodeResolveError::InvalidEndpoint);
        }
        Ok(NodeTarget {
            node_id: entry.node_id.clone(),
            ip,
            osc_port,
            role: entry.role.clone(),
        })
    }

    pub fn resolve_plugin_gui_target(&self, node_id: &str) -> Result<(IpAddr, u16), NodeResolveError> {
        if node_id.is_empty() {
            return Err(NodeResolveError::NotFound);
        }
        self.reload_if_changed(false);
        let guard = self.cache.read().map_err(|_| NodeResolveError::NotFound)?;
        let doc = &guard.doc;
        if !doc.self_node_id.is_empty() && node_id == doc.self_node_id {
            return Err(NodeResolveError::SelfLoop);
        }
        let entry = doc
            .nodes
            .iter()
            .find(|n| n.node_id == node_id)
            .ok_or(NodeResolveError::NotFound)?;
        if entry.state.eq_ignore_ascii_case("offline") {
            return Err(NodeResolveError::Offline);
        }
        let ip: IpAddr = entry.ip.parse().map_err(|_| NodeResolveError::InvalidEndpoint)?;
        if ip.is_unspecified() {
            return Err(NodeResolveError::InvalidEndpoint);
        }
        let port = entry
            .extra
            .get("plugin_gui_port")
            .and_then(|v| v.as_u64())
            .filter(|&p| p > 0 && p <= 65535)
            .map(|p| p as u16)
            .unwrap_or(crate::plugin_gui::DEFAULT_PLUGIN_GUI_PORT);
        Ok((ip, port))
    }

    pub fn resolve_osc_target(&self, node_id: &str) -> Result<NodeTarget, NodeResolveError> {
        if node_id.is_empty() {
            return Err(NodeResolveError::NotFound);
        }
        self.reload_if_changed(false);
        let guard = self.cache.read().map_err(|_| NodeResolveError::NotFound)?;
        let doc = &guard.doc;
        if !doc.self_node_id.is_empty() && node_id == doc.self_node_id {
            return Err(NodeResolveError::SelfLoop);
        }
        let entry = doc
            .nodes
            .iter()
            .find(|n| n.node_id == node_id)
            .ok_or(NodeResolveError::NotFound)?;
        Self::entry_to_target(doc, entry)
    }

    #[allow(dead_code)]
    pub fn find_owner_for_channel(&self, ch_one_based: u8) -> Option<NodeTarget> {
        if ch_one_based == 0 {
            return None;
        }
        self.reload_if_changed(false);
        let guard = self.cache.read().ok()?;
        let doc = &guard.doc;
        for entry in &doc.nodes {
            if entry.local_channels.contains(&ch_one_based) {
                if let Ok(target) = Self::entry_to_target(doc, entry) {
                    return Some(target);
                }
            }
        }
        None
    }

    /// Resolves the owning online `slave-stagebox` and the 1-based local Slave channel index.
    pub fn find_stagebox_channel_owner(&self, master_ch_one_based: u8) -> Option<(NodeTarget, u8)> {
        if master_ch_one_based == 0 {
            return None;
        }
        self.reload_if_changed(false);
        let guard = self.cache.read().ok()?;
        let doc = &guard.doc;
        for entry in &doc.nodes {
            if entry.role != "slave-stagebox" {
                continue;
            }
            if let Some(pos) = entry
                .local_channels
                .iter()
                .position(|&c| c == master_ch_one_based)
            {
                if let Ok(target) = Self::entry_to_target(doc, entry) {
                    return Some((target, (pos + 1) as u8));
                }
            }
        }
        None
    }

    /// Returns all currently reachable `slave-stagebox` nodes and their owned Master channel IDs.
    pub fn online_stageboxes(&self) -> Vec<(NodeTarget, Vec<u8>)> {
        self.reload_if_changed(false);
        let Ok(guard) = self.cache.read() else {
            return Vec::new();
        };
        let doc = &guard.doc;
        let mut out = Vec::new();
        for entry in &doc.nodes {
            if entry.role != "slave-stagebox" || entry.local_channels.is_empty() {
                continue;
            }
            if let Ok(target) = Self::entry_to_target(doc, entry) {
                out.push((target, entry.local_channels.clone()));
            }
        }
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::Ipv4Addr;
    use std::time::Duration;

    #[test]
    fn resolves_valid_targets_and_enforces_safety_guards() {
        let json = r#"{
            "updated_at": 100.0,
            "self_node_id": "master-01",
            "self_role": "master",
            "aoip_active": true,
            "nodes": [
                { "node_id": "master-01", "role": "master", "ip": "192.168.10.2", "state": "online" },
                { "node_id": "stage-a", "role": "slave-stagebox", "ip": "192.168.10.11", "state": "online", "local_channels": [1, 2, 3, 4] },
                { "node_id": "rack-b", "role": "plugin-rack", "ip": "192.168.10.12", "state": "discovered" },
                { "node_id": "dsp-c", "role": "dsp-node", "ip": "192.168.10.13", "state": "online", "osc_port": 0 },
                { "node_id": "stage-off", "role": "slave-stagebox", "ip": "192.168.10.14", "state": "offline" },
                { "node_id": "bad-ip", "role": "slave-stagebox", "ip": "0.0.0.0", "state": "online" }
            ]
        }"#;
        let reg = NodesRegistry::from_json_str(json).unwrap();

        let stage = reg.resolve_osc_target("stage-a").unwrap();
        assert_eq!(stage.ip, IpAddr::V4(Ipv4Addr::new(192, 168, 10, 11)));
        assert_eq!(stage.osc_port, 3819);

        let rack = reg.resolve_osc_target("rack-b").unwrap();
        assert_eq!(rack.osc_port, 8098);

        assert_eq!(reg.resolve_osc_target("master-01"), Err(NodeResolveError::SelfLoop));
        assert_eq!(reg.resolve_osc_target("missing"), Err(NodeResolveError::NotFound));
        assert_eq!(reg.resolve_osc_target("stage-off"), Err(NodeResolveError::Offline));
        assert_eq!(reg.resolve_osc_target("dsp-c"), Err(NodeResolveError::InvalidEndpoint));
        assert_eq!(reg.resolve_osc_target("bad-ip"), Err(NodeResolveError::InvalidEndpoint));

        let owner = reg.find_owner_for_channel(3).unwrap();
        assert_eq!(owner.node_id, "stage-a");
        assert!(reg.find_owner_for_channel(9).is_none());
    }

    #[test]
    fn resolves_plugin_gui_target_with_default_and_guards() {
        let json = r#"{
            "self_node_id": "master-01",
            "nodes": [
                { "node_id": "master-01", "role": "master", "ip": "192.168.10.2", "state": "online" },
                { "node_id": "rack-a", "role": "plugin-rack", "ip": "192.168.10.12", "state": "online", "plugin_gui_port": 8194 },
                { "node_id": "dsp-b", "role": "dsp-node", "ip": "192.168.10.13", "state": "online" },
                { "node_id": "off-c", "role": "plugin-rack", "ip": "192.168.10.14", "state": "offline" },
                { "node_id": "bad-d", "role": "plugin-rack", "ip": "0.0.0.0", "state": "online" }
            ]
        }"#;
        let reg = NodesRegistry::from_json_str(json).unwrap();
        let (ip_a, port_a) = reg.resolve_plugin_gui_target("rack-a").unwrap();
        assert_eq!(ip_a, IpAddr::V4(Ipv4Addr::new(192, 168, 10, 12)));
        assert_eq!(port_a, 8194);
        assert_eq!(reg.resolve_plugin_gui_target("dsp-b").unwrap().1, crate::plugin_gui::DEFAULT_PLUGIN_GUI_PORT);
        assert_eq!(reg.resolve_plugin_gui_target("master-01"), Err(NodeResolveError::SelfLoop));
        assert_eq!(reg.resolve_plugin_gui_target("off-c"), Err(NodeResolveError::Offline));
        assert_eq!(reg.resolve_plugin_gui_target("bad-d"), Err(NodeResolveError::InvalidEndpoint));
        assert_eq!(reg.resolve_plugin_gui_target("missing"), Err(NodeResolveError::NotFound));
    }

    #[test]
    fn missing_file_is_silent_and_mtime_reload_updates_targets() {
        let dir = std::env::temp_dir().join(format!("olms_nodes_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let file = dir.join("nodes.json");

        let reg = NodesRegistry::new(&file);
        assert!(reg.snapshot().nodes.is_empty());
        assert_eq!(reg.resolve_osc_target("stage-1"), Err(NodeResolveError::NotFound));

        let doc1 = r#"{"self_node_id":"m","nodes":[{"node_id":"stage-1","role":"slave-stagebox","ip":"127.0.0.1","osc_port":3819,"state":"online"}]}"#;
        std::fs::write(&file, doc1).unwrap();
        assert_eq!(reg.resolve_osc_target("stage-1").unwrap().osc_port, 3819);

        std::thread::sleep(Duration::from_millis(25));
        let doc2 = r#"{"self_node_id":"m","nodes":[{"node_id":"stage-1","role":"slave-stagebox","ip":"127.0.0.1","osc_port":4919,"state":"online"}]}"#;
        std::fs::write(&file, doc2).unwrap();
        assert_eq!(reg.resolve_osc_target("stage-1").unwrap().osc_port, 4919);

        std::fs::remove_file(&file).unwrap();
        assert!(reg.snapshot().nodes.is_empty());
        let _ = std::fs::remove_dir_all(&dir);
    }
}

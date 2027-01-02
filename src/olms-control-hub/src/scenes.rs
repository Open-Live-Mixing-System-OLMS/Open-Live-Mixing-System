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

//! Canonical blackout-safe scene storage (`/var/lib/olms/scenes/*.json`).

use std::fs::{self, File};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

use crate::protocol::{
    make_param_id, BusStateItem, ChannelStateItem, GlobalSceneState, ParamDomain, ParamField,
    SetParamPayload, MAX_BATCH_PARAMS, NUM_AUX, NUM_CHANNELS, NUM_GROUPS, NUM_MATRIX,
    NUM_MUTE_GROUPS, NUM_VCA, SCENE_FLAG_BUS_ACTIVE, SCENE_FLAG_BUS_MUTE, SCENE_FLAG_BUS_SOLO_AFL,
    SCENE_FLAG_BUS_SOLO_PFL, SCENE_FLAG_CH_MUTE, SCENE_FLAG_CH_POLARITY, SCENE_FLAG_CH_SOLO_AFL,
    SCENE_FLAG_CH_SOLO_PFL, SCENE_FLAG_CH_VSC, TOTAL_BUSES, TOTAL_CH_AUX_SENDS,
};

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ChannelSceneData {
    pub fader_gain: f32,
    pub trim_gain: f32,
    pub pan: f32,
    pub vca_mask: u16,
    pub mg_mask: u16,
    pub order: u8,
    pub mute: bool,
    pub solo_pfl: bool,
    pub solo_afl: bool,
    pub polarity_invert: bool,
    pub vsc_playback: bool,
}

impl Default for ChannelSceneData {
    fn default() -> Self {
        Self {
            fader_gain: 1.0,
            trim_gain: 1.0,
            pan: 0.0,
            vca_mask: 0,
            mg_mask: 0,
            order: 0,
            mute: false,
            solo_pfl: false,
            solo_afl: false,
            polarity_invert: false,
            vsc_playback: false,
        }
    }
}

impl From<ChannelStateItem> for ChannelSceneData {
    fn from(it: ChannelStateItem) -> Self {
        Self {
            fader_gain: it.fader_gain,
            trim_gain: it.trim_gain,
            pan: it.pan,
            vca_mask: it.vca_mask,
            mg_mask: it.mg_mask,
            order: it.order,
            mute: (it.flags & SCENE_FLAG_CH_MUTE) != 0,
            solo_pfl: (it.flags & SCENE_FLAG_CH_SOLO_PFL) != 0,
            solo_afl: (it.flags & SCENE_FLAG_CH_SOLO_AFL) != 0,
            polarity_invert: (it.flags & SCENE_FLAG_CH_POLARITY) != 0,
            vsc_playback: (it.flags & SCENE_FLAG_CH_VSC) != 0,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BusSceneData {
    pub fader_gain: f32,
    pub trim_gain: f32,
    pub pan: f32,
    pub active: bool,
    pub mute: bool,
    pub solo_pfl: bool,
    pub solo_afl: bool,
}

impl Default for BusSceneData {
    fn default() -> Self {
        Self {
            fader_gain: 1.0,
            trim_gain: 1.0,
            pan: 0.0,
            active: true,
            mute: false,
            solo_pfl: false,
            solo_afl: false,
        }
    }
}

impl From<BusStateItem> for BusSceneData {
    fn from(it: BusStateItem) -> Self {
        Self {
            fader_gain: it.fader_gain,
            trim_gain: it.trim_gain,
            pan: it.pan,
            active: (it.flags & SCENE_FLAG_BUS_ACTIVE) != 0,
            mute: (it.flags & SCENE_FLAG_BUS_MUTE) != 0,
            solo_pfl: (it.flags & SCENE_FLAG_BUS_SOLO_PFL) != 0,
            solo_afl: (it.flags & SCENE_FLAG_BUS_SOLO_AFL) != 0,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SceneDocument {
    pub schema_version: u32,
    pub id: String,
    pub name: String,
    pub created_at: u64,
    pub active_tier_ch: u32,
    pub channels: Vec<ChannelSceneData>,
    pub buses: Vec<BusSceneData>,
    pub ch_aux_sends: Vec<f32>,
    pub monitor_level_gain: f32,
    pub monitor_dim: bool,
    pub monitor_mute: bool,
    pub active_mute_groups: u16,
    pub global_pan_law: u8,
    pub vca_gain: Vec<f32>,
    pub vca_mute: Vec<bool>,
}

impl SceneDocument {
    pub fn from_engine_snapshot(
        id: String,
        name: String,
        active_tier_ch: u32,
        channels: &[ChannelStateItem],
        buses: &[BusStateItem],
        ch_aux_sends: &[f32],
        global: &GlobalSceneState,
    ) -> Self {
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        Self {
            schema_version: 1,
            id,
            name,
            created_at: now,
            active_tier_ch,
            channels: channels.iter().copied().map(ChannelSceneData::from).collect(),
            buses: buses.iter().copied().map(BusSceneData::from).collect(),
            ch_aux_sends: ch_aux_sends.to_vec(),
            monitor_level_gain: global.monitor_level_gain,
            monitor_dim: global.monitor_dim != 0,
            monitor_mute: global.monitor_mute != 0,
            active_mute_groups: global.active_mute_groups,
            global_pan_law: global.global_pan_law,
            vca_gain: global.vca_gain.to_vec(),
            vca_mute: global.vca_mute.iter().map(|&m| m != 0).collect(),
        }
    }

    /// Converts the scene into chunked `BatchParams` payloads (`<= 2048 B` each).
    pub fn to_param_batches(&self, include_pan_law: bool) -> Vec<Vec<SetParamPayload>> {
        let mut all = Vec::with_capacity(1400);
        let b = |v: bool| if v { 1.0 } else { 0.0 };

        for (i, ch) in self.channels.iter().take(NUM_CHANNELS).enumerate() {
            let idx = i as u8;
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Channel, idx, 0, ParamField::FaderGain), value: ch.fader_gain });
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Channel, idx, 0, ParamField::TrimGain), value: ch.trim_gain });
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Channel, idx, 0, ParamField::Pan), value: ch.pan });
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Channel, idx, 0, ParamField::Mute), value: b(ch.mute) });
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Channel, idx, 0, ParamField::SoloPfl), value: b(ch.solo_pfl) });
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Channel, idx, 0, ParamField::SoloAfl), value: b(ch.solo_afl) });
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Channel, idx, 0, ParamField::Polarity), value: b(ch.polarity_invert) });
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Channel, idx, 0, ParamField::VscPlayback), value: b(ch.vsc_playback) });
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Channel, idx, 0, ParamField::StripOrder), value: ch.order as f32 });
        }

        for (bi, bus) in self.buses.iter().take(TOTAL_BUSES).enumerate() {
            let (dom, idx) = if bi < NUM_AUX {
                (ParamDomain::Aux, bi as u8)
            } else if bi < NUM_AUX + NUM_GROUPS {
                (ParamDomain::Group, (bi - NUM_AUX) as u8)
            } else if bi < NUM_AUX + NUM_GROUPS + NUM_MATRIX {
                (ParamDomain::Matrix, (bi - NUM_AUX - NUM_GROUPS) as u8)
            } else {
                match bi - (NUM_AUX + NUM_GROUPS + NUM_MATRIX) {
                    0 => (ParamDomain::MainMix, 0),
                    1 => (ParamDomain::Master, 0),
                    2 => (ParamDomain::MediaA, 0),
                    3 => (ParamDomain::MediaB, 0),
                    _ => (ParamDomain::Talkback, 0),
                }
            };
            all.push(SetParamPayload { param_id: make_param_id(dom, idx, 0, ParamField::FaderGain), value: bus.fader_gain });
            all.push(SetParamPayload { param_id: make_param_id(dom, idx, 0, ParamField::TrimGain), value: bus.trim_gain });
            all.push(SetParamPayload { param_id: make_param_id(dom, idx, 0, ParamField::Pan), value: bus.pan });
            all.push(SetParamPayload { param_id: make_param_id(dom, idx, 0, ParamField::Active), value: b(bus.active) });
            all.push(SetParamPayload { param_id: make_param_id(dom, idx, 0, ParamField::Mute), value: b(bus.mute) });
            all.push(SetParamPayload { param_id: make_param_id(dom, idx, 0, ParamField::SoloPfl), value: b(bus.solo_pfl) });
            all.push(SetParamPayload { param_id: make_param_id(dom, idx, 0, ParamField::SoloAfl), value: b(bus.solo_afl) });
        }

        for (flat, &g) in self.ch_aux_sends.iter().take(TOTAL_CH_AUX_SENDS).enumerate() {
            let ch = (flat / NUM_AUX) as u8;
            let aux = (flat % NUM_AUX) as u8;
            all.push(SetParamPayload {
                param_id: make_param_id(ParamDomain::Send, ch, aux, ParamField::SendGain),
                value: g.max(0.0),
            });
        }

        all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Monitor, 0, 0, ParamField::FaderGain), value: self.monitor_level_gain });
        all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Monitor, 0, 0, ParamField::Dim), value: b(self.monitor_dim) });
        all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Monitor, 0, 0, ParamField::Mute), value: b(self.monitor_mute) });

        for v in 0..NUM_VCA.min(self.vca_gain.len()) {
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Vca, v as u8, 0, ParamField::FaderGain), value: self.vca_gain[v] });
        }
        for v in 0..NUM_VCA.min(self.vca_mute.len()) {
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Vca, v as u8, 0, ParamField::Mute), value: b(self.vca_mute[v]) });
        }
        for mg in 0..NUM_MUTE_GROUPS {
            let active = (self.active_mute_groups & (1u16 << mg)) != 0;
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::MuteGrp, mg as u8, 0, ParamField::Mute), value: b(active) });
        }
        if include_pan_law {
            all.push(SetParamPayload { param_id: make_param_id(ParamDomain::Master, 0, 0, ParamField::PanLaw), value: self.global_pan_law as f32 });
        }

        let chunk_sz = MAX_BATCH_PARAMS.min(250);
        all.chunks(chunk_sz).map(|c| c.to_vec()).collect()
    }
}

#[derive(Debug, Clone, Serialize)]
pub struct SceneMeta {
    pub id: String,
    pub name: String,
    pub created_at: u64,
    pub active_tier_ch: u32,
}

#[derive(Clone)]
pub struct SceneStore {
    dir: PathBuf,
}

impl SceneStore {
    pub fn new(dir: impl Into<PathBuf>) -> Self {
        Self { dir: dir.into() }
    }

    #[allow(dead_code)]
    pub fn dir(&self) -> &Path {
        &self.dir
    }

    pub fn validate_id(id: &str) -> bool {
        !id.is_empty()
            && id.len() <= 64
            && id.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
    }

    fn path_for(&self, id: &str) -> Result<PathBuf, String> {
        if !Self::validate_id(id) {
            return Err("invalid scene id".to_string());
        }
        Ok(self.dir.join(format!("{id}.json")))
    }

    /// Blackout-safe atomic save: write `.tmp` -> `sync_all` -> `rename` -> fsync dir.
    pub fn save(&self, scene: &SceneDocument) -> Result<(), String> {
        let target = self.path_for(&scene.id)?;
        fs::create_dir_all(&self.dir).map_err(|e| format!("mkdir scenes: {e}"))?;
        let tmp = self.dir.join(format!("{}.json.tmp", scene.id));
        let json = serde_json::to_vec_pretty(scene).map_err(|e| format!("serialize: {e}"))?;
        {
            let mut f = File::create(&tmp).map_err(|e| format!("create tmp: {e}"))?;
            f.write_all(&json).map_err(|e| format!("write tmp: {e}"))?;
            f.sync_all().map_err(|e| format!("fsync tmp: {e}"))?;
        }
        fs::rename(&tmp, &target).map_err(|e| format!("rename: {e}"))?;
        if let Ok(d) = File::open(&self.dir) {
            let _ = d.sync_all();
        }
        Ok(())
    }

    pub fn load(&self, id: &str) -> Result<SceneDocument, String> {
        let target = self.path_for(id)?;
        let raw = fs::read_to_string(&target).map_err(|e| format!("read scene: {e}"))?;
        serde_json::from_str(&raw).map_err(|e| format!("parse scene: {e}"))
    }

    pub fn delete(&self, id: &str) -> Result<(), String> {
        let target = self.path_for(id)?;
        fs::remove_file(&target).map_err(|e| format!("delete scene: {e}"))
    }

    pub fn list(&self) -> Vec<SceneMeta> {
        let mut out = Vec::new();
        let Ok(rd) = fs::read_dir(&self.dir) else {
            return out;
        };
        for entry in rd.flatten() {
            let p = entry.path();
            if p.extension().and_then(|e| e.to_str()) != Some("json") {
                continue;
            }
            if let Ok(raw) = fs::read_to_string(&p) {
                if let Ok(doc) = serde_json::from_str::<SceneDocument>(&raw) {
                    out.push(SceneMeta {
                        id: doc.id,
                        name: doc.name,
                        created_at: doc.created_at,
                        active_tier_ch: doc.active_tier_ch,
                    });
                }
            }
        }
        out.sort_by(|a, b| a.id.cmp(&b.id));
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn atomic_save_load_delete_and_traversal_guard() {
        let tmp = std::env::temp_dir().join(format!("olms_scenes_test_{}", std::process::id()));
        let _ = fs::remove_dir_all(&tmp);
        let store = SceneStore::new(&tmp);

        assert!(!SceneStore::validate_id("../evil"));
        assert!(!SceneStore::validate_id("a/b"));
        assert!(SceneStore::validate_id("show_01-opener"));

        let mut ch = vec![ChannelStateItem::default(); NUM_CHANNELS];
        ch[0].fader_gain = 0.66;
        let buses = vec![BusStateItem::default(); TOTAL_BUSES];
        let mut sends = vec![0.0f32; TOTAL_CH_AUX_SENDS];
        sends[2 * NUM_AUX + 3] = 0.42;
        let gs = GlobalSceneState::default();

        let doc = SceneDocument::from_engine_snapshot(
            "scene_01".to_string(),
            "Opener".to_string(),
            48,
            &ch,
            &buses,
            &sends,
            &gs,
        );
        store.save(&doc).unwrap();
        let loaded = store.load("scene_01").unwrap();
        assert!((loaded.channels[0].fader_gain - 0.66).abs() < 1e-5);
        assert!((loaded.ch_aux_sends[2 * NUM_AUX + 3] - 0.42).abs() < 1e-5);
        assert_eq!(store.list().len(), 1);

        let batches = loaded.to_param_batches(false);
        assert!(!batches.is_empty());
        for batch in &batches {
            assert!(batch.len() * std::mem::size_of::<SetParamPayload>() <= 2048);
        }

        store.delete("scene_01").unwrap();
        assert!(store.list().is_empty());
        let _ = fs::remove_dir_all(&tmp);
    }
}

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

//! `/etc/olms/auth.json` RBAC enforcement matching `architecture/contracts/osc-lua-api.md`.

use std::collections::HashMap;
use std::net::IpAddr;
use std::path::{Path, PathBuf};
use std::sync::{Arc, RwLock};
use std::time::SystemTime;

use serde::{Deserialize, Serialize};
use serde_json::{Map, Value};

use crate::protocol::{
    param_domain, param_field, param_strip, param_sub, EngineMode, ParamDomain, ParamField,
};

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum Role {
    Master,
    Musician,
    Foh,
    Monitor,
    #[serde(other)]
    Unknown,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct AuthUserRecord {
    #[serde(default)]
    pub password: String,
    pub role: Role,
    #[serde(default)]
    pub aux_sends: Vec<u8>,
    #[serde(default)]
    pub visible_channels: Vec<u8>,
    #[serde(default)]
    pub token: String,
    /// Preserves forward-compatible X-OLMS / ADR-014 extension fields untouched.
    #[serde(flatten)]
    pub extra: Map<String, Value>,
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct AuthFile {
    #[serde(default)]
    pub users: HashMap<String, AuthUserRecord>,
    #[serde(default)]
    pub roles: HashMap<String, Vec<String>>,
    #[serde(flatten)]
    pub extra: Map<String, Value>,
}

#[derive(Debug, Clone, Serialize)]
pub struct Session {
    pub username: String,
    pub role: Role,
    pub aux_sends: Vec<u8>,
    pub visible_channels: Vec<u8>,
    pub token: String,
}

impl Session {
    pub fn local_master() -> Self {
        Self {
            username: "local-master".to_string(),
            role: Role::Master,
            aux_sends: (1..=16).collect(),
            visible_channels: Vec::new(),
            token: "local-loopback".to_string(),
        }
    }

    pub fn is_master(&self) -> bool {
        self.role == Role::Master
    }

    pub fn can_see_channel(&self, ch_zero_based: u8) -> bool {
        if self.is_master() || self.visible_channels.is_empty() {
            return true;
        }
        self.visible_channels.contains(&(ch_zero_based.saturating_add(1)))
    }

    pub fn can_access_aux(&self, aux_zero_based: u8) -> bool {
        if self.is_master() {
            return true;
        }
        self.aux_sends.contains(&(aux_zero_based.saturating_add(1)))
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AuthError {
    InvalidCredentials,
    Unauthorized,
    LockedInShowMode,
    InvalidParam,
}

impl AuthError {
    pub fn as_str(&self) -> &'static str {
        match self {
            Self::InvalidCredentials => "invalid_credentials",
            Self::Unauthorized => "unauthorized",
            Self::LockedInShowMode => "locked_in_show_mode",
            Self::InvalidParam => "invalid_param",
        }
    }
}

struct InnerState {
    data: AuthFile,
    mtime: Option<SystemTime>,
}

#[derive(Clone)]
pub struct AuthManager {
    path: PathBuf,
    inner: Arc<RwLock<InnerState>>,
}

impl AuthManager {
    pub fn new(path: impl Into<PathBuf>) -> Self {
        let p = path.into();
        let mgr = Self {
            path: p,
            inner: Arc::new(RwLock::new(InnerState {
                data: AuthFile::default(),
                mtime: None,
            })),
        };
        let _ = mgr.reload_if_changed(true);
        mgr
    }

    #[cfg(test)]
    pub fn from_json_str(json: &str) -> Result<Self, serde_json::Error> {
        let data: AuthFile = serde_json::from_str(json)?;
        Ok(Self {
            path: PathBuf::from("/nonexistent/auth.json"),
            inner: Arc::new(RwLock::new(InnerState { data, mtime: None })),
        })
    }

    #[allow(dead_code)]
    pub fn path(&self) -> &Path {
        &self.path
    }

    pub fn reload_if_changed(&self, force: bool) -> bool {
        let mtime = std::fs::metadata(&self.path).and_then(|m| m.modified()).ok();
        if !force {
            let guard = self.inner.read().unwrap();
            if guard.mtime == mtime {
                return false;
            }
        }
        let Ok(raw) = std::fs::read_to_string(&self.path) else {
            return false;
        };
        let Ok(parsed) = serde_json::from_str::<AuthFile>(&raw) else {
            return false;
        };
        let mut guard = self.inner.write().unwrap();
        guard.data = parsed;
        guard.mtime = mtime;
        true
    }

    pub fn is_loopback(ip: IpAddr) -> bool {
        match ip {
            IpAddr::V4(v4) => v4.is_loopback(),
            IpAddr::V6(v6) => {
                v6.is_loopback() || v6.to_ipv4_mapped().map(|m| m.is_loopback()).unwrap_or(false)
            }
        }
    }

    pub fn authenticate_password(&self, username: &str, password: &str) -> Result<Session, AuthError> {
        let guard = self.inner.read().unwrap();
        let rec = guard.data.users.get(username).ok_or(AuthError::InvalidCredentials)?;
        if !ct_eq(rec.password.as_bytes(), password.as_bytes()) {
            return Err(AuthError::InvalidCredentials);
        }
        if rec.role == Role::Unknown {
            return Err(AuthError::Unauthorized);
        }
        Ok(Session {
            username: username.to_string(),
            role: rec.role.clone(),
            aux_sends: rec.aux_sends.clone(),
            visible_channels: rec.visible_channels.clone(),
            token: rec.token.clone(),
        })
    }

    pub fn authenticate_token(&self, token: &str) -> Result<Session, AuthError> {
        if token.is_empty() {
            return Err(AuthError::InvalidCredentials);
        }
        let guard = self.inner.read().unwrap();
        for (username, rec) in &guard.data.users {
            if !rec.token.is_empty() && ct_eq(rec.token.as_bytes(), token.as_bytes()) {
                if rec.role == Role::Unknown {
                    return Err(AuthError::Unauthorized);
                }
                return Ok(Session {
                    username: username.clone(),
                    role: rec.role.clone(),
                    aux_sends: rec.aux_sends.clone(),
                    visible_channels: rec.visible_channels.clone(),
                    token: rec.token.clone(),
                });
            }
        }
        Err(AuthError::InvalidCredentials)
    }

    #[allow(dead_code)]
    pub fn authorize_param(
        &self,
        session: &Session,
        param_id: u32,
        mode: EngineMode,
    ) -> Result<(), AuthError> {
        self.authorize_param_with_aux_mask(session, param_id, mode, 0xFFFF)
    }

    pub fn authorize_param_with_aux_mask(
        &self,
        session: &Session,
        param_id: u32,
        mode: EngineMode,
        aux_mon_mask: u16,
    ) -> Result<(), AuthError> {
        let dom = param_domain(param_id).ok_or(AuthError::InvalidParam)?;
        let field = param_field(param_id).ok_or(AuthError::InvalidParam)?;
        let strip = param_strip(param_id);
        let sub = param_sub(param_id);

        if session.is_master() {
            if mode == EngineMode::Show && field == ParamField::PanLaw {
                return Err(AuthError::LockedInShowMode);
            }
            return Ok(());
        }

        // ADR-014 Dual-Engineer blind desk isolation with per-Aux FOH/MON ownership
        // (aux_mon_mask bit a: 1=MON, 0=FOH; Master retains Supervisor takeover).
        if session.role == Role::Foh {
            return match dom {
                ParamDomain::Channel => match field {
                    ParamField::MonSplit | ParamField::MonMuteLinked | ParamField::AuxTapPoint => {
                        Err(AuthError::Unauthorized)
                    }
                    _ => Ok(()),
                },
                ParamDomain::Aux => {
                    if strip < 16 && (aux_mon_mask & (1u16 << strip)) == 0 {
                        Ok(())
                    } else {
                        Err(AuthError::Unauthorized)
                    }
                }
                ParamDomain::Send => {
                    if field == ParamField::SendGain && sub < 16 && (aux_mon_mask & (1u16 << sub)) == 0 {
                        Ok(())
                    } else {
                        Err(AuthError::Unauthorized)
                    }
                }
                ParamDomain::Group
                | ParamDomain::Matrix
                | ParamDomain::MainMix
                | ParamDomain::Master
                | ParamDomain::MediaA
                | ParamDomain::MediaB
                | ParamDomain::Talkback
                | ParamDomain::Monitor
                | ParamDomain::Vca
                | ParamDomain::MuteGrp => {
                    if mode == EngineMode::Show && field == ParamField::PanLaw {
                        Err(AuthError::LockedInShowMode)
                    } else {
                        Ok(())
                    }
                }
                ParamDomain::Console => {
                    if field == ParamField::IntercomFohToMon {
                        Ok(())
                    } else {
                        Err(AuthError::Unauthorized)
                    }
                }
                ParamDomain::MonChannel
                | ParamDomain::MonitorB
                | ParamDomain::TalkbackB => Err(AuthError::Unauthorized),
            };
        }

        if session.role == Role::Monitor {
            return match dom {
                ParamDomain::Aux => {
                    if strip < 16 && (aux_mon_mask & (1u16 << strip)) != 0 {
                        Ok(())
                    } else {
                        Err(AuthError::Unauthorized)
                    }
                }
                ParamDomain::Send => {
                    if field == ParamField::SendGain && sub < 16 && (aux_mon_mask & (1u16 << sub)) != 0 {
                        Ok(())
                    } else {
                        Err(AuthError::Unauthorized)
                    }
                }
                ParamDomain::MonChannel
                | ParamDomain::MonitorB
                | ParamDomain::TalkbackB
                | ParamDomain::MuteGrp => Ok(()),
                ParamDomain::Console => match field {
                    ParamField::IntercomMonToFoh | ParamField::FxAuxSend => Ok(()),
                    _ => Err(AuthError::Unauthorized),
                },
                ParamDomain::Channel
                | ParamDomain::Group
                | ParamDomain::Matrix
                | ParamDomain::MainMix
                | ParamDomain::Master
                | ParamDomain::MediaA
                | ParamDomain::MediaB
                | ParamDomain::Talkback
                | ParamDomain::Monitor
                | ParamDomain::Vca => Err(AuthError::Unauthorized),
            };
        }

        if session.role != Role::Musician {
            return Err(AuthError::Unauthorized);
        }

        match dom {
            ParamDomain::Send => {
                if field != ParamField::SendGain {
                    return Err(AuthError::Unauthorized);
                }
                if !session.can_access_aux(sub) || !session.can_see_channel(strip) {
                    return Err(AuthError::Unauthorized);
                }
                Ok(())
            }
            ParamDomain::Aux => {
                if !session.can_access_aux(strip) {
                    return Err(AuthError::Unauthorized);
                }
                match field {
                    ParamField::FaderGain | ParamField::Mute => Ok(()),
                    _ => Err(AuthError::Unauthorized),
                }
            }
            _ => Err(AuthError::Unauthorized),
        }
    }

    pub fn authorize_master_only(&self, session: &Session) -> Result<(), AuthError> {
        if session.is_master() {
            Ok(())
        } else {
            Err(AuthError::Unauthorized)
        }
    }

    #[allow(dead_code)]
    pub fn authorize_structural(&self, session: &Session, mode: EngineMode) -> Result<(), AuthError> {
        if !session.is_master() {
            return Err(AuthError::Unauthorized);
        }
        if mode == EngineMode::Show {
            return Err(AuthError::LockedInShowMode);
        }
        Ok(())
    }
}

/// Constant-time byte slice equality check.
fn ct_eq(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut diff: u8 = 0;
    for (x, y) in a.iter().zip(b.iter()) {
        diff |= x ^ y;
    }
    diff == 0
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::protocol::make_param_id;

    const SAMPLE_AUTH: &str = r#"{
        "users": {
            "admin": {
                "password": "secret",
                "role": "master",
                "token": "tok_master",
                "future_ext": {"mode": "dual"}
            },
            "mus1": {
                "password": "pw1",
                "role": "musician",
                "aux_sends": [1, 2],
                "visible_channels": [1, 2, 5],
                "token": "tok_mus1"
            }
        },
        "roles": {
            "master": ["full_ui_access"],
            "musician": ["monitor_mix_only"]
        }
    }"#;

    #[test]
    fn rbac_master_and_musician_enforced() {
        let mgr = AuthManager::from_json_str(SAMPLE_AUTH).unwrap();
        let master = mgr.authenticate_password("admin", "secret").unwrap();
        let mus = mgr.authenticate_token("tok_mus1").unwrap();
        assert!(mgr.authenticate_password("admin", "wrong").is_err());

        let ch_fader = make_param_id(ParamDomain::Channel, 0, 0, ParamField::FaderGain);
        let pan_law = make_param_id(ParamDomain::Master, 0, 0, ParamField::PanLaw);
        assert!(mgr.authorize_param(&master, ch_fader, EngineMode::Show).is_ok());
        assert_eq!(
            mgr.authorize_param(&master, pan_law, EngineMode::Show),
            Err(AuthError::LockedInShowMode)
        );
        assert!(mgr.authorize_param(&master, pan_law, EngineMode::Config).is_ok());

        let ok_send = make_param_id(ParamDomain::Send, 0, 0, ParamField::SendGain);
        let bad_ch = make_param_id(ParamDomain::Send, 2, 0, ParamField::SendGain);
        let bad_aux = make_param_id(ParamDomain::Send, 0, 2, ParamField::SendGain);
        let mst_fader = make_param_id(ParamDomain::Master, 0, 0, ParamField::FaderGain);
        let ok_aux_fdr = make_param_id(ParamDomain::Aux, 1, 0, ParamField::FaderGain);
        let bad_aux_fdr = make_param_id(ParamDomain::Aux, 2, 0, ParamField::FaderGain);

        assert!(mgr.authorize_param(&mus, ok_send, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&mus, bad_ch, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&mus, bad_aux, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&mus, mst_fader, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&mus, ok_aux_fdr, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&mus, bad_aux_fdr, EngineMode::Show).is_err());
        assert!(mgr.authorize_master_only(&mus).is_err());
    }

    #[test]
    fn preserves_unknown_extension_fields() {
        let parsed: AuthFile = serde_json::from_str(SAMPLE_AUTH).unwrap();
        let admin = parsed.users.get("admin").unwrap();
        assert!(admin.extra.contains_key("future_ext"));
    }
    #[test]
    fn rbac_dual_engineer_blind_isolation() {
        let json = r#"{
            "users": {
                "admin": { "password": "pw", "role": "master", "token": "t_master" },
                "foh1": { "password": "pw", "role": "foh", "token": "t_foh" },
                "mon1": { "password": "pw", "role": "monitor", "token": "t_mon" }
            },
            "roles": { "master": [], "foh": [], "monitor": [] }
        }"#;
        let mgr = AuthManager::from_json_str(json).unwrap();
        let master = mgr.authenticate_token("t_master").unwrap();
        let foh = mgr.authenticate_token("t_foh").unwrap();
        let mon = mgr.authenticate_token("t_mon").unwrap();

        let ch_fader = make_param_id(ParamDomain::Channel, 0, 0, ParamField::FaderGain);
        let mon_fader = make_param_id(ParamDomain::MonChannel, 0, 0, ParamField::FaderGain);
        let aux_fader = make_param_id(ParamDomain::Aux, 0, 0, ParamField::FaderGain);
        let send_g = make_param_id(ParamDomain::Send, 0, 0, ParamField::SendGain);
        let master_f = make_param_id(ParamDomain::Master, 0, 0, ParamField::FaderGain);
        let tb_a = make_param_id(ParamDomain::Talkback, 0, 0, ParamField::Mute);
        let tb_b = make_param_id(ParamDomain::TalkbackB, 0, 0, ParamField::Mute);
        let mon_a = make_param_id(ParamDomain::Monitor, 0, 0, ParamField::FaderGain);
        let mon_b = make_param_id(ParamDomain::MonitorB, 0, 0, ParamField::FaderGain);
        let mg = make_param_id(ParamDomain::MuteGrp, 0, 0, ParamField::Mute);
        let ic_f2m = make_param_id(ParamDomain::Console, 0, 0, ParamField::IntercomFohToMon);
        let ic_m2f = make_param_id(ParamDomain::Console, 0, 0, ParamField::IntercomMonToFoh);
        let cmode = make_param_id(ParamDomain::Console, 0, 0, ParamField::ConsoleMode);

        // FOH desk allowed vs denied
        assert!(mgr.authorize_param(&foh, ch_fader, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&foh, master_f, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&foh, tb_a, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&foh, mon_a, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&foh, mg, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&foh, ic_f2m, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&foh, mon_fader, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&foh, aux_fader, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&foh, send_g, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&foh, tb_b, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&foh, mon_b, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&foh, ic_m2f, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&foh, cmode, EngineMode::Config).is_err());

        // MON desk allowed vs denied
        assert!(mgr.authorize_param(&mon, mon_fader, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&mon, aux_fader, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&mon, send_g, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&mon, tb_b, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&mon, mon_b, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&mon, mg, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&mon, ic_m2f, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&mon, ch_fader, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&mon, master_f, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&mon, tb_a, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&mon, mon_a, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&mon, ic_f2m, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&mon, cmode, EngineMode::Config).is_err());

        // Master Supervisor takeover
        assert!(mgr.authorize_param(&master, mon_fader, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&master, ch_fader, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&master, cmode, EngineMode::Config).is_ok());
    }

    #[test]
    fn rbac_per_aux_foh_mon_ownership() {
        let json = r#"{
            "users": {
                "admin": { "password": "pw", "role": "master", "token": "t_master" },
                "foh1": { "password": "pw", "role": "foh", "token": "t_foh" },
                "mon1": { "password": "pw", "role": "monitor", "token": "t_mon" }
            },
            "roles": { "master": [], "foh": [], "monitor": [] }
        }"#;
        let mgr = AuthManager::from_json_str(json).unwrap();
        let master = mgr.authenticate_token("t_master").unwrap();
        let foh = mgr.authenticate_token("t_foh").unwrap();
        let mon = mgr.authenticate_token("t_mon").unwrap();

        // 0x0FFF: Aux 1..12 (idx 0..11) -> MON, Aux 13..16 (idx 12..15) -> FOH
        let mask: u16 = 0x0FFF;
        let aux1_fader = make_param_id(ParamDomain::Aux, 0, 0, ParamField::FaderGain);
        let aux13_fader = make_param_id(ParamDomain::Aux, 12, 0, ParamField::FaderGain);
        let send_aux1 = make_param_id(ParamDomain::Send, 0, 0, ParamField::SendGain);
        let send_aux13 = make_param_id(ParamDomain::Send, 0, 12, ParamField::SendGain);
        let assign_aux13 = make_param_id(ParamDomain::Console, 12, 0, ParamField::AuxAssignMon);

        // FOH owns Aux 13..16 only
        assert!(mgr.authorize_param_with_aux_mask(&foh, aux13_fader, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&foh, send_aux13, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&foh, aux1_fader, EngineMode::Show, mask).is_err());
        assert!(mgr.authorize_param_with_aux_mask(&foh, send_aux1, EngineMode::Show, mask).is_err());
        assert!(mgr.authorize_param_with_aux_mask(&foh, assign_aux13, EngineMode::Config, mask).is_err());

        // MON owns Aux 1..12 only
        assert!(mgr.authorize_param_with_aux_mask(&mon, aux1_fader, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&mon, send_aux1, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&mon, aux13_fader, EngineMode::Show, mask).is_err());
        assert!(mgr.authorize_param_with_aux_mask(&mon, send_aux13, EngineMode::Show, mask).is_err());
        assert!(mgr.authorize_param_with_aux_mask(&mon, assign_aux13, EngineMode::Config, mask).is_err());

        // Master Supervisor accesses all Auxes & ownership mask
        assert!(mgr.authorize_param_with_aux_mask(&master, aux1_fader, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&master, aux13_fader, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&master, assign_aux13, EngineMode::Config, mask).is_ok());
    }

}

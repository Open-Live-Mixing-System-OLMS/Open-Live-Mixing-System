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

    pub fn authorize_param(
        &self,
        session: &Session,
        param_id: u32,
        mode: EngineMode,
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
}

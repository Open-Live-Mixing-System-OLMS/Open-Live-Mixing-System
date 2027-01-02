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

//! `/etc/olms/auth.json` RBAC & single-field passcode login matching `osc-lua-api.md` §3.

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

pub const DEFAULT_MASTER_PASSCODE: &str = "0000";

fn default_true() -> bool {
    true
}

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

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum ActiveDesk {
    Master,
    Foh,
    Monitor,
}

impl ActiveDesk {
    pub fn parse(raw: &str) -> Option<Self> {
        match raw.trim().to_ascii_lowercase().as_str() {
            "master" | "supervisor" => Some(Self::Master),
            "foh" => Some(Self::Foh),
            "monitor" | "mon" => Some(Self::Monitor),
            _ => None,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct AuthUserRecord {
    #[serde(default)]
    pub label: String,
    #[serde(default)]
    pub passcode: Option<String>,
    /// Transitional compatibility alias for legacy `password` field.
    #[serde(default)]
    pub password: String,
    #[serde(default = "default_true")]
    pub enabled: bool,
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

impl AuthUserRecord {
    pub fn effective_passcode(&self) -> &str {
        if let Some(ref pc) = self.passcode {
            return pc.as_str();
        }
        self.password.as_str()
    }

    pub fn display_label(&self, fallback_username: &str) -> String {
        let trimmed = self.label.trim();
        if trimmed.is_empty() {
            fallback_username.to_string()
        } else {
            trimmed.to_string()
        }
    }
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
    pub label: String,
    pub role: Role,
    pub active_desk: ActiveDesk,
    pub aux_sends: Vec<u8>,
    pub visible_channels: Vec<u8>,
    pub token: String,
}

impl Session {
    pub fn local_master() -> Self {
        Self {
            username: "local-master".to_string(),
            label: "Master (Local)".to_string(),
            role: Role::Master,
            active_desk: ActiveDesk::Master,
            aux_sends: (1..=16).collect(),
            visible_channels: Vec::new(),
            token: "local-loopback".to_string(),
        }
    }

    fn from_record(username: &str, rec: &AuthUserRecord) -> Self {
        let active_desk = match rec.role {
            Role::Foh => ActiveDesk::Foh,
            Role::Monitor => ActiveDesk::Monitor,
            _ => ActiveDesk::Master,
        };
        Self {
            username: username.to_string(),
            label: rec.display_label(username),
            role: rec.role.clone(),
            active_desk,
            aux_sends: rec.aux_sends.clone(),
            visible_channels: rec.visible_channels.clone(),
            token: rec.token.clone(),
        }
    }

    pub fn is_master(&self) -> bool {
        self.role == Role::Master
    }

    pub fn can_switch_desk(&self) -> bool {
        self.is_master()
    }

    pub fn can_see_master(&self) -> bool {
        matches!(self.role, Role::Master | Role::Foh)
    }

    /// ADR-014 shared physical input stage readout (ADC Clip/Preamp) for engineering desks only.
    pub fn can_see_shared_adc_clip(&self) -> bool {
        matches!(self.role, Role::Master | Role::Foh | Role::Monitor)
    }

    pub fn can_see_channel(&self, ch_zero_based: u8) -> bool {
        if matches!(self.role, Role::Master | Role::Foh | Role::Monitor) {
            return true;
        }
        if self.visible_channels.is_empty() {
            return true;
        }
        self.visible_channels
            .contains(&(ch_zero_based.saturating_add(1)))
    }

    #[allow(dead_code)]
    pub fn can_access_aux(&self, aux_zero_based: u8) -> bool {
        self.can_access_aux_with_mask(aux_zero_based, 0xFFFF)
    }

    pub fn can_access_aux_with_mask(&self, aux_zero_based: u8, aux_mon_mask: u16) -> bool {
        if aux_zero_based >= 16 {
            return false;
        }
        match self.role {
            Role::Master => true,
            Role::Foh => (aux_mon_mask & (1u16 << aux_zero_based)) == 0,
            Role::Monitor => (aux_mon_mask & (1u16 << aux_zero_based)) != 0,
            Role::Musician => self.aux_sends.contains(&(aux_zero_based.saturating_add(1))),
            Role::Unknown => false,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AuthError {
    InvalidCredentials,
    Unauthorized,
    LockedInShowMode,
    InvalidParam,
    RoleDormantInSingleMode,
    AccountDisabled,
    DuplicatePasscode,
}

impl AuthError {
    pub fn as_str(&self) -> &'static str {
        match self {
            Self::InvalidCredentials => "invalid_credentials",
            Self::Unauthorized => "unauthorized",
            Self::LockedInShowMode => "locked_in_show_mode",
            Self::InvalidParam => "invalid_param",
            Self::RoleDormantInSingleMode => "role_dormant_in_single_mode",
            Self::AccountDisabled => "account_disabled",
            Self::DuplicatePasscode => "duplicate_passcode",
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
                v6.is_loopback()
                    || v6
                        .to_ipv4_mapped()
                        .map(|m| m.is_loopback())
                        .unwrap_or(false)
            }
        }
    }

    /// Returns true if any enabled `master` account still uses the initial default passcode `"0000"`.
    pub fn is_default_master_passcode(&self) -> bool {
        let guard = self.inner.read().unwrap();
        guard.data.users.values().any(|rec| {
            rec.enabled
                && rec.role == Role::Master
                && rec.effective_passcode() == DEFAULT_MASTER_PASSCODE
        })
    }

    fn validate_session_for_mode(
        rec: &AuthUserRecord,
        username: &str,
        dual_engineer_active: bool,
    ) -> Result<Session, AuthError> {
        if !rec.enabled {
            return Err(AuthError::AccountDisabled);
        }
        match rec.role {
            Role::Unknown => return Err(AuthError::Unauthorized),
            Role::Foh | Role::Monitor if !dual_engineer_active => {
                return Err(AuthError::RoleDormantInSingleMode);
            }
            Role::Musician if rec.aux_sends.is_empty() => {
                return Err(AuthError::Unauthorized);
            }
            _ => {}
        }
        Ok(Session::from_record(username, rec))
    }

    /// Primary single-field Passcode / PIN login (osc-lua-api.md §3).
    pub fn authenticate_passcode(
        &self,
        passcode: &str,
        dual_engineer_active: bool,
    ) -> Result<Session, AuthError> {
        if passcode.is_empty() {
            return Err(AuthError::InvalidCredentials);
        }
        let guard = self.inner.read().unwrap();
        let mut matched: Option<(&str, &AuthUserRecord)> = None;
        let mut match_count: usize = 0;

        // Constant-time scan over every enabled account so timing leaks neither user nor match position.
        for (username, rec) in &guard.data.users {
            if !rec.enabled {
                continue;
            }
            let eff = rec.effective_passcode();
            if !eff.is_empty() && ct_eq(eff.as_bytes(), passcode.as_bytes()) {
                match_count += 1;
                matched = Some((username.as_str(), rec));
            }
        }
        if match_count > 1 {
            return Err(AuthError::DuplicatePasscode);
        }
        let Some((username, rec)) = matched else {
            return Err(AuthError::InvalidCredentials);
        };
        Self::validate_session_for_mode(rec, username, dual_engineer_active)
    }

    /// Transitional legacy username+password compatibility wrapper.
    pub fn authenticate_password(
        &self,
        username: &str,
        password: &str,
        dual_engineer_active: bool,
    ) -> Result<Session, AuthError> {
        let guard = self.inner.read().unwrap();
        let rec = guard
            .data
            .users
            .get(username)
            .ok_or(AuthError::InvalidCredentials)?;
        if !rec.enabled {
            return Err(AuthError::AccountDisabled);
        }
        let eff = rec.effective_passcode();
        if eff.is_empty() || !ct_eq(eff.as_bytes(), password.as_bytes()) {
            return Err(AuthError::InvalidCredentials);
        }
        Self::validate_session_for_mode(rec, username, dual_engineer_active)
    }

    pub fn authenticate_token(
        &self,
        token: &str,
        dual_engineer_active: bool,
    ) -> Result<Session, AuthError> {
        if token.is_empty() {
            return Err(AuthError::InvalidCredentials);
        }
        let guard = self.inner.read().unwrap();
        for (username, rec) in &guard.data.users {
            if !rec.token.is_empty() && ct_eq(rec.token.as_bytes(), token.as_bytes()) {
                return Self::validate_session_for_mode(rec, username, dual_engineer_active);
            }
        }
        Err(AuthError::InvalidCredentials)
    }

    #[cfg(test)]
    pub fn authorize_param(
        &self,
        session: &Session,
        param_id: u32,
        mode: EngineMode,
    ) -> Result<(), AuthError> {
        self.authorize_param_with_context(session, param_id, mode, 0xFFFF, true)
    }

    #[cfg(test)]
    pub fn authorize_param_with_aux_mask(
        &self,
        session: &Session,
        param_id: u32,
        mode: EngineMode,
        aux_mon_mask: u16,
    ) -> Result<(), AuthError> {
        self.authorize_param_with_context(session, param_id, mode, aux_mon_mask, true)
    }

    pub fn authorize_param_with_context(
        &self,
        session: &Session,
        param_id: u32,
        mode: EngineMode,
        aux_mon_mask: u16,
        dual_engineer_active: bool,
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

        // ADR-014: foh and monitor roles are strictly dormant/rejected in Single Engineer mode.
        if matches!(session.role, Role::Foh | Role::Monitor) && !dual_engineer_active {
            return Err(AuthError::RoleDormantInSingleMode);
        }

        if session.role == Role::Foh {
            return match dom {
                ParamDomain::Channel => match field {
                    ParamField::MonSplit
                    | ParamField::MonMuteLinked
                    | ParamField::AuxTapPoint
                    | ParamField::SlaveTapPoint => Err(AuthError::Unauthorized),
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
                    if field == ParamField::SendGain
                        && sub < 16
                        && (aux_mon_mask & (1u16 << sub)) == 0
                    {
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
                ParamDomain::Fx => Ok(()),
                ParamDomain::Console => {
                    if field == ParamField::IntercomFohToMon || field == ParamField::GlobalBpm {
                        Ok(())
                    } else {
                        Err(AuthError::Unauthorized)
                    }
                }
                ParamDomain::MonChannel | ParamDomain::MonitorB | ParamDomain::TalkbackB => {
                    Err(AuthError::Unauthorized)
                }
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
                    if field == ParamField::SendGain
                        && sub < 16
                        && (aux_mon_mask & (1u16 << sub)) != 0
                    {
                        Ok(())
                    } else {
                        Err(AuthError::Unauthorized)
                    }
                }
                ParamDomain::MonChannel
                | ParamDomain::MonitorB
                | ParamDomain::TalkbackB
                | ParamDomain::MuteGrp => Ok(()),
                ParamDomain::Fx => Ok(()),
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
                if !session.can_access_aux_with_mask(sub, 0xFFFF)
                    || !session.can_see_channel(strip)
                {
                    return Err(AuthError::Unauthorized);
                }
                Ok(())
            }
            ParamDomain::Aux => {
                if !session.can_access_aux_with_mask(strip, 0xFFFF) {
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

    pub fn authorize_tempo_control(&self, session: &Session, dual_engineer_active: bool) -> Result<(), AuthError> {
        if session.is_master() {
            return Ok(());
        }
        if session.role == Role::Foh && dual_engineer_active {
            return Ok(());
        }
        Err(AuthError::Unauthorized)
    }

    pub fn authorize_fx_tempo(
        &self,
        session: &Session,
        slot: u8,
        fx_mon_mask: u8,
        dual_engineer_active: bool,
    ) -> Result<(), AuthError> {
        if slot >= 8 {
            return Err(AuthError::InvalidParam);
        }
        if session.is_master() {
            return Ok(());
        }
        if !dual_engineer_active {
            return Err(AuthError::RoleDormantInSingleMode);
        }
        let is_mon = (fx_mon_mask & (1u8 << slot)) != 0;
        match session.role {
            Role::Foh if !is_mon => Ok(()),
            Role::Monitor if is_mon => Ok(()),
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
    pub fn authorize_structural(
        &self,
        session: &Session,
        mode: EngineMode,
    ) -> Result<(), AuthError> {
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

    const CANONICAL_AUTH: &str = r#"{
        "users": {
            "admin": {
                "label": "Master",
                "passcode": "0000",
                "role": "master",
                "enabled": true,
                "token": "tok_master",
                "future_ext": {"mode": "dual"}
            },
            "foh": {
                "label": "FOH",
                "passcode": "1000",
                "role": "foh",
                "enabled": true,
                "token": "tok_foh"
            },
            "monitor": {
                "label": "Monitor",
                "passcode": "2000",
                "role": "monitor",
                "enabled": true,
                "token": "tok_mon"
            },
            "user_1": {
                "label": "Aux 1 (Example)",
                "passcode": "",
                "role": "musician",
                "enabled": false,
                "aux_sends": [1, 2],
                "visible_channels": [1, 2, 5],
                "token": "tok_mus_disabled"
            },
            "mus1": {
                "label": "Drums",
                "password": "pw1",
                "role": "musician",
                "enabled": true,
                "aux_sends": [1, 2],
                "visible_channels": [1, 2, 5],
                "token": "tok_mus1"
            }
        },
        "roles": {
            "master": ["full_ui_access", "supervisor_switch_desk"],
            "foh": ["foh_desk_only", "shared_adc_readout"],
            "monitor": ["monitor_desk_only", "shared_adc_readout"],
            "musician": ["monitor_mix_only"]
        }
    }"#;

    #[test]
    fn single_field_passcode_defaults_and_single_mode_gate() {
        let mgr = AuthManager::from_json_str(CANONICAL_AUTH).unwrap();
        assert!(mgr.is_default_master_passcode());

        let master = mgr.authenticate_passcode("0000", false).unwrap();
        assert_eq!(master.label, "Master");
        assert!(master.can_switch_desk());
        assert!(master.can_see_shared_adc_clip());

        assert_eq!(
            mgr.authenticate_passcode("1000", false).unwrap_err(),
            AuthError::RoleDormantInSingleMode
        );
        assert_eq!(
            mgr.authenticate_passcode("2000", false).unwrap_err(),
            AuthError::RoleDormantInSingleMode
        );

        let foh = mgr.authenticate_passcode("1000", true).unwrap();
        let mon = mgr.authenticate_passcode("2000", true).unwrap();
        assert_eq!(foh.label, "FOH");
        assert_eq!(mon.label, "Monitor");
        assert!(!foh.can_switch_desk());
        assert!(foh.can_see_shared_adc_clip());
        assert!(mon.can_see_shared_adc_clip());
        assert!(foh.can_see_master());
        assert!(!mon.can_see_master());

        let ch_fader = make_param_id(ParamDomain::Channel, 0, 0, ParamField::FaderGain);
        let mon_fader = make_param_id(ParamDomain::MonChannel, 0, 0, ParamField::FaderGain);
        assert_eq!(
            mgr.authorize_param_with_context(&foh, ch_fader, EngineMode::Show, 0xFFFF, false),
            Err(AuthError::RoleDormantInSingleMode)
        );
        assert_eq!(
            mgr.authorize_param_with_context(&mon, mon_fader, EngineMode::Show, 0xFFFF, false),
            Err(AuthError::RoleDormantInSingleMode)
        );

        let mus = mgr.authenticate_passcode("pw1", false).unwrap();
        assert_eq!(mus.label, "Drums");
        assert!(!mus.can_see_shared_adc_clip());
        assert_eq!(
            mgr.authenticate_token("tok_mus_disabled", true).unwrap_err(),
            AuthError::AccountDisabled
        );
        assert_eq!(
            mgr.authenticate_passcode("", true).unwrap_err(),
            AuthError::InvalidCredentials
        );
    }

    #[test]
    fn duplicate_active_passcode_rejected() {
        let dup_json = r#"{
            "users": {
                "a": { "label": "Master", "passcode": "1234", "role": "master", "token": "ta" },
                "b": { "label": "FOH", "passcode": "1234", "role": "foh", "token": "tb" }
            }
        }"#;
        let mgr = AuthManager::from_json_str(dup_json).unwrap();
        assert!(!mgr.is_default_master_passcode());
        assert_eq!(
            mgr.authenticate_passcode("1234", true).unwrap_err(),
            AuthError::DuplicatePasscode
        );
    }

    #[test]
    fn rbac_master_and_musician_enforced() {
        let mgr = AuthManager::from_json_str(CANONICAL_AUTH).unwrap();
        let master = mgr.authenticate_password("admin", "0000", false).unwrap();
        let mus = mgr.authenticate_token("tok_mus1", false).unwrap();
        assert!(mgr.authenticate_password("admin", "wrong", false).is_err());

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
        let parsed: AuthFile = serde_json::from_str(CANONICAL_AUTH).unwrap();
        let admin = parsed.users.get("admin").unwrap();
        assert!(admin.extra.contains_key("future_ext"));
    }

    #[test]
    fn rbac_dual_engineer_blind_isolation() {
        let mgr = AuthManager::from_json_str(CANONICAL_AUTH).unwrap();
        let master = mgr.authenticate_token("tok_master", true).unwrap();
        let foh = mgr.authenticate_token("tok_foh", true).unwrap();
        let mon = mgr.authenticate_token("tok_mon", true).unwrap();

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

        assert!(mgr.authorize_param(&master, mon_fader, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&master, ch_fader, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&master, cmode, EngineMode::Config).is_ok());
    }

    #[test]
    fn rbac_per_aux_foh_mon_ownership() {
        let mgr = AuthManager::from_json_str(CANONICAL_AUTH).unwrap();
        let master = mgr.authenticate_token("tok_master", true).unwrap();
        let foh = mgr.authenticate_token("tok_foh", true).unwrap();
        let mon = mgr.authenticate_token("tok_mon", true).unwrap();

        let mask: u16 = 0x0FFF;
        let aux1_fader = make_param_id(ParamDomain::Aux, 0, 0, ParamField::FaderGain);
        let aux13_fader = make_param_id(ParamDomain::Aux, 12, 0, ParamField::FaderGain);
        let send_aux1 = make_param_id(ParamDomain::Send, 0, 0, ParamField::SendGain);
        let send_aux13 = make_param_id(ParamDomain::Send, 0, 12, ParamField::SendGain);
        let assign_aux13 = make_param_id(ParamDomain::Console, 12, 0, ParamField::AuxAssignMon);

        assert!(mgr.authorize_param_with_aux_mask(&foh, aux13_fader, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&foh, send_aux13, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&foh, aux1_fader, EngineMode::Show, mask).is_err());
        assert!(mgr.authorize_param_with_aux_mask(&foh, send_aux1, EngineMode::Show, mask).is_err());
        assert!(mgr.authorize_param_with_aux_mask(&foh, assign_aux13, EngineMode::Config, mask).is_err());

        assert!(mgr.authorize_param_with_aux_mask(&mon, aux1_fader, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&mon, send_aux1, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&mon, aux13_fader, EngineMode::Show, mask).is_err());
        assert!(mgr.authorize_param_with_aux_mask(&mon, send_aux13, EngineMode::Show, mask).is_err());
        assert!(mgr.authorize_param_with_aux_mask(&mon, assign_aux13, EngineMode::Config, mask).is_err());

        assert!(mgr.authorize_param_with_aux_mask(&master, aux1_fader, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&master, aux13_fader, EngineMode::Show, mask).is_ok());
        assert!(mgr.authorize_param_with_aux_mask(&master, assign_aux13, EngineMode::Config, mask).is_ok());
    }

    #[test]
    fn rbac_sidechain_tempo_and_fx() {
        let json = r#"{
            "users": {
                "admin": { "passcode": "0000", "role": "master", "enabled": true, "token": "t_m" },
                "foh": { "passcode": "1000", "role": "foh", "enabled": true, "token": "t_f" },
                "mon": { "passcode": "2000", "role": "monitor", "enabled": true, "token": "t_n" },
                "mus": { "passcode": "3000", "role": "musician", "enabled": true, "aux_sends": [1], "token": "t_u" }
            },
            "roles": {}
        }"#;
        let mgr = AuthManager::from_json_str(json).unwrap();
        let m = mgr.authenticate_token("t_m", true).unwrap();
        let f = mgr.authenticate_token("t_f", true).unwrap();
        let n = mgr.authenticate_token("t_n", true).unwrap();
        let u = mgr.authenticate_token("t_u", true).unwrap();

        let ch_sc = make_param_id(ParamDomain::Channel, 0, 0, ParamField::GateScFilterMode);
        let mon_sc = make_param_id(ParamDomain::MonChannel, 0, 0, ParamField::CompScSource);
        let bpm = make_param_id(ParamDomain::Console, 0, 0, ParamField::GlobalBpm);

        assert!(mgr.authorize_param(&m, ch_sc, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&f, ch_sc, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&n, ch_sc, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&u, ch_sc, EngineMode::Show).is_err());

        assert!(mgr.authorize_param(&m, mon_sc, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&n, mon_sc, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&f, mon_sc, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&u, mon_sc, EngineMode::Show).is_err());

        assert!(mgr.authorize_param(&m, bpm, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&f, bpm, EngineMode::Show).is_ok());
        assert!(mgr.authorize_param(&n, bpm, EngineMode::Show).is_err());
        assert!(mgr.authorize_param(&u, bpm, EngineMode::Show).is_err());

        assert!(mgr.authorize_tempo_control(&m, false).is_ok());
        assert!(mgr.authorize_tempo_control(&f, true).is_ok());
        assert!(mgr.authorize_tempo_control(&n, true).is_err());
        assert!(mgr.authorize_tempo_control(&u, true).is_err());

        // fx_mon_mask bit 3 (slot index 3) assigned to MON
        assert!(mgr.authorize_fx_tempo(&m, 3, 1 << 3, true).is_ok());
        assert!(mgr.authorize_fx_tempo(&n, 3, 1 << 3, true).is_ok());
        assert!(mgr.authorize_fx_tempo(&f, 3, 1 << 3, true).is_err());
        assert!(mgr.authorize_fx_tempo(&f, 2, 1 << 3, true).is_ok());
        assert!(mgr.authorize_fx_tempo(&n, 2, 1 << 3, true).is_err());
        assert!(mgr.authorize_fx_tempo(&u, 3, 1 << 3, true).is_err());
    }
}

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

//! External OSC UDP bridge powered by `rosc`, enforcing RBAC & `SHOW MODE`.

use std::net::SocketAddr;

use rosc::{decoder, encoder, OscMessage, OscPacket, OscType};
use tokio::net::UdpSocket;

use crate::auth::{AuthManager, Session};
use crate::ipc_client::EngineIpcClient;
use crate::protocol::{make_param_id, ParamDomain, ParamField};

/// Parsed high-level OSC control action.
#[derive(Debug, Clone, PartialEq)]
pub enum OscAction {
    SetParam { param_id: u32, value: f32, commit_matrix: bool },
    RecallScene { id: String },
}

fn osc_as_f32(arg: &OscType) -> Option<f32> {
    match arg {
        OscType::Float(v) => Some(*v),
        OscType::Int(v) => Some(*v as f32),
        OscType::Double(v) => Some(*v as f32),
        OscType::Bool(v) => Some(if *v { 1.0 } else { 0.0 }),
        _ => None,
    }
}

fn osc_as_i32(arg: &OscType) -> Option<i32> {
    match arg {
        OscType::Int(v) => Some(*v),
        OscType::Float(v) => Some(*v as i32),
        OscType::Bool(v) => Some(if *v { 1 } else { 0 }),
        _ => None,
    }
}

/// Converts standard Ardour-compatible / OLMS OSC addresses into canonical `ParamId` actions.
pub fn parse_osc_message(msg: &OscMessage) -> Option<OscAction> {
    match msg.addr.as_str() {
        "/strip/fader" if msg.args.len() >= 2 => {
            let ssid = osc_as_i32(&msg.args[0])?;
            let val = osc_as_f32(&msg.args[1])?.clamp(0.0, 2.0);
            if (1..=48).contains(&ssid) {
                return Some(OscAction::SetParam {
                    param_id: make_param_id(ParamDomain::Channel, (ssid - 1) as u8, 0, ParamField::FaderGain),
                    value: val,
                    commit_matrix: false,
                });
            }
            None
        }
        "/strip/mute" if msg.args.len() >= 2 => {
            let ssid = osc_as_i32(&msg.args[0])?;
            let val = if osc_as_i32(&msg.args[1])? != 0 { 1.0 } else { 0.0 };
            if (1..=48).contains(&ssid) {
                return Some(OscAction::SetParam {
                    param_id: make_param_id(ParamDomain::Channel, (ssid - 1) as u8, 0, ParamField::Mute),
                    value: val,
                    commit_matrix: false,
                });
            }
            None
        }
        "/strip/pan_stereo_position" if msg.args.len() >= 2 => {
            let ssid = osc_as_i32(&msg.args[0])?;
            let pan01 = osc_as_f32(&msg.args[1])?.clamp(0.0, 1.0);
            if (1..=48).contains(&ssid) {
                return Some(OscAction::SetParam {
                    param_id: make_param_id(ParamDomain::Channel, (ssid - 1) as u8, 0, ParamField::Pan),
                    value: pan01 * 2.0 - 1.0,
                    commit_matrix: false,
                });
            }
            None
        }
        "/strip/send/fader" if msg.args.len() >= 3 => {
            let ch = osc_as_i32(&msg.args[0])?;
            let aux = osc_as_i32(&msg.args[1])?;
            let val = osc_as_f32(&msg.args[2])?.max(0.0);
            if (1..=48).contains(&ch) && (1..=16).contains(&aux) {
                return Some(OscAction::SetParam {
                    param_id: make_param_id(ParamDomain::Send, (ch - 1) as u8, (aux - 1) as u8, ParamField::SendGain),
                    value: val,
                    commit_matrix: true,
                });
            }
            None
        }
        "/master/fader" if !msg.args.is_empty() => {
            let val = osc_as_f32(&msg.args[0])?.clamp(0.0, 2.0);
            Some(OscAction::SetParam {
                param_id: make_param_id(ParamDomain::Master, 0, 0, ParamField::FaderGain),
                value: val,
                commit_matrix: false,
            })
        }
        "/master/mute" if !msg.args.is_empty() => {
            let val = if osc_as_i32(&msg.args[0])? != 0 { 1.0 } else { 0.0 };
            Some(OscAction::SetParam {
                param_id: make_param_id(ParamDomain::Master, 0, 0, ParamField::Mute),
                value: val,
                commit_matrix: false,
            })
        }
        "/olms/scene/recall" if !msg.args.is_empty() => {
            if let OscType::String(id) = &msg.args[0] {
                return Some(OscAction::RecallScene { id: id.clone() });
            }
            None
        }
        _ => None,
    }
}

pub async fn run_osc_bridge(
    bind_addr: SocketAddr,
    ipc: EngineIpcClient,
    auth: AuthManager,
    scene_store: crate::scenes::SceneStore,
) {
    let sock = match UdpSocket::bind(bind_addr).await {
        Ok(s) => s,
        Err(e) => {
            eprintln!("[olms-control-hub] OSC bridge bind {bind_addr} failed: {e}");
            return;
        }
    };
    eprintln!("[olms-control-hub] OSC bridge listening on udp://{bind_addr}");

    let mut buf = [0u8; 2048];
    loop {
        let Ok((n, peer)) = sock.recv_from(&mut buf).await else {
            continue;
        };
        let Ok((_rem, pkt)) = decoder::decode_udp(&buf[..n]) else {
            continue;
        };
        let OscPacket::Message(msg) = pkt else {
            continue;
        };
        let Some(action) = parse_osc_message(&msg) else {
            continue;
        };
        // Loopback external bridges default to master; remote peers must pass explicit token in future /olms/auth.
        let session = if AuthManager::is_loopback(peer.ip()) {
            Session::local_master()
        } else {
            continue;
        };
        let mode = ipc.snapshot.read().await.mode();
        match action {
            OscAction::SetParam { param_id, value, commit_matrix } => {
                if auth.authorize_param(&session, param_id, mode).is_err() {
                    continue;
                }
                if ipc.apply_param_and_update_shadow(param_id, value).await.is_ok() {
                    let _ = ipc.commit_scene(commit_matrix).await;
                    if let Ok(reply) = encoder::encode(&OscPacket::Message(OscMessage {
                        addr: "/olms/osc/ack".to_string(),
                        args: vec![OscType::Int(1)],
                    })) {
                        let _ = sock.send_to(&reply, peer).await;
                    }
                }
            }
            OscAction::RecallScene { id } => {
                if auth.authorize_master_only(&session).is_err() {
                    continue;
                }
                if let Ok(doc) = scene_store.load(&id) {
                    let batches = doc.to_param_batches(mode == crate::protocol::EngineMode::Config);
                    let mut ok = true;
                    for batch in batches {
                        if ipc.batch_params(&batch).await.is_err() {
                            ok = false;
                            break;
                        }
                    }
                    if ok {
                        let _ = ipc.commit_scene(true).await;
                    }
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_standard_and_send_osc_messages() {
        let m1 = OscMessage {
            addr: "/strip/fader".to_string(),
            args: vec![OscType::Int(3), OscType::Float(0.75)],
        };
        assert_eq!(
            parse_osc_message(&m1),
            Some(OscAction::SetParam {
                param_id: make_param_id(ParamDomain::Channel, 2, 0, ParamField::FaderGain),
                value: 0.75,
                commit_matrix: false,
            })
        );

        let m2 = OscMessage {
            addr: "/strip/send/fader".to_string(),
            args: vec![OscType::Int(2), OscType::Int(4), OscType::Float(0.5)],
        };
        assert_eq!(
            parse_osc_message(&m2),
            Some(OscAction::SetParam {
                param_id: make_param_id(ParamDomain::Send, 1, 3, ParamField::SendGain),
                value: 0.5,
                commit_matrix: true,
            })
        );

        let m3 = OscMessage {
            addr: "/olms/scene/recall".to_string(),
            args: vec![OscType::String("opener".to_string())],
        };
        assert_eq!(
            parse_osc_message(&m3),
            Some(OscAction::RecallScene { id: "opener".to_string() })
        );
    }
}

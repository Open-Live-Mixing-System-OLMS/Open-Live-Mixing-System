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

//! External OSC UDP bridge powered by `rosc`, enforcing RBAC, `SHOW MODE`,
//! and Master OSC Proxy forwarding to distributed Slave nodes via `/run/olms/nodes.json`.

use std::net::SocketAddr;

use rosc::{decoder, encoder, OscMessage, OscPacket, OscType};
use tokio::net::UdpSocket;

use crate::auth::{AuthManager, Session};
use crate::ipc_client::EngineIpcClient;
use crate::nodes::NodesRegistry;
use crate::protocol::{make_param_id, EngineMode, ParamDomain, ParamField};

/// Parsed high-level OSC control action.
#[derive(Debug, Clone, PartialEq)]
pub enum OscAction {
    SetParam { param_id: u32, value: f32, commit_matrix: bool },
    RecallScene { id: String },
    ProxyNode { node_id: String, target_addr: String, args: Vec<OscType> },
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

/// Parses `/olms/node/<node_id>/<subpath...>` into `(node_id, "/<subpath...>")`.
pub fn parse_node_proxy_path(addr: &str) -> Option<(String, String)> {
    let rest = addr.strip_prefix("/olms/node/")?;
    let (node_id, subpath) = rest.split_once('/')?;
    if node_id.is_empty() || subpath.is_empty() || node_id.contains("..") {
        return None;
    }
    if !node_id
        .bytes()
        .all(|b| b.is_ascii_alphanumeric() || b == b'-' || b == b'_' || b == b'.')
    {
        return None;
    }
    Some((node_id.to_string(), format!("/{subpath}")))
}

/// Returns `true` for remote OSC actions blocked in `SHOW MODE`.
pub fn is_structural_remote_osc(target_addr: &str) -> bool {
    target_addr == "/strip/plugin/activate"
        || target_addr == "/strip/plugin/deactivate"
        || target_addr == "/olms/net_insert/enable"
        || target_addr == "/olms/ext/routing"
        || target_addr.starts_with("/olms/ext/routing/")
}

/// Converts standard Ardour-compatible / OLMS OSC addresses into canonical actions.
pub fn parse_osc_message(msg: &OscMessage) -> Option<OscAction> {
    if let Some((node_id, target_addr)) = parse_node_proxy_path(&msg.addr) {
        return Some(OscAction::ProxyNode {
            node_id,
            target_addr,
            args: msg.args.clone(),
        });
    }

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

/// Validates RBAC, `SHOW MODE`, resolves `<node_id>` via `nodes.json`, and forwards OSC via UDP.
pub async fn forward_osc_to_node(
    forward_sock: &UdpSocket,
    nodes: &NodesRegistry,
    node_id: &str,
    target_addr: &str,
    args: Vec<OscType>,
    session: &Session,
    auth: &AuthManager,
    mode: EngineMode,
) -> Result<SocketAddr, &'static str> {
    if auth.authorize_master_only(session).is_err() {
        return Err("unauthorized");
    }
    if is_structural_remote_osc(target_addr) && auth.authorize_structural(session, mode).is_err() {
        return Err("locked_in_show_mode");
    }
    if !target_addr.starts_with('/') {
        return Err("invalid_osc_address");
    }
    let target = nodes
        .resolve_osc_target(node_id)
        .map_err(|e| e.as_str())?;
    let dst = SocketAddr::new(target.ip, target.osc_port);
    let encoded = encoder::encode(&OscPacket::Message(OscMessage {
        addr: target_addr.to_string(),
        args,
    }))
    .map_err(|_| "osc_encode_failed")?;
    forward_sock
        .send_to(&encoded, dst)
        .await
        .map_err(|_| "udp_send_failed")?;
    Ok(dst)
}

async fn send_osc_reply(sock: &UdpSocket, peer: SocketAddr, addr: &str, args: Vec<OscType>) {
    if let Ok(reply) = encoder::encode(&OscPacket::Message(OscMessage {
        addr: addr.to_string(),
        args,
    })) {
        let _ = sock.send_to(&reply, peer).await;
    }
}

pub async fn run_osc_bridge(
    bind_addr: SocketAddr,
    ipc: EngineIpcClient,
    auth: AuthManager,
    scene_store: crate::scenes::SceneStore,
    nodes: NodesRegistry,
) {
    let sock = match UdpSocket::bind(bind_addr).await {
        Ok(s) => s,
        Err(e) => {
            eprintln!("[olms-control-hub] OSC bridge bind {bind_addr} failed: {e}");
            return;
        }
    };
    // Dedicated outbound socket so --local-mode (127.0.0.1 bind) can still reach LAN/Ethernet Slaves.
    let forward_sock = match UdpSocket::bind("0.0.0.0:0").await {
        Ok(s) => s,
        Err(e) => {
            eprintln!("[olms-control-hub] OSC proxy outbound bind 0.0.0.0:0 failed: {e}");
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
        let (mode, aux_mask) = {
            let sg = ipc.snapshot.read().await;
            (sg.mode(), sg.aux_mon_mask)
        };
        match action {
            OscAction::SetParam { param_id, value, commit_matrix } => {
                if auth.authorize_param_with_aux_mask(&session, param_id, mode, aux_mask).is_err() {
                    continue;
                }
                if ipc.apply_param_and_update_shadow(param_id, value).await.is_ok() {
                    let _ = ipc.commit_scene(commit_matrix).await;
                    send_osc_reply(&sock, peer, "/olms/osc/ack", vec![OscType::Int(1)]).await;
                }
            }
            OscAction::RecallScene { id } => {
                if auth.authorize_master_only(&session).is_err() {
                    continue;
                }
                if let Ok(doc) = scene_store.load(&id) {
                    let batches = doc.to_param_batches(mode == EngineMode::Config);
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
            OscAction::ProxyNode { node_id, target_addr, args } => {
                match forward_osc_to_node(
                    &forward_sock,
                    &nodes,
                    &node_id,
                    &target_addr,
                    args,
                    &session,
                    &auth,
                    mode,
                )
                .await
                {
                    Ok(_) => {
                        send_osc_reply(
                            &sock,
                            peer,
                            "/olms/osc/proxy_ack",
                            vec![OscType::String(node_id), OscType::String(target_addr)],
                        )
                        .await;
                    }
                    Err(err) => {
                        send_osc_reply(
                            &sock,
                            peer,
                            "/olms/osc/proxy_err",
                            vec![OscType::String(node_id), OscType::String(err.to_string())],
                        )
                        .await;
                    }
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::auth::Role;

    #[test]
    fn parses_standard_send_and_proxy_osc_messages() {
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

        let m4 = OscMessage {
            addr: "/olms/node/slave-01/strip/fader".to_string(),
            args: vec![OscType::Int(1), OscType::Float(0.6)],
        };
        assert_eq!(
            parse_osc_message(&m4),
            Some(OscAction::ProxyNode {
                node_id: "slave-01".to_string(),
                target_addr: "/strip/fader".to_string(),
                args: vec![OscType::Int(1), OscType::Float(0.6)],
            })
        );

        assert!(parse_node_proxy_path("/olms/node/../strip/fader").is_none());
        assert!(parse_node_proxy_path("/olms/node/bad!id/strip/fader").is_none());
        assert!(parse_node_proxy_path("/olms/node/only-id").is_none());
    }

    #[tokio::test]
    async fn forwards_proxy_osc_and_enforces_rbac_show_mode_and_state() {
        let rx_sock = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let rx_port = rx_sock.local_addr().unwrap().port();
        let tx_sock = UdpSocket::bind("0.0.0.0:0").await.unwrap();

        let nodes_json = format!(
            r#"{{
                "self_node_id": "master-01",
                "nodes": [
                    {{ "node_id": "master-01", "role": "master", "ip": "127.0.0.1", "osc_port": 3819, "state": "online" }},
                    {{ "node_id": "stage-1", "role": "slave-stagebox", "ip": "127.0.0.1", "osc_port": {rx_port}, "state": "online" }},
                    {{ "node_id": "stage-off", "role": "slave-stagebox", "ip": "127.0.0.1", "osc_port": {rx_port}, "state": "offline" }}
                ]
            }}"#
        );
        let nodes = NodesRegistry::from_json_str(&nodes_json).unwrap();
        let auth = AuthManager::from_json_str(r#"{"users":{},"roles":{}}"#).unwrap();
        let master = Session::local_master();
        let musician = Session {
            username: "mus".to_string(),
            role: Role::Musician,
            aux_sends: vec![1],
            visible_channels: vec![1],
            token: "t".to_string(),
        };

        // Master in SHOW mode can forward fader control
        let dst = forward_osc_to_node(
            &tx_sock,
            &nodes,
            "stage-1",
            "/strip/fader",
            vec![OscType::Int(1), OscType::Float(0.75)],
            &master,
            &auth,
            EngineMode::Show,
        )
        .await
        .unwrap();
        assert_eq!(dst.port(), rx_port);

        let mut buf = [0u8; 512];
        let (n, _) = tokio::time::timeout(
            std::time::Duration::from_millis(500),
            rx_sock.recv_from(&mut buf),
        )
        .await
        .unwrap()
        .unwrap();
        let (_, pkt) = decoder::decode_udp(&buf[..n]).unwrap();
        match pkt {
            OscPacket::Message(m) => {
                assert_eq!(m.addr, "/strip/fader");
                assert_eq!(m.args, vec![OscType::Int(1), OscType::Float(0.75)]);
            }
            _ => panic!("expected OSC message"),
        }

        // SHOW mode blocks structural remote plugin activate
        assert_eq!(
            forward_osc_to_node(
                &tx_sock,
                &nodes,
                "stage-1",
                "/strip/plugin/activate",
                vec![OscType::Int(1), OscType::Int(1)],
                &master,
                &auth,
                EngineMode::Show,
            )
            .await,
            Err("locked_in_show_mode")
        );

        // CONFIG mode allows structural remote plugin activate
        assert!(
            forward_osc_to_node(
                &tx_sock,
                &nodes,
                "stage-1",
                "/strip/plugin/activate",
                vec![OscType::Int(1), OscType::Int(1)],
                &master,
                &auth,
                EngineMode::Config,
            )
            .await
            .is_ok()
        );

        // Reject musician, offline node, self-loop, and unknown node
        assert_eq!(
            forward_osc_to_node(&tx_sock, &nodes, "stage-1", "/strip/fader", vec![], &musician, &auth, EngineMode::Config).await,
            Err("unauthorized")
        );
        assert_eq!(
            forward_osc_to_node(&tx_sock, &nodes, "stage-off", "/strip/fader", vec![], &master, &auth, EngineMode::Config).await,
            Err("node_offline")
        );
        assert_eq!(
            forward_osc_to_node(&tx_sock, &nodes, "master-01", "/strip/fader", vec![], &master, &auth, EngineMode::Config).await,
            Err("node_self_loop")
        );
        assert_eq!(
            forward_osc_to_node(&tx_sock, &nodes, "ghost", "/strip/fader", vec![], &master, &auth, EngineMode::Config).await,
            Err("node_not_found")
        );
    }
}

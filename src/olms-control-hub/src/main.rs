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

//! Isolated Core 0 Control Hub daemon for `olms-engine` (Phase B).

mod auth;
mod clock;
mod rack_io;
mod diagnostics;
mod ipc_client;
mod nmos;
mod nodes;
mod plugin_gui;
mod osc_bridge;
mod protocol;
mod scenes;
mod server;
mod slave_mirror;
mod shm_reader;
mod tempo;
mod watchdog;

use std::collections::HashMap;
use std::net::SocketAddr;
use std::path::PathBuf;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use serde_json::json;
use tokio::sync::{broadcast, watch, RwLock};

use crate::auth::AuthManager;
use crate::diagnostics::DiagnosticsState;
use crate::ipc_client::EngineIpcClient;
use crate::nmos::{NmosConfig, NmosState, CERTIFICATION_WARNING};
use crate::nodes::NodesRegistry;
use crate::scenes::SceneStore;
use crate::server::{build_router, AppState, HubEvent, MeterFrameSnapshot};
use crate::shm_reader::{ClipTracker, ShmMeterReader};
use crate::slave_mirror::SlaveMirror;
use crate::tempo::TempoManager;
use crate::watchdog::{write_status_file, HubStatusFile};

struct Config {
    bind: String,
    port: u16,
    osc_port: u16,
    control_sock: PathBuf,
    meter_shm: String,
    auth_file: PathBuf,
    nodes_file: PathBuf,
    scenes_dir: PathBuf,
    status_file: PathBuf,
    meter_hz: u32,
    core_id: Option<usize>,
    local_mode: bool,
    allow_lan_tempo_osc: bool,
    nmos_enabled: bool,
    nmos_allow_lan: bool,
    nmos_role: String,
    nmos_sr: u32,
    nmos_senders: u16,
    nmos_receivers: u16,
    nmos_status_file: PathBuf,
    nmos_aes67_api: Option<String>,
    plugin_gui_addr: String,
    plugin_gui_status_file: PathBuf,
    plugin_gui_wrapper: PathBuf,
}

fn parse_args() -> Config {
    let mut cfg = Config {
        bind: "127.0.0.1".to_string(),
        port: 8090,
        osc_port: 8091,
        control_sock: PathBuf::from("/run/olms/control.sock"),
        meter_shm: "/olms-meters".to_string(),
        auth_file: PathBuf::from("/etc/olms/auth.json"),
        nodes_file: PathBuf::from("/run/olms/nodes.json"),
        scenes_dir: PathBuf::from("/var/lib/olms/scenes"),
        status_file: PathBuf::from("/run/olms/control-hub.json"),
        meter_hz: 60,
        core_id: Some(0),
        local_mode: false,
        allow_lan_tempo_osc: false,
        nmos_enabled: false,
        nmos_allow_lan: false,
        nmos_role: "master".to_string(),
        nmos_sr: 48000,
        nmos_senders: 4,
        nmos_receivers: 4,
        nmos_status_file: PathBuf::from("/run/olms/nmos.json"),
        nmos_aes67_api: None,
        plugin_gui_addr: "127.0.0.1:8094".to_string(),
        plugin_gui_status_file: PathBuf::from("/run/olms/plugin-gui.json"),
        plugin_gui_wrapper: PathBuf::from("/usr/share/olms/webui/plugin-gui-wrapper.html"),
    };

    let args: Vec<String> = std::env::args().collect();
    let mut i = 1;
    while i < args.len() {
        let a = args[i].as_str();
        let next = args.get(i + 1).map(String::as_str);
        match (a, next) {
            ("--bind", Some(v)) => { cfg.bind = v.to_string(); i += 1; }
            ("--port", Some(v)) => { if let Ok(p) = v.parse() { cfg.port = p; } i += 1; }
            ("--osc-port", Some(v)) => { if let Ok(p) = v.parse() { cfg.osc_port = p; } i += 1; }
            ("--control-sock", Some(v)) => { cfg.control_sock = PathBuf::from(v); i += 1; }
            ("--meter-shm", Some(v)) => { cfg.meter_shm = v.to_string(); i += 1; }
            ("--auth-file", Some(v)) => { cfg.auth_file = PathBuf::from(v); i += 1; }
            ("--nodes-file", Some(v)) => { cfg.nodes_file = PathBuf::from(v); i += 1; }
            ("--scenes-dir", Some(v)) => { cfg.scenes_dir = PathBuf::from(v); i += 1; }
            ("--status-file", Some(v)) => { cfg.status_file = PathBuf::from(v); i += 1; }
            ("--meter-hz", Some(v)) => { if let Ok(h) = v.parse::<u32>() { cfg.meter_hz = h.clamp(10, 60); } i += 1; }
            ("--core", Some(v)) => { cfg.core_id = v.parse().ok(); i += 1; }
            ("--local-mode", _) => { cfg.local_mode = true; }
            ("--allow-lan-tempo-osc", _) => { cfg.allow_lan_tempo_osc = true; }
            ("--nmos-enabled", _) => { cfg.nmos_enabled = true; }
            ("--nmos-allow-lan", _) => { cfg.nmos_allow_lan = true; }
            ("--nmos-role", Some(v)) => { cfg.nmos_role = v.to_string(); i += 1; }
            ("--nmos-sr", Some(v)) => { if let Ok(r) = v.parse() { cfg.nmos_sr = r; } i += 1; }
            ("--nmos-senders", Some(v)) => { if let Ok(n) = v.parse() { cfg.nmos_senders = n; } i += 1; }
            ("--nmos-receivers", Some(v)) => { if let Ok(n) = v.parse() { cfg.nmos_receivers = n; } i += 1; }
            ("--nmos-status-file", Some(v)) => { cfg.nmos_status_file = PathBuf::from(v); i += 1; }
            ("--nmos-aes67-api", Some(v)) => { if !v.is_empty() { cfg.nmos_aes67_api = Some(v.to_string()); } i += 1; }
            ("--plugin-gui-addr", Some(v)) => { cfg.plugin_gui_addr = v.to_string(); i += 1; }
            ("--plugin-gui-status-file", Some(v)) => { cfg.plugin_gui_status_file = PathBuf::from(v); i += 1; }
            ("--plugin-gui-wrapper", Some(v)) => { cfg.plugin_gui_wrapper = PathBuf::from(v); i += 1; }
            ("--help", _) | ("-h", _) => {
                eprintln!("Usage: olms-control-hub [--bind IP] [--port 8090] [--osc-port 8091|0] [--control-sock PATH] [--meter-shm /olms-meters] [--auth-file PATH] [--nodes-file PATH] [--scenes-dir PATH] [--status-file PATH] [--meter-hz 60] [--core 0] [--local-mode]");
                std::process::exit(0);
            }
            _ => {}
        }
        i += 1;
    }
    cfg
}

fn pin_process_to_core(core_id: usize) {
    unsafe {
        let mut set: libc::cpu_set_t = std::mem::zeroed();
        libc::CPU_ZERO(&mut set);
        libc::CPU_SET(core_id, &mut set);
        let rc = libc::sched_setaffinity(0, std::mem::size_of::<libc::cpu_set_t>(), &set);
        if rc != 0 {
            eprintln!("[olms-control-hub] warn: sched_setaffinity(core {core_id}) failed");
        }
    }
}

#[tokio::main(flavor = "multi_thread", worker_threads = 2)]
async fn main() {
    let cfg = parse_args();
    if let Some(core) = cfg.core_id {
        pin_process_to_core(core);
    }

    let start_time = Instant::now();
    let ipc = EngineIpcClient::new(&cfg.control_sock);
    let auth = AuthManager::new(&cfg.auth_file);
    let nodes = NodesRegistry::new(&cfg.nodes_file);
    let scenes = SceneStore::new(&cfg.scenes_dir);
    let link_available = std::path::Path::new("/etc/olms/ableton-link.enabled").exists();
    let tempo = TempoManager::new(link_available);
    let slave_mirror = SlaveMirror::bind_default().await;
    tokio::spawn(slave_mirror::run_reconnect_watcher(
        slave_mirror.clone(),
        ipc.clone(),
        nodes.clone(),
    ));

    let (meter_tx, meter_rx) = watch::channel::<Option<MeterFrameSnapshot>>(None);
    let (events_tx, _) = broadcast::channel::<HubEvent>(128);
    let ws_clients = Arc::new(AtomicUsize::new(0));

    // Task 1: Resilient AF_UNIX connection, hydration & heartbeat loop.
    {
        let ipc_bg = ipc.clone();
        let ev_bg = events_tx.clone();
        tokio::spawn(async move {
            let mut backoff = Duration::from_millis(250);
            let mut was_connected = false;
            loop {
                if !ipc_bg.is_connected() {
                    match ipc_bg.connect_and_hydrate().await {
                        Ok(snap) => {
                            eprintln!(
                                "[olms-control-hub] Connected to engine control.sock (tier={}ch, gen={}, mode={})",
                                snap.summary.active_tier_ch,
                                snap.summary.scene_generation,
                                snap.summary.engine_mode
                            );
                            backoff = Duration::from_millis(250);
                            was_connected = true;
                            let _ = ev_bg.send(HubEvent::Watchdog {
                                kind: "engine_connected".to_string(),
                                detail: json!({
                                    "tier_ch": snap.summary.active_tier_ch,
                                    "scene_generation": snap.summary.scene_generation,
                                }),
                            });
                            let _ = ev_bg.send(HubEvent::StateReplaced);
                        }
                        Err(_) => {
                            if was_connected {
                                was_connected = false;
                                let _ = ev_bg.send(HubEvent::Watchdog {
                                    kind: "engine_disconnected".to_string(),
                                    detail: json!({}),
                                });
                            }
                            tokio::time::sleep(backoff).await;
                            backoff = (backoff * 2).min(Duration::from_secs(1));
                        }
                    }
                } else {
                    tokio::time::sleep(Duration::from_secs(1)).await;
                    if ipc_bg.refresh_summary().await.is_err() {
                        was_connected = false;
                        let _ = ev_bg.send(HubEvent::Watchdog {
                            kind: "engine_disconnected".to_string(),
                            detail: json!({}),
                        });
                    }
                }
            }
        });
    }

    // Task 2: Lock-free SHM SeqLock meter reader + clip/sandbox watchdog + status file writer.
    {
        let shm_name = cfg.meter_shm.clone();
        let ev_w = events_tx.clone();
        let ipc_w = ipc.clone();
        let ws_w = ws_clients.clone();
        let status_path = cfg.status_file.clone();
        let meter_hz = cfg.meter_hz;
        let auth_w = auth.clone();
        tokio::spawn(async move {
            let mut reader = ShmMeterReader::new(&shm_name);
            reader.open();
            let mut clip_tracker = ClipTracker::default();
            let mut prev_fault_mask: u32 = 0;
            let mut prev_clip = false;
            let mut prev_block: u64 = 0;
            let mut last_progress = Instant::now();
            let mut last_status_write = Instant::now() - Duration::from_secs(2);
            let mut tick = tokio::time::interval(Duration::from_millis((1000 / meter_hz.max(10)).max(15) as u64));
            let mut last_seq: u64 = 0;

            loop {
                tick.tick().await;
                let now = Instant::now();

                let mut cur_fault_mask = prev_fault_mask;
                let mut cur_xruns: u64 = 0;
                let mut cur_cpu: f32 = 0.0;
                let mut cur_cb_max_us: f32 = 0.0;
                let mut cur_cb_spikes: u64 = 0;
                let mut cur_sbx_faults: u64 = 0;
                let mut cur_sbx_restarts: u64 = 0;
                let mut cur_block: u64 = prev_block;
                let mut cur_gen: u64 = 0;
                let mut cur_mode: u32 = 0;
                let mut cur_tier: u32 = 48;

                if let Some((seq, payload)) = reader.try_read() {
                    if payload.block_counter != prev_block {
                        prev_block = payload.block_counter;
                        last_progress = now;
                    }
                    cur_block = payload.block_counter;
                    cur_fault_mask = payload.sandbox_fault_mask;
                    cur_xruns = payload.xrun_count;
                    cur_cpu = payload.cpu_load_pct;
                    cur_cb_max_us = payload.cb_max_us_window;
                    cur_cb_spikes = payload.cb_spike_count;
                    cur_sbx_faults = payload.sandbox_fault_count;
                    cur_sbx_restarts = payload.sandbox_restart_count;
                    cur_gen = payload.scene_generation;
                    cur_mode = payload.engine_mode;
                    cur_tier = payload.active_tier_ch;
                    last_seq = seq;

                    let (gclip, clip_ch) = clip_tracker.update(&payload, now);
                    if gclip != prev_clip {
                        prev_clip = gclip;
                        let _ = ev_w.send(HubEvent::ClipAlert {
                            channel: clip_ch,
                            active: gclip,
                        });
                    }
                    if cur_fault_mask != prev_fault_mask {
                        let _ = ev_w.send(HubEvent::Watchdog {
                            kind: if cur_fault_mask != 0 {
                                "sandbox_fault".to_string()
                            } else {
                                "sandbox_recovered".to_string()
                            },
                            detail: json!({
                                "prev_mask": prev_fault_mask,
                                "mask": cur_fault_mask,
                            }),
                        });
                        prev_fault_mask = cur_fault_mask;
                        last_status_write = now - Duration::from_secs(2);
                    }

                    let _ = meter_tx.send(Some(MeterFrameSnapshot {
                        seq,
                        global_clip: gclip,
                        clip_ch_hint: clip_ch,
                        payload,
                    }));
                }

                let stalled = now.duration_since(last_progress) > Duration::from_millis(750);
                if stalled && now.duration_since(last_status_write) >= Duration::from_millis(500) {
                    reader.reopen_if_replaced();
                }

                if now.duration_since(last_status_write) >= Duration::from_secs(1) {
                    last_status_write = now;
                    auth_w.reload_if_changed(false);
                    write_status_file(
                        &status_path,
                        &HubStatusFile {
                            connected: ipc_w.is_connected(),
                            engine_mode: cur_mode,
                            active_tier_ch: cur_tier,
                            ws_clients: ws_w.load(Ordering::Relaxed),
                            sandbox_fault_mask: cur_fault_mask,
                            xrun_count: cur_xruns,
                            cpu_load_pct: cur_cpu,
                            cb_max_us_window: cur_cb_max_us,
                            cb_spike_count: cur_cb_spikes,
                            sandbox_fault_count: cur_sbx_faults,
                            sandbox_restart_count: cur_sbx_restarts,
                            shm_seq: last_seq,
                            block_counter: cur_block,
                            scene_generation: cur_gen,
                            stalled,
                            uptime_s: start_time.elapsed().as_secs(),
                            updated_at: 0,
                        },
                    );
                }
            }
        });
    }

    // Task 2b: Core 0 external clock timeout watchdog (freezes last valid BPM on loss of clock).
    {
        let tempo_wd = tempo.clone();
        let ev_wd = events_tx.clone();
        tokio::spawn(async move {
            let mut tick = tokio::time::interval(Duration::from_millis(250));
            loop {
                tick.tick().await;
                if let Some(frozen) = tempo_wd.check_clock_timeout(TempoManager::now_ms()) {
                    eprintln!("[olms-control-hub] tempo clock lost -> freezing BPM at {:.2}", frozen.bpm);
                    let _ = ev_wd.send(HubEvent::TempoState(frozen));
                }
            }
        });
    }

    // Task 3: External OSC UDP bridge via `rosc` (disabled when --osc-port 0).
    if cfg.osc_port > 0 {
        let osc_addr: SocketAddr = format!("{}:{}", cfg.bind, cfg.osc_port)
            .parse()
            .unwrap_or_else(|_| SocketAddr::from(([127, 0, 0, 1], cfg.osc_port)));
        tokio::spawn(osc_bridge::run_osc_bridge(
            osc_addr,
            ipc.clone(),
            auth.clone(),
            scenes.clone(),
            nodes.clone(),
            slave_mirror.clone(),
            tempo.clone(),
            events_tx.clone(),
            cfg.allow_lan_tempo_osc,
        ));
    }

    let host_ip = if cfg.bind == "0.0.0.0" {
        "127.0.0.1".to_string()
    } else {
        cfg.bind.clone()
    };
    let hostname = std::env::var("OLMS_NODE_ID")
        .ok()
        .filter(|s| !s.trim().is_empty())
        .or_else(|| std::fs::read_to_string("/etc/hostname").ok().map(|s| s.trim().to_string()))
        .unwrap_or_else(|| "olms-node".to_string());
    let nmos = NmosState::new(NmosConfig {
        enabled: cfg.nmos_enabled,
        allow_lan_writes: cfg.nmos_allow_lan,
        allow_show_takeover: matches!(cfg.nmos_role.as_str(), "dsp-node" | "plugin-rack"),
        node_id: hostname,
        role: cfg.nmos_role.clone(),
        host_ip,
        http_port: cfg.port,
        sample_rate: cfg.nmos_sr,
        channels_per_stream: 8,
        sender_count: cfg.nmos_senders,
        receiver_count: cfg.nmos_receivers,
        status_file: cfg.nmos_status_file.clone(),
        aes67_api_url: cfg.nmos_aes67_api.clone(),
    });
    if nmos.is_enabled() {
        eprintln!("[olms-control-hub] NMOS IS-04 v1.3 / IS-05 v1.1 ENABLED (role={}): {CERTIFICATION_WARNING}", cfg.nmos_role);
    }

    let diagnostics = DiagnosticsState::from_env();
    let clock = clock::ClockState::from_env();
    let rack_io = rack_io::RackIoState::from_env();
    let plugin_gui_addr: SocketAddr = cfg
        .plugin_gui_addr
        .parse()
        .unwrap_or_else(|_| SocketAddr::from(([127, 0, 0, 1], plugin_gui::DEFAULT_PLUGIN_GUI_PORT)));
    let plugin_gui = plugin_gui::PluginGuiState::new(
        plugin_gui_addr,
        cfg.plugin_gui_status_file.clone(),
        cfg.plugin_gui_wrapper.clone(),
    );
    let app_state = AppState {
        ipc,
        auth,
        scenes,
        nodes,
        slave_mirror,
        diagnostics,
        tempo,
        nmos,
        clock,
        rack_io,
        plugin_gui,
        local_mode: cfg.local_mode,
        default_meter_hz: cfg.meter_hz,
        meter_rx,
        events_tx,
        ws_clients,
        start_time,
        next_client_id: Arc::new(AtomicU64::new(1)),
        active_sessions: Arc::new(RwLock::new(HashMap::new())),
    };

    let router = build_router(app_state);
    let addr: SocketAddr = format!("{}:{}", cfg.bind, cfg.port)
        .parse()
        .expect("invalid --bind / --port address");
    let listener = tokio::net::TcpListener::bind(addr)
        .await
        .expect("failed to bind control hub HTTP/WS port");
    eprintln!(
        "[olms-control-hub] Listening on http://{addr} (local_mode={}, meter_hz={}, sock={})",
        cfg.local_mode,
        cfg.meter_hz,
        cfg.control_sock.display()
    );

    axum::serve(listener, router.into_make_service_with_connect_info::<SocketAddr>())
        .with_graceful_shutdown(shutdown_signal())
        .await
        .expect("axum serve failed");
    eprintln!("[olms-control-hub] Shutdown complete.");
}

async fn shutdown_signal() {
    let ctrl_c = async {
        let _ = tokio::signal::ctrl_c().await;
    };
    #[cfg(unix)]
    let term = async {
        if let Ok(mut sig) =
            tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate())
        {
            sig.recv().await;
        }
    };
    #[cfg(not(unix))]
    let term = std::future::pending::<()>();
    tokio::select! {
        _ = ctrl_c => {},
        _ = term => {},
    }
}

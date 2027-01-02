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

//! `axum` HTTP + WebSocket server with dual-frame JSON control & `30–60 Hz`
//! viewport-filtered binary metering (`OMTR`, `int16` `0.01 dB`).

use std::collections::HashMap;
use std::net::SocketAddr;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use axum::extract::ws::{Message, WebSocket, WebSocketUpgrade};
use axum::extract::{ConnectInfo, Path as AxumPath, Query, State};
use axum::http::{header, HeaderMap, StatusCode};
use axum::response::IntoResponse;
use axum::routing::{delete, get, post};
use axum::{Json, Router};
use bytes::{BufMut, Bytes, BytesMut};
use futures_util::{SinkExt, StreamExt};
use serde::{Deserialize, Serialize};
use serde_json::json;
use tokio::sync::{broadcast, mpsc, watch, RwLock};

use crate::auth::{ActiveDesk, AuthError, AuthManager, Role, Session};
use crate::clock::{validate_alsa_device, validate_clock_source, validate_fallback, ClockState, SetClockRequest};
use crate::rack_io::{
    validate_ident, validate_insert_role, validate_io_mode, validate_nominal_level,
    validate_sample_rate, validate_slave_role, validate_slot_id, validate_transport,
    validate_trim_db, CalibrateSlotRequest, RackIoState, SetRackIoModeRequest,
    UpdateRackSlotRequest,
};
use crate::diagnostics::{ClientErrorInput, DiagnosticsState};
use crate::ipc_client::{ConsoleSnapshot, EngineIpcClient};
use crate::nmos::{NmosError, NmosState, PatchStagedRequest, CONTROL_SR_V1_1, IS04_VERSION, IS05_VERSION, TRANSPORT_RTP_MCAST};
use crate::nodes::NodesRegistry;
use crate::plugin_gui::{
    authorize_plugin_gui, forward_http, forward_http_with_etag, proxy_ws_to_upstream, sanitize_proxy_subpath,
    validate_display_name, validate_ident as validate_pg_ident, validate_path_or_uri, validate_plugin_format,
    validate_x11_window_id, PluginGuiState,
};
use crate::slave_mirror::SlaveMirror;
use crate::osc_bridge;
use crate::protocol::{
    make_param_id, param_domain, param_field, param_strip, param_sub, EngineMode, ParamDomain,
    ParamField, SetParamPayload, ShmMeterPayload,
};
use crate::scenes::{SceneDocument, SceneStore};
use crate::shm_reader::{gr_to_cdb, linear_to_cdb};
use crate::tempo::{TempoManager, TempoSource, TempoState};

pub const METER_FRAME_MAGIC: &[u8; 4] = b"OMTR";
pub const METER_FRAME_VERSION: u8 = 1;

#[derive(Debug, Clone)]
pub struct MeterFrameSnapshot {
    pub seq: u64,
    pub global_clip: bool,
    pub clip_ch_hint: Option<u16>,
    pub payload: ShmMeterPayload,
}

#[derive(Debug, Clone)]
pub struct Viewport {
    pub channels: Vec<u8>, // 0-based channel indices
    pub buses: Vec<u8>,    // 0-based aux indices
    pub include_master: bool,
    pub hz: u32,
}

impl Default for Viewport {
    fn default() -> Self {
        Self {
            channels: (0..8).collect(),
            buses: (0..4).collect(),
            include_master: true,
            hz: 30,
        }
    }
}

/// Encodes a viewport-filtered, RBAC-scoped binary meter frame (`OMTR`).
///
/// Header (16 B): `magic="OMTR"`, `version=1`, `flags (bit0=clip)`, `entry_count u16`,
///                `seq u32`, `clip_ch_hint u16 (0xFFFF=none)`, `reserved u16`.
/// Entry (8 B):   `domain u8`, `index u8`, `peak_cdb i16`, `gate_gr_cdb i16`, `comp_gr_cdb i16`.
pub fn encode_meter_frame(
    snap: &MeterFrameSnapshot,
    viewport: &Viewport,
    session: &Session,
    aux_mon_mask: u16,
) -> Bytes {
    let mut entries = BytesMut::with_capacity(
        (viewport.channels.len() + viewport.buses.len() + 2) * 8,
    );
    let mut count: u16 = 0;

    for &ch in &viewport.channels {
        let idx = ch as usize;
        if idx >= 48 || !session.can_see_channel(ch) {
            continue;
        }
        entries.put_u8(ParamDomain::Channel as u8);
        entries.put_u8(ch);
        entries.put_i16_le(linear_to_cdb(snap.payload.ch_peak[idx]));
        entries.put_i16_le(gr_to_cdb(snap.payload.ch_gate_gr[idx]));
        entries.put_i16_le(gr_to_cdb(snap.payload.ch_comp_gr[idx]));
        count += 1;
    }

    for &aux in &viewport.buses {
        let idx = aux as usize;
        if idx >= 16 || !session.can_access_aux_with_mask(aux, aux_mon_mask) {
            continue;
        }
        entries.put_u8(ParamDomain::Aux as u8);
        entries.put_u8(aux);
        entries.put_i16_le(linear_to_cdb(snap.payload.aux_peak[idx]));
        entries.put_i16_le(0);
        entries.put_i16_le(0);
        count += 1;
    }

    if viewport.include_master && session.can_see_master() {
        entries.put_u8(ParamDomain::Master as u8);
        entries.put_u8(0); // Master L
        entries.put_i16_le(linear_to_cdb(snap.payload.master_l_peak));
        entries.put_i16_le(gr_to_cdb(snap.payload.master_lim_gr));
        entries.put_i16_le(0);
        count += 1;

        entries.put_u8(ParamDomain::Master as u8);
        entries.put_u8(1); // Master R
        entries.put_i16_le(linear_to_cdb(snap.payload.master_r_peak));
        entries.put_i16_le(gr_to_cdb(snap.payload.master_lim_gr));
        entries.put_i16_le(0);
        count += 1;
    }

    let mut frame = BytesMut::with_capacity(16 + entries.len());
    frame.extend_from_slice(METER_FRAME_MAGIC);
    frame.put_u8(METER_FRAME_VERSION);
    frame.put_u8(if snap.global_clip { 1 } else { 0 });
    frame.put_u16_le(count);
    frame.put_u32_le(snap.seq as u32);
    frame.put_u16_le(snap.clip_ch_hint.unwrap_or(0xFFFF));
    frame.put_u16_le(0);
    frame.extend_from_slice(&entries);
    frame.freeze()
}

#[derive(Debug, Clone)]
pub enum HubEvent {
    ParamUpdated { param_id: u32, value: f32 },
    SceneCommitted { generation: u64 },
    Watchdog { kind: String, detail: serde_json::Value },
    ClipAlert { channel: Option<u16>, active: bool },
    TempoState(TempoState),
    StateReplaced,
}

#[derive(Clone)]
pub struct AppState {
    pub ipc: EngineIpcClient,
    pub auth: AuthManager,
    pub scenes: SceneStore,
    pub nodes: NodesRegistry,
    pub slave_mirror: SlaveMirror,
    pub diagnostics: DiagnosticsState,
    pub tempo: TempoManager,
    pub nmos: NmosState,
    pub clock: ClockState,
    pub rack_io: RackIoState,
    pub plugin_gui: PluginGuiState,
    pub local_mode: bool,
    pub default_meter_hz: u32,
    pub meter_rx: watch::Receiver<Option<MeterFrameSnapshot>>,
    pub events_tx: broadcast::Sender<HubEvent>,
    pub ws_clients: Arc<AtomicUsize>,
    pub start_time: Instant,
    pub next_client_id: Arc<AtomicU64>,
    pub active_sessions: Arc<RwLock<HashMap<u64, String>>>,
}

pub fn build_router(state: AppState) -> Router {
    Router::new()
        .route("/health", get(http_health))
        .route("/api/v1/status", get(http_status))
        .route("/api/v1/auth/login", post(http_login))
        .route("/api/v1/nodes", get(http_list_nodes))
        .route("/api/v1/nodes/{node_id}/osc", post(http_proxy_node_osc))
        .route("/api/v1/scenes", get(http_list_scenes).post(http_save_scene))
        .route("/api/v1/scenes/{id}", delete(http_delete_scene))
        .route("/api/v1/scenes/{id}/recall", post(http_recall_scene))
        .route("/api/v1/multitrack/status", get(http_mt_status))
        .route("/api/v1/multitrack/takes", get(http_mt_takes))
        .route("/api/v1/multitrack/rec/start", post(http_mt_rec_start))
        .route("/api/v1/multitrack/rec/stop", post(http_mt_rec_stop))
        .route("/api/v1/multitrack/vsc/open", post(http_mt_vsc_open))
        .route("/api/v1/multitrack/vsc/play", post(http_mt_vsc_play))
        .route("/api/v1/multitrack/vsc/pause", post(http_mt_vsc_pause))
        .route("/api/v1/multitrack/vsc/close", post(http_mt_vsc_close))
        .route("/api/v1/multitrack/vsc/seek", post(http_mt_vsc_seek))
        .route("/api/v1/multitrack/vsc/channel", post(http_mt_vsc_channel))
        .route("/api/v1/multitrack/vsc/all", post(http_mt_vsc_all))
        .route("/api/v1/multitrack/markers", get(http_mt_markers_list).post(http_mt_markers_save))
        .route("/api/v1/multitrack/markers/{id}", delete(http_mt_markers_delete))
        .route("/api/v1/multitrack/markers/{id}/jump", post(http_mt_markers_jump))
        .route("/api/v1/diagnostics/client-error", post(http_diag_client_error))
        .route("/api/v1/diagnostics/client-errors", get(http_diag_client_errors))
        .route("/api/v1/diagnostics/crash-state", get(http_diag_crash_state))
        .route("/api/v1/diagnostics/crash-state/ack", post(http_diag_crash_ack))
        .route("/api/v1/diagnostics/bug-report/preview", get(http_diag_bug_report_preview))
        .route("/api/v1/diagnostics/bug-report", post(http_diag_bug_report_export))
        .route("/api/v1/tempo", get(http_tempo_get))
        .route("/api/v1/tempo/tap", post(http_tempo_tap))
        .route("/api/v1/tempo/bpm", post(http_tempo_bpm))
        .route("/api/v1/tempo/source", post(http_tempo_source))
        .route("/api/v1/fx/{slot}/tempo-sync", post(http_fx_tempo_sync))
        .route("/api/v1/nmos/status", get(http_nmos_status))
        .route("/api/v1/clock/status", get(http_clock_status))
        .route("/api/v1/clock/source", post(http_clock_source))
        .route("/api/v1/rack-io/status", get(http_rack_io_status))
        .route("/api/v1/rack-io/mode", post(http_rack_io_mode))
        .route("/api/v1/rack-io/slot/{id}", post(http_rack_io_slot))
        .route("/api/v1/rack-io/calibrate/{id}", post(http_rack_io_calibrate))
        .route("/api/v1/plugin-gui/status", get(http_plugin_gui_status))
        .route("/api/v1/plugin-gui/open", post(http_plugin_gui_open))
        .route("/api/v1/plugin-gui/sessions/{session_id}/heartbeat", post(http_plugin_gui_heartbeat))
        .route("/api/v1/plugin-gui/sessions/{session_id}/input", post(http_plugin_gui_input))
        .route("/api/v1/plugin-gui/sessions/{session_id}", delete(http_plugin_gui_close))
        .route("/api/v1/plugin-gui/sessions/{session_id}/http/{*path}", get(http_plugin_gui_http_proxy))
        .route("/api/v1/plugin-gui/sessions/{session_id}/stream", get(http_plugin_gui_ws_proxy))
        .route("/api/v1/plugin-gui/bridges", get(http_plugin_gui_bridges_list))
        .route("/api/v1/plugin-gui/bridges/register", post(http_plugin_gui_bridge_register))
        .route("/api/v1/plugin-gui/bridges/{bridge_id}", delete(http_plugin_gui_bridge_delete))
        .route("/plugin-gui/viewer/{session_id}", get(http_plugin_gui_viewer))
        .route("/x-nmos", get(http_nmos_root).options(http_nmos_options))
        .route("/x-nmos/", get(http_nmos_root).options(http_nmos_options))
        .route("/x-nmos/node", get(http_nmos_node_versions).options(http_nmos_options))
        .route("/x-nmos/node/", get(http_nmos_node_versions).options(http_nmos_options))
        .route("/x-nmos/node/v1.3", get(http_nmos_node_root).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/", get(http_nmos_node_root).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/self", get(http_nmos_self).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/self/", get(http_nmos_self).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/devices", get(http_nmos_devices).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/devices/", get(http_nmos_devices).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/devices/{id}", get(http_nmos_device_by_id).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/sources", get(http_nmos_sources).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/sources/", get(http_nmos_sources).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/sources/{id}", get(http_nmos_source_by_id).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/flows", get(http_nmos_flows).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/flows/", get(http_nmos_flows).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/flows/{id}", get(http_nmos_flow_by_id).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/senders", get(http_nmos_senders).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/senders/", get(http_nmos_senders).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/senders/{id}", get(http_nmos_sender_by_id).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/receivers", get(http_nmos_receivers).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/receivers/", get(http_nmos_receivers).options(http_nmos_options))
        .route("/x-nmos/node/v1.3/receivers/{id}", get(http_nmos_receiver_by_id).options(http_nmos_options))
        .route("/x-nmos/connection", get(http_nmos_conn_versions).options(http_nmos_options))
        .route("/x-nmos/connection/", get(http_nmos_conn_versions).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1", get(http_nmos_conn_root).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/", get(http_nmos_conn_root).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single", get(http_nmos_conn_single).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/", get(http_nmos_conn_single).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/senders", get(http_nmos_is05_senders).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/senders/", get(http_nmos_is05_senders).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/senders/{id}", get(http_nmos_is05_sender_root).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/senders/{id}/", get(http_nmos_is05_sender_root).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/senders/{id}/transporttype", get(http_nmos_is05_sender_tt).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/senders/{id}/constraints", get(http_nmos_is05_sender_constraints).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/senders/{id}/staged", get(http_nmos_is05_sender_staged_get).patch(http_nmos_is05_sender_staged_patch).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/senders/{id}/active", get(http_nmos_is05_sender_active).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/senders/{id}/transportfile", get(http_nmos_is05_sender_sdp).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/receivers", get(http_nmos_is05_receivers).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/receivers/", get(http_nmos_is05_receivers).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/receivers/{id}", get(http_nmos_is05_receiver_root).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/receivers/{id}/", get(http_nmos_is05_receiver_root).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/receivers/{id}/transporttype", get(http_nmos_is05_receiver_tt).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/receivers/{id}/constraints", get(http_nmos_is05_receiver_constraints).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/receivers/{id}/staged", get(http_nmos_is05_receiver_staged_get).patch(http_nmos_is05_receiver_staged_patch).options(http_nmos_options))
        .route("/x-nmos/connection/v1.1/single/receivers/{id}/active", get(http_nmos_is05_receiver_active).options(http_nmos_options))
        .route("/ws", get(ws_upgrade))
        .with_state(state)
}

fn extract_bearer(headers: &HeaderMap) -> Option<&str> {
    let val = headers.get("authorization")?.to_str().ok()?;
    val.strip_prefix("Bearer ").map(str::trim)
}

fn auth_http(
    state: &AppState,
    headers: &HeaderMap,
    peer_ip: std::net::IpAddr,
) -> Result<Session, StatusCode> {
    let dual_active = state
        .ipc
        .snapshot
        .try_read()
        .map(|g| g.is_dual_engineer())
        .unwrap_or(false);
    if let Some(tok) = extract_bearer(headers) {
        return state
            .auth
            .authenticate_token(tok, dual_active)
            .map_err(|e| match e {
                AuthError::RoleDormantInSingleMode | AuthError::AccountDisabled => StatusCode::FORBIDDEN,
                _ => StatusCode::UNAUTHORIZED,
            });
    }
    if state.local_mode && AuthManager::is_loopback(peer_ip) {
        return Ok(Session::local_master());
    }
    Err(StatusCode::UNAUTHORIZED)
}

async fn is_config_mode_allowed(state: &AppState) -> bool {
    if state.ipc.is_connected() {
        return state.ipc.snapshot.read().await.mode() == EngineMode::Config;
    }
    state.diagnostics.status_op_state_is_config()
}

async fn http_diag_client_error(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(body): Json<ClientErrorInput>,
) -> impl IntoResponse {
    let Ok(session) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    };
    let role_s = format!("{:?}", session.role).to_lowercase();
    let count = state.diagnostics.push_client_error(&role_s, body).await;
    (StatusCode::OK, Json(json!({ "ok": true, "buffered": count }))).into_response()
}

async fn http_diag_client_errors(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    if !AuthManager::is_loopback(addr.ip()) {
        let Ok(session) = auth_http(&state, &headers, addr.ip()) else {
            return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
        };
        if !session.is_master() {
            return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" }))).into_response();
        }
    }
    let errors = state.diagnostics.list_client_errors().await;
    (StatusCode::OK, Json(json!({ "count": errors.len(), "errors": errors }))).into_response()
}

async fn http_diag_crash_state(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    let Ok(session) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    };
    if !session.is_master() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" }))).into_response();
    }
    (StatusCode::OK, Json(state.diagnostics.read_crash_state())).into_response()
}

async fn http_diag_crash_ack(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    let Ok(session) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    };
    if !session.is_master() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" }))).into_response();
    }
    if !is_config_mode_allowed(&state).await {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "locked_in_show_mode" }))).into_response();
    }
    let diag = state.diagnostics.clone();
    match tokio::task::spawn_blocking(move || diag.ack_crash_state_sync()).await {
        Ok(Ok(val)) => (StatusCode::OK, Json(val)).into_response(),
        Ok(Err(e)) => (StatusCode::INTERNAL_SERVER_ERROR, Json(json!({ "error": e }))).into_response(),
        Err(e) => (StatusCode::INTERNAL_SERVER_ERROR, Json(json!({ "error": e.to_string() }))).into_response(),
    }
}

async fn http_diag_bug_report_preview(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    let Ok(session) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    };
    if !session.is_master() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" }))).into_response();
    }
    let diag = state.diagnostics.clone();
    match tokio::task::spawn_blocking(move || diag.run_bug_report_preview_sync()).await {
        Ok(Ok(val)) => (StatusCode::OK, Json(val)).into_response(),
        Ok(Err(e)) => (StatusCode::INTERNAL_SERVER_ERROR, Json(json!({ "error": e }))).into_response(),
        Err(e) => (StatusCode::INTERNAL_SERVER_ERROR, Json(json!({ "error": e.to_string() }))).into_response(),
    }
}

#[derive(Debug, Default, Deserialize)]
struct BugReportReq {
    #[serde(default)]
    note: String,
    #[serde(default)]
    category: String,
    #[serde(default)]
    ack_crash: bool,
}

async fn http_diag_bug_report_export(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    body: Option<Json<BugReportReq>>,
) -> impl IntoResponse {
    let Ok(session) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    };
    if !session.is_master() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" }))).into_response();
    }
    if !is_config_mode_allowed(&state).await {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "locked_in_show_mode" }))).into_response();
    }
    let req = body.map(|b| b.0).unwrap_or_default();
    let diag = state.diagnostics.clone();
    let cat = if req.category.is_empty() {
        "other".to_string()
    } else {
        req.category
    };
    match tokio::task::spawn_blocking(move || {
        diag.run_bug_report_export_sync(&req.note, &cat, req.ack_crash)
    })
    .await
    {
        Ok(Ok((filename, bytes))) => {
            let safe_name = filename.replace('"', "");
            let disp = format!("attachment; filename=\"{safe_name}\"");
            (
                StatusCode::OK,
                [
                    (header::CONTENT_TYPE, "application/gzip".to_string()),
                    (header::CONTENT_DISPOSITION, disp),
                ],
                bytes,
            )
                .into_response()
        }
        Ok(Err(e)) => (StatusCode::INTERNAL_SERVER_ERROR, Json(json!({ "error": e }))).into_response(),
        Err(e) => (StatusCode::INTERNAL_SERVER_ERROR, Json(json!({ "error": e.to_string() }))).into_response(),
    }
}

#[derive(Debug, Deserialize)]
struct TempoBpmReq {
    bpm: f32,
}

#[derive(Debug, Deserialize)]
struct TempoSourceReq {
    source: String,
}

#[derive(Debug, Deserialize)]
struct FxTempoSyncReq {
    enabled: bool,
    subdivision: u8,
    delay_ms: Option<f32>,
    feedback: Option<f32>,
}

async fn http_tempo_get(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    if let Err(code) = auth_http(&state, &headers, addr.ip()) {
        return (code, Json(json!({ "error": "unauthorized" }))).into_response();
    }
    Json(state.tempo.state()).into_response()
}

async fn http_tempo_tap(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    let dual = state.ipc.snapshot.read().await.is_dual_engineer();
    let sess = match auth_http(&state, &headers, addr.ip()) {
        Ok(s) => s,
        Err(code) => return (code, Json(json!({ "error": "unauthorized" }))).into_response(),
    };
    if state.auth.authorize_tempo_control(&sess, dual).is_err() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "forbidden" }))).into_response();
    }
    let (upd_bpm, ts) = state.tempo.record_tap(TempoManager::now_ms());
    if let Some(bpm) = upd_bpm {
        let pid = make_param_id(ParamDomain::Console, 0, 0, ParamField::GlobalBpm);
        if state.ipc.apply_param_and_update_shadow(pid, bpm).await.is_ok() {
            let _ = state.ipc.commit_scene(false).await;
        }
    }
    let _ = state.events_tx.send(HubEvent::TempoState(ts.clone()));
    Json(ts).into_response()
}

async fn http_tempo_bpm(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(req): Json<TempoBpmReq>,
) -> impl IntoResponse {
    let dual = state.ipc.snapshot.read().await.is_dual_engineer();
    let sess = match auth_http(&state, &headers, addr.ip()) {
        Ok(s) => s,
        Err(code) => return (code, Json(json!({ "error": "unauthorized" }))).into_response(),
    };
    if state.auth.authorize_tempo_control(&sess, dual).is_err() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "forbidden" }))).into_response();
    }
    let (bpm, ts) = state.tempo.set_bpm(req.bpm);
    let pid = make_param_id(ParamDomain::Console, 0, 0, ParamField::GlobalBpm);
    if state.ipc.apply_param_and_update_shadow(pid, bpm).await.is_ok() {
        let _ = state.ipc.commit_scene(false).await;
    }
    let _ = state.events_tx.send(HubEvent::TempoState(ts.clone()));
    Json(ts).into_response()
}

async fn http_tempo_source(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(req): Json<TempoSourceReq>,
) -> impl IntoResponse {
    let dual = state.ipc.snapshot.read().await.is_dual_engineer();
    let sess = match auth_http(&state, &headers, addr.ip()) {
        Ok(s) => s,
        Err(code) => return (code, Json(json!({ "error": "unauthorized" }))).into_response(),
    };
    if state.auth.authorize_tempo_control(&sess, dual).is_err() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "forbidden" }))).into_response();
    }
    let Some(src) = TempoSource::parse(&req.source) else {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": "invalid_source" }))).into_response();
    };
    let ts = state.tempo.set_source(src);
    let _ = state.events_tx.send(HubEvent::TempoState(ts.clone()));
    Json(ts).into_response()
}

async fn http_fx_tempo_sync(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(slot): AxumPath<u8>,
    Json(req): Json<FxTempoSyncReq>,
) -> impl IntoResponse {
    let (dual, fx_mon_mask) = {
        let sg = state.ipc.snapshot.read().await;
        (sg.is_dual_engineer(), sg.global.fx_mon_mask as u8)
    };
    let sess = match auth_http(&state, &headers, addr.ip()) {
        Ok(s) => s,
        Err(code) => return (code, Json(json!({ "error": "unauthorized" }))).into_response(),
    };
    if !(1..=8).contains(&slot) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": "invalid_slot" }))).into_response();
    }
    let slot0 = slot - 1;
    if state.auth.authorize_fx_tempo(&sess, slot0, fx_mon_mask, dual).is_err() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "forbidden" }))).into_response();
    }
    let Some(ts) = state.tempo.set_fx_sync(slot0, req.enabled, req.subdivision, req.delay_ms, req.feedback) else {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": "invalid_slot" }))).into_response();
    };
    let mut batch = vec![
        SetParamPayload {
            param_id: make_param_id(ParamDomain::Fx, slot0, 0, ParamField::FxTempoSync),
            value: if req.enabled { 1.0 } else { 0.0 },
        },
        SetParamPayload {
            param_id: make_param_id(ParamDomain::Fx, slot0, 0, ParamField::FxSubdivision),
            value: req.subdivision.min(4) as f32,
        },
    ];
    if let Some(ms) = req.delay_ms {
        batch.push(SetParamPayload {
            param_id: make_param_id(ParamDomain::Fx, slot0, 0, ParamField::FxDelayTimeMs),
            value: ms.clamp(10.0, 2500.0),
        });
    }
    if let Some(fb) = req.feedback {
        batch.push(SetParamPayload {
            param_id: make_param_id(ParamDomain::Fx, slot0, 0, ParamField::FxDelayFeedback),
            value: fb.clamp(0.0, 0.95),
        });
    }
    if state.ipc.batch_params(&batch).await.is_ok() {
        let _ = state.ipc.commit_scene(false).await;
    }
    let _ = state.events_tx.send(HubEvent::TempoState(ts.clone()));
    Json(ts).into_response()
}

async fn http_health(State(state): State<AppState>) -> impl IntoResponse {
    Json(json!({
        "status": "ok",
        "version": env!("CARGO_PKG_VERSION"),
        "engine_connected": state.ipc.is_connected(),
        "ws_clients": state.ws_clients.load(Ordering::Relaxed),
        "uptime_s": state.start_time.elapsed().as_secs(),
    }))
}

async fn http_status(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    if let Err(code) = auth_http(&state, &headers, addr.ip()) {
        return (code, Json(json!({ "error": "unauthorized" })));
    }
    let snap = state.ipc.snapshot.read().await.clone();
    let meter = state.meter_rx.borrow().clone();
    (
        StatusCode::OK,
        Json(json!({
            "engine_connected": state.ipc.is_connected(),
            "ws_clients": state.ws_clients.load(Ordering::Relaxed),
            "summary": snap.summary,
            "shm_seq": meter.as_ref().map(|m| m.seq).unwrap_or(0),
            "block_counter": meter.as_ref().map(|m| m.payload.block_counter).unwrap_or(0),
            "sandbox_fault_mask": meter.as_ref().map(|m| m.payload.sandbox_fault_mask).unwrap_or(snap.summary.sandbox_fault_mask),
            "console_mode": if snap.is_dual_engineer() { "dual" } else { "single" },
            "default_master_passcode": state.auth.is_default_master_passcode(),
            "slave_mirror": state.slave_mirror.stats_json(),
            "uptime_s": state.start_time.elapsed().as_secs(),
        })),
    )
}

#[derive(Deserialize)]
struct LoginReq {
    #[serde(default)]
    passcode: Option<String>,
    #[serde(default)]
    username: Option<String>,
    #[serde(default)]
    password: Option<String>,
}

async fn http_login(
    State(state): State<AppState>,
    Json(req): Json<LoginReq>,
) -> impl IntoResponse {
    state.auth.reload_if_changed(false);
    let dual_active = state.ipc.snapshot.read().await.is_dual_engineer();
    let res = if let Some(ref pc) = req.passcode {
        state.auth.authenticate_passcode(pc, dual_active)
    } else if let (Some(ref u), Some(ref p)) = (&req.username, &req.password) {
        if !u.trim().is_empty() {
            state.auth.authenticate_password(u, p, dual_active)
        } else {
            state.auth.authenticate_passcode(p, dual_active)
        }
    } else if let Some(ref p) = req.password {
        state.auth.authenticate_passcode(p, dual_active)
    } else {
        Err(AuthError::InvalidCredentials)
    };
    match res {
        Ok(sess) => (
            StatusCode::OK,
            Json(json!({
                "username": sess.username,
                "label": sess.label,
                "role": sess.role,
                "active_desk": sess.active_desk,
                "aux_sends": sess.aux_sends,
                "visible_channels": sess.visible_channels,
                "token": sess.token,
                "console_mode": if dual_active { "dual" } else { "single" },
                "default_master_passcode": state.auth.is_default_master_passcode(),
            })),
        ),
        Err(e @ AuthError::RoleDormantInSingleMode) | Err(e @ AuthError::AccountDisabled) => (
            StatusCode::FORBIDDEN,
            Json(json!({ "error": e.as_str() })),
        ),
        Err(e) => (
            StatusCode::UNAUTHORIZED,
            Json(json!({ "error": e.as_str() })),
        ),
    }
}

async fn http_list_scenes(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    let Ok(sess) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" })));
    };
    if state.auth.authorize_master_only(&sess).is_err() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" })));
    }
    (StatusCode::OK, Json(json!({ "scenes": state.scenes.list() })))
}

// --- P2-06 Multitrack RF64 / Virtual Soundcheck & Cue Markers (master-only) ---

const MT_REC_DIR: &str = "/mnt/olms-rec";
const MT_MARKERS_DIR: &str = "/var/lib/olms/multitrack-markers";

fn require_master(
    state: &AppState,
    headers: &HeaderMap,
    addr: SocketAddr,
) -> Result<Session, (StatusCode, Json<serde_json::Value>)> {
    let sess = auth_http(state, headers, addr.ip())
        .map_err(|_| (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))))?;
    if state.auth.authorize_master_only(&sess).is_err() {
        return Err((StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" }))));
    }
    Ok(sess)
}

fn is_usb_storage_path(path: &std::path::Path) -> bool {
    use std::os::unix::fs::MetadataExt;
    let mut cur = path.to_path_buf();
    while !cur.exists() {
        if !cur.pop() {
            return false;
        }
    }
    let Ok(md) = std::fs::metadata(&cur) else { return false; };
    let dev = md.dev();
    let maj = (dev >> 8) & 0xfff;
    let min = (dev & 0xff) | ((dev >> 12) & 0xfff00);
    let sys = format!("/sys/dev/block/{maj}:{min}");
    std::fs::canonicalize(sys)
        .map(|p| p.to_string_lossy().contains("/usb"))
        .unwrap_or(false)
}

fn resolve_rec_path(raw: &str) -> Result<String, &'static str> {
    let p = raw.trim();
    if p.is_empty() || p.contains("..") {
        return Err("invalid_path");
    }
    let full = if p.starts_with('/') {
        p.to_string()
    } else {
        format!("{MT_REC_DIR}/{p}")
    };
    if !full.starts_with("/mnt/olms-rec/") {
        return Err("multitrack_path_must_be_under_mnt_olms_rec");
    }
    if is_usb_storage_path(std::path::Path::new(&full)) {
        return Err("usb_storage_forbidden_for_multitrack");
    }
    Ok(full)
}

async fn http_mt_status(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    match state.ipc.get_multitrack_status().await {
        Ok(st) => (StatusCode::OK, Json(json!({ "ok": true, "status": st }))),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.to_string() }))),
    }
}

async fn http_mt_takes(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    let dir = std::path::Path::new(MT_REC_DIR);
    let usb_backed = is_usb_storage_path(dir);
    let mut takes = Vec::new();
    if let Ok(rd) = std::fs::read_dir(dir) {
        for ent in rd.flatten() {
            let path = ent.path();
            if !path.is_file() {
                continue;
            }
            let ext = path.extension().and_then(|s| s.to_str()).unwrap_or("").to_lowercase();
            if ext != "rf64" && ext != "wav" {
                continue;
            }
            let size = ent.metadata().map(|m| m.len()).unwrap_or(0);
            takes.push(json!({
                "name": ent.file_name().to_string_lossy(),
                "path": path.to_string_lossy(),
                "size_bytes": size,
            }));
        }
    }
    (StatusCode::OK, Json(json!({ "ok": true, "root": MT_REC_DIR, "usb_blocked": usb_backed, "takes": takes })))
}

#[derive(Deserialize)]
struct MtPathReq {
    path: String,
    #[serde(default = "default_true")]
    auto_heal: bool,
}

fn default_true() -> bool { true }

async fn http_mt_rec_start(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(req): Json<MtPathReq>,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    let path = match resolve_rec_path(&req.path) {
        Ok(p) => p,
        Err(e) => return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))),
    };
    match state.ipc.rec_start(&path).await {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true, "path": path }))),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.to_string() }))),
    }
}

async fn http_mt_rec_stop(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    match state.ipc.rec_stop().await {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true }))),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.to_string() }))),
    }
}

async fn http_mt_vsc_open(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(req): Json<MtPathReq>,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    let path = match resolve_rec_path(&req.path) {
        Ok(p) => p,
        Err(e) => return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))),
    };
    match state.ipc.vsc_open(&path, req.auto_heal).await {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true, "path": path }))),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.to_string() }))),
    }
}

async fn http_mt_vsc_play(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    match state.ipc.vsc_play().await {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true }))),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.to_string() }))),
    }
}

async fn http_mt_vsc_pause(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    match state.ipc.vsc_pause().await {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true }))),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.to_string() }))),
    }
}

async fn http_mt_vsc_close(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    match state.ipc.vsc_close().await {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true }))),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.to_string() }))),
    }
}

#[derive(Deserialize)]
struct MtSeekReq {
    frame: u64,
}

async fn http_mt_vsc_seek(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(req): Json<MtSeekReq>,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    match state.ipc.vsc_seek(req.frame).await {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true, "frame": req.frame }))),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.to_string() }))),
    }
}

#[derive(Deserialize)]
struct MtVscChReq {
    channel: u8,
    playback: bool,
}

async fn http_mt_vsc_channel(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(req): Json<MtVscChReq>,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    if !(1..=48).contains(&req.channel) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": "channel_out_of_range" })));
    }
    let pid = make_param_id(ParamDomain::Channel, req.channel - 1, 0, ParamField::VscPlayback);
    let val = if req.playback { 1.0 } else { 0.0 };
    if let Err(e) = state.ipc.set_param(pid, val).await {
        return (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.to_string() })));
    }
    state.ipc.update_shadow_param(pid, val).await;
    let _ = state.ipc.commit_scene(false).await;
    (StatusCode::OK, Json(json!({ "ok": true, "channel": req.channel, "playback": req.playback })))
}

#[derive(Deserialize)]
struct MtVscAllReq {
    playback: bool,
}

async fn http_mt_vsc_all(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(req): Json<MtVscAllReq>,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    let val = if req.playback { 1.0 } else { 0.0 };
    let batch: Vec<SetParamPayload> = (0u8..48u8)
        .map(|ch| SetParamPayload {
            param_id: make_param_id(ParamDomain::Channel, ch, 0, ParamField::VscPlayback),
            value: val,
        })
        .collect();
    if let Err(e) = state.ipc.batch_params(&batch).await {
        return (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.to_string() })));
    }
    for p in &batch {
        state.ipc.update_shadow_param(p.param_id, p.value).await;
    }
    let _ = state.ipc.commit_scene(false).await;
    (StatusCode::OK, Json(json!({ "ok": true, "playback": req.playback })))
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct CueMarker {
    id: String,
    label: String,
    frame: u64,
    #[serde(default)]
    take: String,
}

fn markers_file() -> std::path::PathBuf {
    std::path::PathBuf::from(MT_MARKERS_DIR).join("markers.json")
}

fn load_markers() -> Vec<CueMarker> {
    std::fs::read_to_string(markers_file())
        .ok()
        .and_then(|s| serde_json::from_str(&s).ok())
        .unwrap_or_default()
}

fn save_markers_atomic(markers: &[CueMarker]) -> Result<(), String> {
    let dir = std::path::Path::new(MT_MARKERS_DIR);
    std::fs::create_dir_all(dir).map_err(|e| e.to_string())?;
    let tmp = dir.join("markers.json.tmp");
    let data = serde_json::to_vec_pretty(markers).map_err(|e| e.to_string())?;
    std::fs::write(&tmp, data).map_err(|e| e.to_string())?;
    std::fs::rename(&tmp, markers_file()).map_err(|e| e.to_string())?;
    Ok(())
}

async fn http_mt_markers_list(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    (StatusCode::OK, Json(json!({ "ok": true, "markers": load_markers() })))
}

async fn http_mt_markers_save(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(req): Json<CueMarker>,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    if !SceneStore::validate_id(&req.id) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": "invalid_marker_id" })));
    }
    let mut markers = load_markers();
    markers.retain(|m| m.id != req.id);
    markers.push(req.clone());
    markers.sort_by_key(|m| m.frame);
    match save_markers_atomic(&markers) {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true, "marker": req }))),
        Err(e) => (StatusCode::INTERNAL_SERVER_ERROR, Json(json!({ "error": e }))),
    }
}

async fn http_mt_markers_delete(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(id): AxumPath<String>,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    let mut markers = load_markers();
    let before = markers.len();
    markers.retain(|m| m.id != id);
    if markers.len() == before {
        return (StatusCode::NOT_FOUND, Json(json!({ "error": "not_found" })));
    }
    match save_markers_atomic(&markers) {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true, "id": id }))),
        Err(e) => (StatusCode::INTERNAL_SERVER_ERROR, Json(json!({ "error": e }))),
    }
}

async fn http_mt_markers_jump(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(id): AxumPath<String>,
) -> impl IntoResponse {
    if let Err(resp) = require_master(&state, &headers, addr) {
        return resp;
    }
    let Some(m) = load_markers().into_iter().find(|m| m.id == id) else {
        return (StatusCode::NOT_FOUND, Json(json!({ "error": "not_found" })));
    };
    match state.ipc.vsc_seek(m.frame).await {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true, "id": id, "frame": m.frame }))),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.to_string() }))),
    }
}

#[derive(Deserialize)]
struct SaveSceneReq {
    id: String,
    name: Option<String>,
}

async fn http_save_scene(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(req): Json<SaveSceneReq>,
) -> impl IntoResponse {
    let Ok(sess) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" })));
    };
    if state.auth.authorize_master_only(&sess).is_err() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" })));
    }
    if !SceneStore::validate_id(&req.id) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": "invalid_scene_id" })));
    }
    let snap = state.ipc.snapshot.read().await.clone();
    let doc = snap.to_scene_doc(req.id.clone(), req.name.unwrap_or_else(|| req.id.clone()));
    match state.scenes.save(&doc) {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true, "id": req.id }))),
        Err(e) => (StatusCode::INTERNAL_SERVER_ERROR, Json(json!({ "error": e }))),
    }
}

async fn http_delete_scene(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(id): AxumPath<String>,
) -> impl IntoResponse {
    let Ok(sess) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" })));
    };
    if state.auth.authorize_master_only(&sess).is_err() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" })));
    }
    match state.scenes.delete(&id) {
        Ok(()) => (StatusCode::OK, Json(json!({ "ok": true, "id": id }))),
        Err(e) => (StatusCode::NOT_FOUND, Json(json!({ "error": e }))),
    }
}

async fn http_recall_scene(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(id): AxumPath<String>,
) -> impl IntoResponse {
    let Ok(sess) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" })));
    };
    if state.auth.authorize_master_only(&sess).is_err() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" })));
    }
    match recall_scene_doc(&state, &id).await {
        Ok(gen) => (StatusCode::OK, Json(json!({ "ok": true, "id": id, "generation": gen }))),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e }))),
    }
}

async fn recall_scene_doc(state: &AppState, id: &str) -> Result<u64, String> {
    let doc: SceneDocument = state.scenes.load(id)?;
    let mode = state.ipc.snapshot.read().await.mode();
    let batches = doc.to_param_batches(mode == EngineMode::Config);
    for batch in &batches {
        state
            .ipc
            .batch_params(batch)
            .await
            .map_err(|e| e.to_string())?;
        for p in batch {
            state.ipc.update_shadow_param(p.param_id, p.value).await;
        }
    }
    let gen = state
        .ipc
        .commit_scene(true)
        .await
        .map_err(|e| e.to_string())?;
    let _ = state.events_tx.send(HubEvent::SceneCommitted { generation: gen });
    let snap_m = state.ipc.snapshot.read().await.clone();
    state
        .slave_mirror
        .resync_all_online_stageboxes(&snap_m, &state.nodes)
        .await;
    let _ = state.events_tx.send(HubEvent::StateReplaced);
    Ok(gen)
}

#[derive(Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
enum ClientMsg {
    Auth {
        token: Option<String>,
        passcode: Option<String>,
        username: Option<String>,
        password: Option<String>,
    },
    SwitchDesk {
        desk: String,
    },
    CloneFohToMon {
        #[serde(default)]
        channel: u32,
        #[serde(default)]
        clone_all: bool,
    },
    Lock,
    SubscribeViewport {
        #[serde(default)]
        channels: Vec<u8>,
        #[serde(default)]
        buses: Vec<u8>,
        #[serde(default)]
        include_master: Option<bool>,
        #[serde(default)]
        hz: Option<u32>,
    },
    SetParam {
        param_id: u32,
        value: f32,
        #[serde(default)]
        commit: Option<bool>,
    },
    BatchParams {
        params: Vec<ParamPair>,
        #[serde(default)]
        apply_matrix: Option<bool>,
    },
    CommitScene {
        #[serde(default)]
        apply_matrix: Option<bool>,
    },
    SetMode {
        mode: u32,
    },
    SceneSave {
        id: String,
        name: Option<String>,
    },
    SceneRecall {
        id: String,
    },
    Ping {
        ts: Option<u64>,
    },
}

#[derive(Deserialize, Serialize)]
struct ParamPair {
    param_id: u32,
    value: f32,
}


// --- P3-01 Step 5B: Multi-Node Discovery & Master OSC Proxy (Core 0) ---

#[derive(Deserialize)]
struct ProxyOscRequest {
    address: String,
    #[serde(default)]
    args: Vec<serde_json::Value>,
}

fn json_to_osc_arg(v: &serde_json::Value) -> Result<rosc::OscType, &'static str> {
    match v {
        serde_json::Value::Bool(b) => Ok(rosc::OscType::Int(if *b { 1 } else { 0 })),
        serde_json::Value::Number(n) => {
            if let Some(i) = n.as_i64() {
                let i32_val = i32::try_from(i).map_err(|_| "arg_int_out_of_range")?;
                Ok(rosc::OscType::Int(i32_val))
            } else if let Some(f) = n.as_f64() {
                Ok(rosc::OscType::Float(f as f32))
            } else {
                Err("invalid_numeric_arg")
            }
        }
        serde_json::Value::String(st) => Ok(rosc::OscType::String(st.clone())),
        _ => Err("unsupported_osc_arg_type"),
    }
}

async fn http_list_nodes(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> impl IntoResponse {
    if auth_http(&state, &headers, addr.ip()).is_err() {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" })));
    }
    let doc = state.nodes.snapshot();
    (StatusCode::OK, Json(serde_json::to_value(doc).unwrap_or_else(|_| json!({ "nodes": [] }))))
}

async fn http_proxy_node_osc(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(node_id): AxumPath<String>,
    Json(req): Json<ProxyOscRequest>,
) -> impl IntoResponse {
    let sess = match require_master(&state, &headers, addr) {
        Ok(s) => s,
        Err(resp) => return resp,
    };
    let mut osc_args = Vec::with_capacity(req.args.len());
    for a in &req.args {
        match json_to_osc_arg(a) {
            Ok(oa) => osc_args.push(oa),
            Err(e) => return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))),
        }
    }
    let forward_sock = match tokio::net::UdpSocket::bind("0.0.0.0:0").await {
        Ok(s) => s,
        Err(_) => return (StatusCode::BAD_GATEWAY, Json(json!({ "error": "udp_bind_failed" }))),
    };
    let mode = state.ipc.snapshot.read().await.mode();
    match osc_bridge::forward_osc_to_node(
        &forward_sock,
        &state.nodes,
        &node_id,
        &req.address,
        osc_args,
        &sess,
        &state.auth,
        mode,
    )
    .await
    {
        Ok(dst) => (
            StatusCode::OK,
            Json(json!({
                "ok": true,
                "node_id": node_id,
                "target": dst.to_string(),
                "address": req.address,
            })),
        ),
        Err(err) => {
            let status = match err {
                "unauthorized" | "locked_in_show_mode" => StatusCode::FORBIDDEN,
                "node_not_found" => StatusCode::NOT_FOUND,
                "node_offline" | "node_self_loop" => StatusCode::CONFLICT,
                "invalid_osc_address" | "node_invalid_endpoint" => StatusCode::BAD_REQUEST,
                _ => StatusCode::BAD_GATEWAY,
            };
            (status, Json(json!({ "error": err, "node_id": node_id })))
        }
    }
}

async fn ws_upgrade(
    ws: WebSocketUpgrade,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    State(state): State<AppState>,
) -> impl IntoResponse {
    ws.on_upgrade(move |socket| handle_ws_client(socket, addr, state))
}

fn build_state_sync_json(snap: &ConsoleSnapshot, session: &Session) -> serde_json::Value {
    let chs: Vec<serde_json::Value> = snap
        .channels
        .iter()
        .enumerate()
        .filter(|(i, _)| session.can_see_channel(*i as u8))
        .map(|(i, c)| {
            json!({
                "idx": i,
                "fader_gain": c.fader_gain,
                "trim_gain": c.trim_gain,
                "pan": c.pan,
                "flags": c.flags,
                "order": c.order,
            })
        })
        .collect();
    let chs_scoped: Vec<serde_json::Value> = if session.role == Role::Monitor {
        // Blind Monitor desk: shares read-only physical input trim/ADC readout only, never FOH fader/pan.
        snap.channels
            .iter()
            .enumerate()
            .map(|(i, c)| {
                let mc = snap.mon_channels.get(i).copied().unwrap_or_default();
                json!({
                    "idx": i,
                    "trim_gain": c.trim_gain,
                    "mon_fader_gain": mc.fader_gain,
                    "mon_trim_gain": mc.trim_gain,
                    "mon_flags": mc.flags,
                })
            })
            .collect()
    } else {
        chs
    };
    let sends: Vec<serde_json::Value> = if session.is_master() {
        Vec::new()
    } else {
        let mut out = Vec::new();
        for a in 0..16usize {
            if !session.can_access_aux_with_mask(a as u8, snap.aux_mon_mask) {
                continue;
            }
            for ch in 0..48usize {
                if !session.can_see_channel(ch as u8) {
                    continue;
                }
                out.push(json!({ "ch": ch, "aux": a, "gain": snap.ch_aux_sends[ch * 16 + a] }));
            }
        }
        out
    };
    json!({
        "type": "state_sync",
        "role": session.role,
        "label": session.label,
        "active_desk": session.active_desk,
        "console_mode": if snap.is_dual_engineer() { "dual" } else { "single" },
        "aux_mon_mask": snap.aux_mon_mask,
        "engine_connected": true,
        "engine_mode": snap.summary.engine_mode,
        "active_tier_ch": snap.summary.active_tier_ch,
        "scene_generation": snap.summary.scene_generation,
        "master_fader_gain": if session.can_see_master() { snap.summary.master_fader_gain } else { 0.0 },
        "channels": chs_scoped,
        "aux_sends": sends,
    })
}

fn session_can_see_param(session: &Session, param_id: u32, aux_mon_mask: u16, dual_active: bool) -> bool {
    if session.is_master() {
        return true;
    }
    if matches!(session.role, Role::Foh | Role::Monitor) && !dual_active {
        return false;
    }
    match session.role {
        Role::Foh => match param_domain(param_id) {
            Some(ParamDomain::Channel)
            | Some(ParamDomain::Group)
            | Some(ParamDomain::Matrix)
            | Some(ParamDomain::MainMix)
            | Some(ParamDomain::Master)
            | Some(ParamDomain::MediaA)
            | Some(ParamDomain::MediaB)
            | Some(ParamDomain::Talkback)
            | Some(ParamDomain::Monitor)
            | Some(ParamDomain::Vca)
            | Some(ParamDomain::MuteGrp) => true,
            Some(ParamDomain::Aux) => session.can_access_aux_with_mask(param_strip(param_id), aux_mon_mask),
            Some(ParamDomain::Send) => session.can_access_aux_with_mask(param_sub(param_id), aux_mon_mask),
            _ => false,
        },
        Role::Monitor => match param_domain(param_id) {
            Some(ParamDomain::MonChannel)
            | Some(ParamDomain::MonitorB)
            | Some(ParamDomain::TalkbackB)
            | Some(ParamDomain::MuteGrp) => true,
            Some(ParamDomain::Channel) => param_field(param_id) == Some(ParamField::TrimGain),
            Some(ParamDomain::Aux) => session.can_access_aux_with_mask(param_strip(param_id), aux_mon_mask),
            Some(ParamDomain::Send) => session.can_access_aux_with_mask(param_sub(param_id), aux_mon_mask),
            _ => false,
        },
        Role::Musician => match param_domain(param_id) {
            Some(ParamDomain::Send) => {
                session.can_see_channel(param_strip(param_id))
                    && session.can_access_aux_with_mask(param_sub(param_id), aux_mon_mask)
            }
            Some(ParamDomain::Aux) => session.can_access_aux_with_mask(param_strip(param_id), aux_mon_mask),
            _ => false,
        },
        _ => false,
    }
}

async fn handle_ws_client(socket: WebSocket, addr: SocketAddr, state: AppState) {
    let client_id = state.next_client_id.fetch_add(1, Ordering::Relaxed);
    state.ws_clients.fetch_add(1, Ordering::Relaxed);

    let (mut ws_tx, mut ws_rx) = socket.split();
    // Bounded control channel (16 items) isolates slow Wi-Fi tablets cleanly.
    let (ctrl_tx, mut ctrl_rx) = mpsc::channel::<String>(16);
    // Dedicated single-slot drop-oldest meter channel.
    let (meter_slot_tx, mut meter_slot_rx) = watch::channel::<Option<Bytes>>(None);

    let mut session: Option<Session> = if state.local_mode && AuthManager::is_loopback(addr.ip()) {
        Some(Session::local_master())
    } else {
        None
    };

    if let Some(ref s) = session {
        state.active_sessions.write().await.insert(client_id, s.username.clone());
        let snap = state.ipc.snapshot.read().await.clone();
        let _ = ctrl_tx.try_send(
            json!({
                "type": "auth_ok",
                "username": s.username,
                "label": s.label,
                "role": s.role,
                "active_desk": s.active_desk,
                "aux_sends": s.aux_sends,
                "visible_channels": s.visible_channels,
                "default_master_passcode": state.auth.is_default_master_passcode(),
                "auto_local": true,
            })
            .to_string(),
        );
        let _ = ctrl_tx.try_send(build_state_sync_json(&snap, s).to_string());
        let _ = ctrl_tx.try_send(json!({ "type": "tempo_state", "tempo": state.tempo.state() }).to_string());
    }

    let viewport = Arc::new(RwLock::new(Viewport {
        hz: state.default_meter_hz.clamp(10, 60),
        ..Viewport::default()
    }));
    let session_shared = Arc::new(RwLock::new(session.clone()));

    // Writer task: prioritizes control frames, drops superseded binary meter frames.
    let writer = tokio::spawn(async move {
        loop {
            tokio::select! {
                biased;
                maybe_txt = ctrl_rx.recv() => {
                    match maybe_txt {
                        Some(txt) => {
                            if ws_tx.send(Message::Text(txt.into())).await.is_err() {
                                break;
                            }
                        }
                        None => break,
                    }
                }
                changed = meter_slot_rx.changed() => {
                    if changed.is_err() {
                        break;
                    }
                    let maybe_bin = meter_slot_rx.borrow_and_update().clone();
                    if let Some(bin) = maybe_bin {
                        if ws_tx.send(Message::Binary(bin)).await.is_err() {
                            break;
                        }
                    }
                }
            }
        }
    });

    // Per-client meter pump honoring viewport Hz (10..60 Hz) and RBAC.
    let meter_rx = state.meter_rx.clone();
    let vp_meter = viewport.clone();
    let sess_meter = session_shared.clone();
    let ipc_meter = state.ipc.clone();
    let meter_task = tokio::spawn(async move {
        let mut last_seq = u64::MAX;
        loop {
            let hz = vp_meter.read().await.hz.clamp(10, 60);
            tokio::time::sleep(Duration::from_millis((1000 / hz).max(15) as u64)).await;
            let Some(sess) = sess_meter.read().await.clone() else {
                continue;
            };
            let maybe_snap = meter_rx.borrow().clone();
            let Some(snap) = maybe_snap else {
                continue;
            };
            if snap.seq == last_seq {
                continue;
            }
            last_seq = snap.seq;
            let vp = vp_meter.read().await.clone();
            let aux_mask = ipc_meter.snapshot.read().await.aux_mon_mask;
            let frame = encode_meter_frame(&snap, &vp, &sess, aux_mask);
            if meter_slot_tx.send(Some(frame)).is_err() {
                break;
            }
        }
    });

    // Event broadcast forwarder (param echoes, watchdog alerts, clip alerts).
    let mut ev_rx = state.events_tx.subscribe();
    let ctrl_ev = ctrl_tx.clone();
    let sess_ev = session_shared.clone();
    let ipc_ev = state.ipc.clone();
    let ev_task = tokio::spawn(async move {
        while let Ok(ev) = ev_rx.recv().await {
            let Some(sess) = sess_ev.read().await.clone() else {
                continue;
            };
            match ev {
                HubEvent::ParamUpdated { param_id, value } => {
                    let (aux_mask, dual_active) = {
                        let sg = ipc_ev.snapshot.read().await;
                        (sg.aux_mon_mask, sg.is_dual_engineer())
                    };
                    if session_can_see_param(&sess, param_id, aux_mask, dual_active) {
                        let _ = ctrl_ev.try_send(
                            json!({ "type": "param_update", "param_id": param_id, "value": value })
                                .to_string(),
                        );
                    }
                }
                HubEvent::SceneCommitted { generation } => {
                    let _ = ctrl_ev.try_send(
                        json!({ "type": "scene_committed", "generation": generation }).to_string(),
                    );
                }
                HubEvent::Watchdog { kind, detail } => {
                    if sess.is_master() {
                        let _ = ctrl_ev.try_send(
                            json!({ "type": "watchdog_event", "kind": kind, "detail": detail })
                                .to_string(),
                        );
                    }
                }
                HubEvent::ClipAlert { channel, active } => {
                    if sess.can_see_shared_adc_clip() {
                        let _ = ctrl_ev.try_send(
                            json!({ "type": "clip_alert", "channel": channel, "active": active })
                                .to_string(),
                        );
                    }
                }
                HubEvent::TempoState(ts) => {
                    let _ = ctrl_ev.try_send(json!({ "type": "tempo_state", "tempo": ts }).to_string());
                }
                HubEvent::StateReplaced => {
                    let snap = ipc_ev.snapshot.read().await.clone();
                    let _ = ctrl_ev.try_send(build_state_sync_json(&snap, &sess).to_string());
                }
            }
        }
    });

    // Reader loop
    while let Some(Ok(msg)) = ws_rx.next().await {
        match msg {
            Message::Text(txt) => {
                let Ok(cmd) = serde_json::from_str::<ClientMsg>(&txt) else {
                    let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "bad_json" }).to_string());
                    continue;
                };
                match cmd {
                    ClientMsg::Auth { token, passcode, username, password } => {
                        state.auth.reload_if_changed(false);
                        let dual_active = state.ipc.snapshot.read().await.is_dual_engineer();
                        let res = if let Some(t) = token {
                            state.auth.authenticate_token(&t, dual_active)
                        } else if let Some(pc) = passcode {
                            state.auth.authenticate_passcode(&pc, dual_active)
                        } else if let (Some(u), Some(p)) = (username, password.as_deref()) {
                            if !u.trim().is_empty() {
                                state.auth.authenticate_password(&u, p, dual_active)
                            } else {
                                state.auth.authenticate_passcode(p, dual_active)
                            }
                        } else if let Some(p) = password.as_deref() {
                            state.auth.authenticate_passcode(p, dual_active)
                        } else {
                            Err(AuthError::InvalidCredentials)
                        };
                        match res {
                            Ok(s) => {
                                session = Some(s.clone());
                                *session_shared.write().await = Some(s.clone());
                                state.active_sessions.write().await.insert(client_id, s.username.clone());
                                let _ = ctrl_tx.try_send(
                                    json!({
                                        "type": "auth_ok",
                                        "username": s.username,
                                        "label": s.label,
                                        "role": s.role,
                                        "active_desk": s.active_desk,
                                        "aux_sends": s.aux_sends,
                                        "visible_channels": s.visible_channels,
                                        "console_mode": if dual_active { "dual" } else { "single" },
                                        "default_master_passcode": state.auth.is_default_master_passcode(),
                                    })
                                    .to_string(),
                                );
                                let snap = state.ipc.snapshot.read().await.clone();
                                let _ = ctrl_tx.try_send(build_state_sync_json(&snap, &s).to_string());
                                let _ = ctrl_tx.try_send(json!({ "type": "tempo_state", "tempo": state.tempo.state() }).to_string());
                            }
                            Err(e) => {
                                let _ = ctrl_tx.try_send(
                                    json!({ "type": "auth_err", "error": e.as_str() }).to_string(),
                                );
                            }
                        }
                    }
                    ClientMsg::SwitchDesk { desk } => {
                        let Some(ref mut s) = session else {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "unauthenticated" }).to_string());
                            continue;
                        };
                        if !s.can_switch_desk() {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "unauthorized" }).to_string());
                            continue;
                        }
                        let Some(new_desk) = ActiveDesk::parse(&desk) else {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "invalid_desk" }).to_string());
                            continue;
                        };
                        s.active_desk = new_desk;
                        *session_shared.write().await = Some(s.clone());
                        let _ = ctrl_tx.try_send(json!({ "type": "desk_switched", "active_desk": s.active_desk }).to_string());
                        let snap = state.ipc.snapshot.read().await.clone();
                        let _ = ctrl_tx.try_send(build_state_sync_json(&snap, s).to_string());
                    }
                    ClientMsg::CloneFohToMon { channel, clone_all } => {
                        let Some(ref s) = session else {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "unauthenticated" }).to_string());
                            continue;
                        };
                        if state.auth.authorize_master_only(s).is_err() {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "unauthorized" }).to_string());
                            continue;
                        }
                        match state.ipc.clone_foh_to_mon(channel, clone_all).await {
                            Ok(gen) => {
                                let snap_m = state.ipc.snapshot.read().await.clone();
                                if clone_all {
                                    state.slave_mirror.resync_all_online_stageboxes(&snap_m, &state.nodes).await;
                                } else {
                                    state.slave_mirror.resync_channel(&snap_m, &state.nodes, channel as usize).await;
                                }
                                let _ = state.events_tx.send(HubEvent::SceneCommitted { generation: gen });
                            }
                            Err(e) => {
                                let _ = ctrl_tx.try_send(json!({ "type": "error", "error": e.to_string() }).to_string());
                            }
                        }
                    }
                    ClientMsg::Lock => {
                        session = None;
                        *session_shared.write().await = None;
                        state.active_sessions.write().await.remove(&client_id);
                        let _ = ctrl_tx.try_send(json!({ "type": "locked" }).to_string());
                    }
                    ClientMsg::Ping { ts } => {
                        let _ = ctrl_tx.try_send(json!({ "type": "pong", "ts": ts }).to_string());
                    }
                    ClientMsg::SubscribeViewport { channels, buses, include_master, hz } => {
                        let Some(ref s) = session else {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "unauthenticated" }).to_string());
                            continue;
                        };
                        let mut vp = viewport.write().await;
                        vp.channels = channels
                            .into_iter()
                            .filter(|&c| (c as usize) < 48 && s.can_see_channel(c))
                            .collect();
                        let aux_mask = state.ipc.snapshot.read().await.aux_mon_mask;
                        vp.buses = buses
                            .into_iter()
                            .filter(|&b| (b as usize) < 16 && s.can_access_aux_with_mask(b, aux_mask))
                            .collect();
                        if let Some(im) = include_master {
                            vp.include_master = im && s.can_see_master();
                        }
                        if let Some(h) = hz {
                            vp.hz = h.clamp(10, 60);
                        }
                    }
                    ClientMsg::SetParam { param_id, value, commit } => {
                        let Some(ref s) = session else {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "unauthenticated" }).to_string());
                            continue;
                        };
                        let (mode, aux_mask, dual_active) = {
                            let sg = state.ipc.snapshot.read().await;
                            (sg.mode(), sg.aux_mon_mask, sg.is_dual_engineer())
                        };
                        if let Err(e) = state.auth.authorize_param_with_context(s, param_id, mode, aux_mask, dual_active) {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": e.as_str() }).to_string());
                            continue;
                        }
                        if let Err(e) = state.ipc.apply_param_and_update_shadow(param_id, value).await {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": e.to_string() }).to_string());
                            continue;
                        }
                        if commit.unwrap_or(true) {
                            let dom_opt = param_domain(param_id);
                            let apply_mx = dom_opt == Some(ParamDomain::Send)
                                || (matches!(dom_opt, Some(ParamDomain::MediaA | ParamDomain::MediaB))
                                    && param_field(param_id) == Some(ParamField::SendGain));
                            let _ = state.ipc.commit_scene(apply_mx).await;
                        }
                        let snap_m = state.ipc.snapshot.read().await.clone();
                        state.slave_mirror.mirror_param_change(&snap_m, &state.nodes, param_id).await;
                        let _ = state.events_tx.send(HubEvent::ParamUpdated { param_id, value });
                    }
                    ClientMsg::BatchParams { params, apply_matrix } => {
                        let Some(ref s) = session else {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "unauthenticated" }).to_string());
                            continue;
                        };
                        let (mode, aux_mask, dual_active) = {
                            let sg = state.ipc.snapshot.read().await;
                            (sg.mode(), sg.aux_mon_mask, sg.is_dual_engineer())
                        };
                        let mut valid = Vec::with_capacity(params.len());
                        let mut denied_err: Option<&'static str> = None;
                        for pair in params {
                            if let Err(e) = state.auth.authorize_param_with_context(s, pair.param_id, mode, aux_mask, dual_active) {
                                denied_err = Some(e.as_str());
                                break;
                            }
                            valid.push(SetParamPayload { param_id: pair.param_id, value: pair.value });
                        }
                        if let Some(err_s) = denied_err {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": err_s }).to_string());
                            continue;
                        }
                        if state.ipc.batch_params(&valid).await.is_ok() {
                            for p in &valid {
                                state.ipc.update_shadow_param(p.param_id, p.value).await;
                            }
                            if let Ok(gen) = state.ipc.commit_scene(apply_matrix.unwrap_or(true)).await {
                                let snap_m = state.ipc.snapshot.read().await.clone();
                                for p in &valid {
                                    state.slave_mirror.mirror_param_change(&snap_m, &state.nodes, p.param_id).await;
                                }
                                let _ = state.events_tx.send(HubEvent::SceneCommitted { generation: gen });
                            }
                        }
                    }
                    ClientMsg::CommitScene { apply_matrix } => {
                        let Some(ref s) = session else {
                            continue;
                        };
                        if state.auth.authorize_master_only(s).is_err() {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "unauthorized" }).to_string());
                            continue;
                        }
                        if let Ok(gen) = state.ipc.commit_scene(apply_matrix.unwrap_or(true)).await {
                            let _ = state.events_tx.send(HubEvent::SceneCommitted { generation: gen });
                        }
                    }
                    ClientMsg::SetMode { mode } => {
                        let Some(ref s) = session else {
                            continue;
                        };
                        if state.auth.authorize_master_only(s).is_err() {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "unauthorized" }).to_string());
                            continue;
                        }
                        let em = EngineMode::from_u32(mode);
                        if state.ipc.set_mode(em).await.is_ok() {
                            let _ = state.events_tx.send(HubEvent::Watchdog {
                                kind: "mode_changed".to_string(),
                                detail: json!({ "mode": em as u32 }),
                            });
                        }
                    }
                    ClientMsg::SceneSave { id, name } => {
                        let Some(ref s) = session else {
                            continue;
                        };
                        if state.auth.authorize_master_only(s).is_err() {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "unauthorized" }).to_string());
                            continue;
                        }
                        let snap = state.ipc.snapshot.read().await.clone();
                        let doc = snap.to_scene_doc(id.clone(), name.unwrap_or_else(|| id.clone()));
                        match state.scenes.save(&doc) {
                            Ok(()) => {
                                let _ = ctrl_tx.try_send(json!({ "type": "scene_saved", "id": id }).to_string());
                            }
                            Err(e) => {
                                let _ = ctrl_tx.try_send(json!({ "type": "error", "error": e }).to_string());
                            }
                        }
                    }
                    ClientMsg::SceneRecall { id } => {
                        let Some(ref s) = session else {
                            continue;
                        };
                        if state.auth.authorize_master_only(s).is_err() {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": "unauthorized" }).to_string());
                            continue;
                        }
                        if let Err(e) = recall_scene_doc(&state, &id).await {
                            let _ = ctrl_tx.try_send(json!({ "type": "error", "error": e }).to_string());
                        }
                    }
                }
            }
            Message::Close(_) => break,
            _ => {}
        }
    }

    meter_task.abort();
    ev_task.abort();
    writer.abort();
    state.active_sessions.write().await.remove(&client_id);
    state.ws_clients.fetch_sub(1, Ordering::Relaxed);
}


fn nmos_cors_json(status: StatusCode, body: serde_json::Value) -> axum::response::Response {
    (
        status,
        [
            (header::ACCESS_CONTROL_ALLOW_ORIGIN, "*"),
            (header::ACCESS_CONTROL_ALLOW_METHODS, "GET, PATCH, OPTIONS"),
            (header::ACCESS_CONTROL_ALLOW_HEADERS, "Content-Type, Authorization"),
        ],
        Json(body),
    )
        .into_response()
}

fn nmos_disabled_resp() -> axum::response::Response {
    nmos_cors_json(
        StatusCode::NOT_FOUND,
        json!({
            "code": 404,
            "error": "NMOS disabled",
            "debug": "Set OLMS_CONTROL_HUB_NMOS_ENABLED=1 in /etc/olms/control-hub.conf (NOT LAB-CERTIFIED)"
        }),
    )
}

fn nmos_err_resp(err: NmosError) -> axum::response::Response {
    let st = StatusCode::from_u16(err.status).unwrap_or(StatusCode::INTERNAL_SERVER_ERROR);
    nmos_cors_json(st, err.to_json())
}

async fn http_nmos_options() -> axum::response::Response {
    (
        StatusCode::NO_CONTENT,
        [
            (header::ACCESS_CONTROL_ALLOW_ORIGIN, "*"),
            (header::ACCESS_CONTROL_ALLOW_METHODS, "GET, PATCH, OPTIONS"),
            (header::ACCESS_CONTROL_ALLOW_HEADERS, "Content-Type, Authorization"),
        ],
    )
        .into_response()
}

async fn http_clock_status(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> axum::response::Response {
    if auth_http(&state, &headers, addr.ip()).is_err() {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    }
    let clock = state.clock.clone();
    let (status, candidates) = tokio::task::spawn_blocking(move || {
        (clock.read_status(), clock.list_candidates_sync())
    })
    .await
    .unwrap_or_else(|_| (state.clock.read_status(), json!([])));
    let config_mode = is_config_mode_allowed(&state).await;
    (
        StatusCode::OK,
        Json(json!({
            "status": status,
            "candidates": candidates,
            "config_mode": config_mode,
        })),
    )
        .into_response()
}

async fn http_clock_source(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(body): Json<SetClockRequest>,
) -> axum::response::Response {
    let Ok(session) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    };
    if !session.is_master() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" }))).into_response();
    }
    if !is_config_mode_allowed(&state).await {
        return (
            StatusCode::LOCKED,
            Json(json!({
                "error": "locked_in_show_mode",
                "message": "Master Clock changes are permitted in CONFIG MODE only."
            })),
        )
            .into_response();
    }
    let src = match validate_clock_source(body.source.trim()) {
        Ok(s) => s,
        Err(e) => {
            return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
        }
    };
    let dev_owned = body.device.as_deref().map(str::trim).unwrap_or("").to_string();
    if !dev_owned.is_empty() {
        if let Err(e) = validate_alsa_device(&dev_owned) {
            return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
        }
    }
    if matches!(src, "word-clock" | "hw-bridge") && dev_owned.is_empty() {
        return (
            StatusCode::BAD_REQUEST,
            Json(json!({
                "error": "clock_device_required",
                "message": "Selected clock source requires an explicit ALSA device (hw:...)."
            })),
        )
            .into_response();
    }
    let fb_opt = match body.fallback.as_deref().map(str::trim).filter(|s| !s.is_empty()) {
        Some(raw) => match validate_fallback(raw) {
            Ok(fb) => Some(fb.to_string()),
            Err(e) => {
                return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
            }
        },
        None => None,
    };

    let clock = state.clock.clone();
    let apply = body.apply;
    let res = tokio::task::spawn_blocking(move || {
        let dev_arg = if dev_owned.is_empty() {
            None
        } else {
            Some(dev_owned.as_str())
        };
        let out = clock.apply_source_sync(src, dev_arg, fb_opt.as_deref(), apply)?;
        Ok::<(String, serde_json::Value), String>((out, clock.read_status()))
    })
    .await;

    match res {
        Ok(Ok((msg, status))) => (
            StatusCode::OK,
            Json(json!({
                "ok": true,
                "applied": apply,
                "message": msg,
                "status": status,
                "config_mode": true,
            })),
        )
            .into_response(),
        Ok(Err(err)) => (
            StatusCode::INTERNAL_SERVER_ERROR,
            Json(json!({ "error": "clock_update_failed", "detail": err })),
        )
            .into_response(),
        Err(_) => (
            StatusCode::INTERNAL_SERVER_ERROR,
            Json(json!({ "error": "clock_task_panicked" })),
        )
            .into_response(),
    }
}


#[derive(Debug, Default, Deserialize)]
struct PluginGuiQuery {
    token: Option<String>,
    node_id: Option<String>,
}

fn auth_plugin_gui_http(
    state: &AppState,
    headers: &HeaderMap,
    peer_ip: std::net::IpAddr,
    query_token: Option<&str>,
) -> Result<Session, (StatusCode, &'static str)> {
    let session = if extract_bearer(headers).is_some() {
        auth_http(state, headers, peer_ip).map_err(|s| (s, "unauthorized"))?
    } else if let Some(tok) = query_token.filter(|t| !t.is_empty()) {
        let dual_active = state
            .ipc
            .snapshot
            .try_read()
            .map(|g| g.is_dual_engineer())
            .unwrap_or(false);
        state
            .auth
            .authenticate_token(tok, dual_active)
            .map_err(|e| match e {
                AuthError::RoleDormantInSingleMode | AuthError::AccountDisabled => (StatusCode::FORBIDDEN, "forbidden"),
                _ => (StatusCode::UNAUTHORIZED, "unauthorized"),
            })?
    } else if state.local_mode && AuthManager::is_loopback(peer_ip) {
        Session::local_master()
    } else {
        return Err((StatusCode::UNAUTHORIZED, "unauthorized"));
    };
    authorize_plugin_gui(&session.role).map_err(|e| (StatusCode::FORBIDDEN, e))?;
    Ok(session)
}

async fn http_plugin_gui_status(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Query(q): Query<PluginGuiQuery>,
) -> axum::response::Response {
    if let Err((code, msg)) = auth_plugin_gui_http(&state, &headers, addr.ip(), q.token.as_deref()) {
        return (code, Json(json!({ "error": msg }))).into_response();
    }
    let (target, host_node) = if let Some(nid) = q.node_id.as_deref().filter(|s| !s.is_empty()) {
        match state.nodes.resolve_plugin_gui_target(nid) {
            Ok((ip, port)) => (SocketAddr::new(ip, port), nid.to_string()),
            Err(e) => return (StatusCode::BAD_GATEWAY, Json(json!({ "error": e.as_str() }))).into_response(),
        }
    } else {
        (state.plugin_gui.daemon_addr, "Master".to_string())
    };
    match forward_http(target, "GET", "/status", None).await {
        Ok(up) => {
            if let Ok(mut v) = serde_json::from_slice::<serde_json::Value>(&up.body) {
                if let Some(obj) = v.as_object_mut() {
                    obj.insert("host_node".to_string(), json!(host_node));
                }
                return (StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK), Json(v)).into_response();
            }
            (StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK), up.body).into_response()
        }
        Err(_) if host_node == "Master" => {
            (StatusCode::OK, Json(state.plugin_gui.read_local_status_fallback())).into_response()
        }
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e }))).into_response(),
    }
}

async fn http_plugin_gui_open(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(mut payload): Json<serde_json::Value>,
) -> axum::response::Response {
    let session = match auth_plugin_gui_http(&state, &headers, addr.ip(), None) {
        Ok(s) => s,
        Err((code, msg)) => return (code, Json(json!({ "error": msg }))).into_response(),
    };
    if let Some(fmt) = payload.get("format").and_then(|v| v.as_str()) {
        if let Err(e) = validate_plugin_format(fmt) {
            return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
        }
    }
    if let Some(p) = payload.get("path_or_uri").and_then(|v| v.as_str()) {
        if !p.is_empty() && payload.get("format").and_then(|v| v.as_str()) != Some("bridge") {
            if let Err(e) = validate_path_or_uri(p) {
                return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
            }
        }
    }
    let desk = match session.role {
        Role::Foh => "foh".to_string(),
        Role::Monitor => "mon".to_string(),
        Role::Master => payload.get("desk").and_then(|v| v.as_str()).unwrap_or("master").to_string(),
        Role::Musician | Role::Unknown => return (StatusCode::FORBIDDEN, Json(json!({ "error": "plugin_gui_forbidden_for_musician" }))).into_response(),
    };
    let node_id = payload
        .get("node_id")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .trim()
        .to_string();
    let (target, host_node) = if !node_id.is_empty() {
        match state.nodes.resolve_plugin_gui_target(&node_id) {
            Ok((ip, port)) => (SocketAddr::new(ip, port), node_id.clone()),
            Err(e) => {
                let st = if matches!(e, crate::nodes::NodeResolveError::SelfLoop) {
                    StatusCode::CONFLICT
                } else {
                    StatusCode::BAD_GATEWAY
                };
                return (st, Json(json!({ "error": e.as_str() }))).into_response();
            }
        }
    } else {
        (state.plugin_gui.daemon_addr, "Master".to_string())
    };
    let dual_active = state.ipc.snapshot.read().await.is_dual_engineer();
    if let Some(obj) = payload.as_object_mut() {
        obj.insert("desk".to_string(), json!(desk));
        obj.insert("dual_engineer".to_string(), json!(dual_active));
        if obj.get("client_id").and_then(|v| v.as_str()).unwrap_or("").is_empty() {
            obj.insert("client_id".to_string(), json!(session.username));
        }
    }
    let body = serde_json::to_vec(&payload).unwrap_or_default();
    match forward_http(target, "POST", "/sessions/open", Some(&body)).await {
        Ok(up) => {
            if let Ok(mut v) = serde_json::from_slice::<serde_json::Value>(&up.body) {
                if let Some(sess_obj) = v.get_mut("session").and_then(|x| x.as_object_mut()) {
                    sess_obj.insert("host_node".to_string(), json!(host_node));
                    if let Some(sid) = sess_obj.get("session_id").and_then(|x| x.as_str()).map(str::to_string) {
                        state.plugin_gui.remember_session(&sid, target, &host_node).await;
                        sess_obj.insert("viewer_url".to_string(), json!(format!("/plugin-gui/viewer/{sid}")));
                    }
                }
                return (StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK), Json(v)).into_response();
            }
            (StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK), up.body).into_response()
        }
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e, "render_mode": "generic_params" }))).into_response(),
    }
}

async fn http_plugin_gui_heartbeat(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(session_id): AxumPath<String>,
    Query(q): Query<PluginGuiQuery>,
) -> axum::response::Response {
    if let Err((code, msg)) = auth_plugin_gui_http(&state, &headers, addr.ip(), q.token.as_deref()) {
        return (code, Json(json!({ "error": msg }))).into_response();
    }
    if let Err(e) = validate_pg_ident(&session_id) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
    }
    let (target, host_node) = state.plugin_gui.resolve_session_target(&session_id).await;
    let path = format!("/sessions/{session_id}/heartbeat");
    match forward_http(target, "POST", &path, Some(b"{}")).await {
        Ok(up) => {
            if let Ok(mut v) = serde_json::from_slice::<serde_json::Value>(&up.body) {
                if let Some(sess_obj) = v.get_mut("session").and_then(|x| x.as_object_mut()) {
                    sess_obj.insert("host_node".to_string(), json!(host_node));
                }
                return (StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK), Json(v)).into_response();
            }
            (StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK), up.body).into_response()
        }
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e }))).into_response(),
    }
}

async fn http_plugin_gui_input(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(session_id): AxumPath<String>,
    Query(q): Query<PluginGuiQuery>,
    Json(payload): Json<serde_json::Value>,
) -> axum::response::Response {
    if let Err((code, msg)) = auth_plugin_gui_http(&state, &headers, addr.ip(), q.token.as_deref()) {
        return (code, Json(json!({ "error": msg }))).into_response();
    }
    if let Err(e) = validate_pg_ident(&session_id) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
    }
    let (target, _) = state.plugin_gui.resolve_session_target(&session_id).await;
    let path = format!("/sessions/{session_id}/input");
    let body = serde_json::to_vec(&payload).unwrap_or_default();
    match forward_http(target, "POST", &path, Some(&body)).await {
        Ok(up) => (
            StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK),
            [(header::CONTENT_TYPE, up.content_type)],
            up.body,
        )
            .into_response(),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e }))).into_response(),
    }
}

async fn http_plugin_gui_close(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(session_id): AxumPath<String>,
    Query(q): Query<PluginGuiQuery>,
) -> axum::response::Response {
    if let Err((code, msg)) = auth_plugin_gui_http(&state, &headers, addr.ip(), q.token.as_deref()) {
        return (code, Json(json!({ "error": msg }))).into_response();
    }
    if let Err(e) = validate_pg_ident(&session_id) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
    }
    let (target, _) = state.plugin_gui.resolve_session_target(&session_id).await;
    let path = format!("/sessions/{session_id}");
    state.plugin_gui.forget_session(&session_id).await;
    match forward_http(target, "DELETE", &path, None).await {
        Ok(up) => (
            StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK),
            [(header::CONTENT_TYPE, up.content_type)],
            up.body,
        )
            .into_response(),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e }))).into_response(),
    }
}

async fn http_plugin_gui_http_proxy(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath((session_id, subpath)): AxumPath<(String, String)>,
    Query(q): Query<PluginGuiQuery>,
) -> axum::response::Response {
    if let Err((code, msg)) = auth_plugin_gui_http(&state, &headers, addr.ip(), q.token.as_deref()) {
        return (code, Json(json!({ "error": msg }))).into_response();
    }
    if let Err(e) = validate_pg_ident(&session_id) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
    }
    let clean = match sanitize_proxy_subpath(&subpath) {
        Ok(c) => c,
        Err(e) => return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response(),
    };
    let inm = headers.get(header::IF_NONE_MATCH).and_then(|v| v.to_str().ok());
    let (target, _) = state.plugin_gui.resolve_session_target(&session_id).await;
    let path = format!("/sessions/{session_id}/http/{clean}");
    match forward_http_with_etag(target, "GET", &path, None, inm).await {
        Ok(up) => {
            let mut resp_hdrs = HeaderMap::new();
            if let Ok(hv) = axum::http::HeaderValue::from_str(&up.content_type) {
                resp_hdrs.insert(header::CONTENT_TYPE, hv);
            }
            if let Some(et) = up.etag.as_deref() {
                if let Ok(hv) = axum::http::HeaderValue::from_str(et) {
                    resp_hdrs.insert(header::ETAG, hv);
                }
            }
            (
                StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK),
                resp_hdrs,
                up.body,
            )
                .into_response()
        }
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e }))).into_response(),
    }
}

async fn http_plugin_gui_ws_proxy(
    ws: WebSocketUpgrade,
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(session_id): AxumPath<String>,
    Query(q): Query<PluginGuiQuery>,
) -> axum::response::Response {
    if let Err((code, msg)) = auth_plugin_gui_http(&state, &headers, addr.ip(), q.token.as_deref()) {
        return (code, Json(json!({ "error": msg }))).into_response();
    }
    if validate_pg_ident(&session_id).is_err() {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": "invalid_identifier" }))).into_response();
    }
    let (target, _) = state.plugin_gui.resolve_session_target(&session_id).await;
    let path = format!("/sessions/{session_id}/stream");
    ws.on_upgrade(move |socket| proxy_ws_to_upstream(socket, target, path))
}

async fn http_plugin_gui_bridges_list(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> axum::response::Response {
    if let Err((code, msg)) = auth_plugin_gui_http(&state, &headers, addr.ip(), None) {
        return (code, Json(json!({ "error": msg }))).into_response();
    }
    match forward_http(state.plugin_gui.daemon_addr, "GET", "/bridges", None).await {
        Ok(up) => (
            StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK),
            [(header::CONTENT_TYPE, up.content_type)],
            up.body,
        )
            .into_response(),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e }))).into_response(),
    }
}

async fn http_plugin_gui_bridge_register(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(payload): Json<serde_json::Value>,
) -> axum::response::Response {
    if let Err((code, msg)) = auth_plugin_gui_http(&state, &headers, addr.ip(), None) {
        return (code, Json(json!({ "error": msg }))).into_response();
    }
    if payload.get("iem_path").and_then(|v| v.as_bool()) == Some(true) {
        return (
            StatusCode::FORBIDDEN,
            Json(json!({ "error": "uncertified_bridge_forbidden_on_iem" })),
        )
            .into_response();
    }
    let Some(bid) = payload.get("bridge_id").and_then(|v| v.as_str()) else {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": "invalid_identifier" }))).into_response();
    };
    if let Err(e) = validate_pg_ident(bid) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
    }
    let Some(wid) = payload.get("x11_window_id").and_then(|v| v.as_str()) else {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": "invalid_x11_window_id" }))).into_response();
    };
    if let Err(e) = validate_x11_window_id(wid) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
    }
    if let Some(disp) = payload.get("display").and_then(|v| v.as_str()).filter(|s| !s.is_empty()) {
        if let Err(e) = validate_display_name(disp) {
            return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
        }
    }
    let body = serde_json::to_vec(&payload).unwrap_or_default();
    match forward_http(state.plugin_gui.daemon_addr, "POST", "/bridge/register", Some(&body)).await {
        Ok(up) => (
            StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK),
            [(header::CONTENT_TYPE, up.content_type)],
            up.body,
        )
            .into_response(),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e }))).into_response(),
    }
}

async fn http_plugin_gui_bridge_delete(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(bridge_id): AxumPath<String>,
) -> axum::response::Response {
    if let Err((code, msg)) = auth_plugin_gui_http(&state, &headers, addr.ip(), None) {
        return (code, Json(json!({ "error": msg }))).into_response();
    }
    if let Err(e) = validate_pg_ident(&bridge_id) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
    }
    let path = format!("/bridge/{bridge_id}");
    match forward_http(state.plugin_gui.daemon_addr, "DELETE", &path, None).await {
        Ok(up) => (
            StatusCode::from_u16(up.status).unwrap_or(StatusCode::OK),
            [(header::CONTENT_TYPE, up.content_type)],
            up.body,
        )
            .into_response(),
        Err(e) => (StatusCode::BAD_GATEWAY, Json(json!({ "error": e }))).into_response(),
    }
}

async fn http_plugin_gui_viewer(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(session_id): AxumPath<String>,
    Query(q): Query<PluginGuiQuery>,
) -> axum::response::Response {
    if let Err((code, msg)) = auth_plugin_gui_http(&state, &headers, addr.ip(), q.token.as_deref()) {
        return (code, Json(json!({ "error": msg }))).into_response();
    }
    match state.plugin_gui.render_wrapper_html(&session_id) {
        Ok(html) => (
            StatusCode::OK,
            [(header::CONTENT_TYPE, "text/html; charset=utf-8")],
            html,
        )
            .into_response(),
        Err(e) => (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response(),
    }
}

async fn http_rack_io_status(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> axum::response::Response {
    if auth_http(&state, &headers, addr.ip()).is_err() {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    }
    let rack = state.rack_io.clone();
    let status = tokio::task::spawn_blocking(move || rack.read_status())
        .await
        .unwrap_or_else(|_| state.rack_io.read_status());
    let config_mode = is_config_mode_allowed(&state).await;
    (
        StatusCode::OK,
        Json(json!({
            "ok": true,
            "config_mode": config_mode,
            "status": status,
        })),
    )
        .into_response()
}

async fn http_rack_io_mode(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Json(body): Json<SetRackIoModeRequest>,
) -> axum::response::Response {
    let Ok(session) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    };
    if !session.is_master() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" }))).into_response();
    }
    if !is_config_mode_allowed(&state).await {
        return (
            StatusCode::LOCKED,
            Json(json!({
                "error": "locked_in_show_mode",
                "message": "Rack I/O mode changes are permitted in CONFIG MODE only."
            })),
        )
            .into_response();
    }

    let mut args: Vec<String> = vec!["rack-io".to_string()];
    if body.revert_aoip {
        args.push("revert-aoip".to_string());
    } else {
        let mode = match validate_io_mode(&body.mode) {
            Ok(m) => m,
            Err(e) => return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response(),
        };
        args.push("mode".to_string());
        args.push(mode.to_string());
        if let Some(ref r) = body.role {
            let rr = match validate_slave_role(r) {
                Ok(v) => v,
                Err(e) => return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response(),
            };
            args.push("--role".to_string());
            args.push(rr.to_string());
        }
        if let Some(ref dev) = body.device {
            let d = dev.trim();
            if !d.is_empty() {
                if let Err(e) = validate_alsa_device(d) {
                    return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
                }
                args.push("--device".to_string());
                args.push(d.to_string());
            }
        }
        if let Some(sr) = body.sample_rate {
            if let Err(e) = validate_sample_rate(sr) {
                return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
            }
            args.push("--sr".to_string());
            args.push(sr.to_string());
        }
        if body.replace {
            args.push("--replace".to_string());
        }
        if body.integrate {
            args.push("--integrate".to_string());
        }
        if body.hw_clock_synced {
            args.push("--hw-clock-synced".to_string());
        }
        if let Some(ref pn) = body.profile_name {
            let pn_t = pn.trim();
            if !pn_t.is_empty() {
                if let Err(e) = validate_ident(pn_t) {
                    return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
                }
                args.push("--profile-name".to_string());
                args.push(pn_t.to_string());
            }
        }
    }
    if body.apply {
        args.push("--apply".to_string());
    }

    let rack = state.rack_io.clone();
    let res = tokio::task::spawn_blocking(move || {
        let out = rack.apply_mode_sync(&args)?;
        Ok::<(String, serde_json::Value), String>((out, rack.read_status()))
    })
    .await;

    match res {
        Ok(Ok((msg, status))) => (
            StatusCode::OK,
            Json(json!({ "ok": true, "message": msg, "status": status })),
        )
            .into_response(),
        Ok(Err(err)) => (
            StatusCode::INTERNAL_SERVER_ERROR,
            Json(json!({ "error": "rack_io_mode_failed", "detail": err })),
        )
            .into_response(),
        Err(_) => (
            StatusCode::INTERNAL_SERVER_ERROR,
            Json(json!({ "error": "rack_io_task_panicked" })),
        )
            .into_response(),
    }
}

async fn http_rack_io_slot(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    axum::extract::Path(id): axum::extract::Path<u32>,
    headers: HeaderMap,
    Json(body): Json<UpdateRackSlotRequest>,
) -> axum::response::Response {
    let Ok(session) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    };
    if !session.is_master() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" }))).into_response();
    }
    if let Err(e) = validate_slot_id(id) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
    }
    if body.has_structural_fields() && !is_config_mode_allowed(&state).await {
        return (
            StatusCode::LOCKED,
            Json(json!({
                "error": "locked_in_show_mode",
                "message": "Structural slot routing edits are permitted in CONFIG MODE only."
            })),
        )
            .into_response();
    }

    let mut args: Vec<String> = vec!["rack-io".to_string(), "slot".to_string(), id.to_string()];
    if let Some(v) = body.in_trim_db {
        if let Err(e) = validate_trim_db(v) {
            return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
        }
        args.push("--in-trim".to_string());
        args.push(format!("{v:.2}"));
    }
    if let Some(v) = body.out_trim_db {
        if let Err(e) = validate_trim_db(v) {
            return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
        }
        args.push("--out-trim".to_string());
        args.push(format!("{v:.2}"));
    }
    if let Some(pol) = body.polarity_invert {
        args.push("--polarity".to_string());
        args.push(if pol { "on" } else { "off" }.to_string());
    }
    if let Some(byp) = body.bypass {
        args.push("--bypass".to_string());
        args.push(if byp { "on" } else { "off" }.to_string());
    }
    if let Some(ref tr) = body.transport {
        let t = match validate_transport(tr) {
            Ok(v) => v,
            Err(e) => return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response(),
        };
        args.push("--transport".to_string());
        args.push(t.to_string());
    }
    if let Some(ref ir) = body.insert_role {
        let r = match validate_insert_role(ir) {
            Ok(v) => v,
            Err(e) => return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response(),
        };
        args.push("--insert-role".to_string());
        args.push(r.to_string());
    }
    if let Some(ref nl) = body.nominal_level {
        let n = match validate_nominal_level(nl) {
            Ok(v) => v,
            Err(e) => return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response(),
        };
        args.push("--nominal".to_string());
        args.push(n.to_string());
    }
    if let Some(g) = body.pdc_group {
        args.push("--pdc-group".to_string());
        args.push(if g == 0 { "none".to_string() } else { g.to_string() });
    }

    let rack = state.rack_io.clone();
    let res = tokio::task::spawn_blocking(move || rack.update_slot_sync(&args)).await;
    match res {
        Ok(Ok(msg)) => (StatusCode::OK, Json(json!({ "ok": true, "message": msg }))).into_response(),
        Ok(Err(err)) => (
            StatusCode::INTERNAL_SERVER_ERROR,
            Json(json!({ "error": "rack_io_slot_failed", "detail": err })),
        )
            .into_response(),
        Err(_) => (
            StatusCode::INTERNAL_SERVER_ERROR,
            Json(json!({ "error": "rack_io_task_panicked" })),
        )
            .into_response(),
    }
}

async fn http_rack_io_calibrate(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    axum::extract::Path(id): axum::extract::Path<u32>,
    headers: HeaderMap,
    Json(body): Json<CalibrateSlotRequest>,
) -> axum::response::Response {
    let Ok(session) = auth_http(&state, &headers, addr.ip()) else {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    };
    if !session.is_master() {
        return (StatusCode::FORBIDDEN, Json(json!({ "error": "master_only" }))).into_response();
    }
    if let Err(e) = validate_slot_id(id) {
        return (StatusCode::BAD_REQUEST, Json(json!({ "error": e }))).into_response();
    }
    if !is_config_mode_allowed(&state).await {
        return (
            StatusCode::LOCKED,
            Json(json!({
                "error": "locked_in_show_mode",
                "message": "Loopback calibration is permitted in CONFIG MODE only."
            })),
        )
            .into_response();
    }

    let rack = state.rack_io.clone();
    let apply_unity = body.apply_unity;
    let res = tokio::task::spawn_blocking(move || rack.calibrate_slot_sync(id, apply_unity)).await;
    match res {
        Ok(Ok(msg)) => (StatusCode::OK, Json(json!({ "ok": true, "message": msg }))).into_response(),
        Ok(Err(err)) => (
            StatusCode::INTERNAL_SERVER_ERROR,
            Json(json!({ "error": "rack_io_calibrate_failed", "detail": err })),
        )
            .into_response(),
        Err(_) => (
            StatusCode::INTERNAL_SERVER_ERROR,
            Json(json!({ "error": "rack_io_task_panicked" })),
        )
            .into_response(),
    }
}

async fn http_nmos_status(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> axum::response::Response {
    if auth_http(&state, &headers, addr.ip()).is_err() {
        return (StatusCode::UNAUTHORIZED, Json(json!({ "error": "unauthorized" }))).into_response();
    }
    (StatusCode::OK, Json(state.nmos.status_json().await)).into_response()
}

async fn http_nmos_root(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, json!(["node/", "connection/"]))
}

async fn http_nmos_node_versions(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, json!([format!("{IS04_VERSION}/")]))
}

async fn http_nmos_node_root(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(
        StatusCode::OK,
        json!(["self/", "devices/", "sources/", "flows/", "senders/", "receivers/"]),
    )
}

async fn http_nmos_self(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, state.nmos.node_self_json().await)
}

async fn http_nmos_devices(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, state.nmos.devices_json().await)
}

async fn http_nmos_device_by_id(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    match state.nmos.device_by_id(&id).await {
        Some(v) => nmos_cors_json(StatusCode::OK, v),
        None => nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Device not found", "debug": id})),
    }
}

async fn http_nmos_sources(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, state.nmos.sources_json().await)
}

async fn http_nmos_source_by_id(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    match state.nmos.source_by_id(&id).await {
        Some(v) => nmos_cors_json(StatusCode::OK, v),
        None => nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Source not found", "debug": id})),
    }
}

async fn http_nmos_flows(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, state.nmos.flows_json().await)
}

async fn http_nmos_flow_by_id(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    match state.nmos.flow_by_id(&id).await {
        Some(v) => nmos_cors_json(StatusCode::OK, v),
        None => nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Flow not found", "debug": id})),
    }
}

async fn http_nmos_senders(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, state.nmos.senders_json().await)
}

async fn http_nmos_sender_by_id(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    match state.nmos.sender_by_id(&id).await {
        Some(v) => nmos_cors_json(StatusCode::OK, v),
        None => nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Sender not found", "debug": id})),
    }
}

async fn http_nmos_receivers(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, state.nmos.receivers_json().await)
}

async fn http_nmos_receiver_by_id(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    match state.nmos.receiver_by_id(&id).await {
        Some(v) => nmos_cors_json(StatusCode::OK, v),
        None => nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Receiver not found", "debug": id})),
    }
}

async fn http_nmos_conn_versions(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, json!([format!("{IS05_VERSION}/")]))
}

async fn http_nmos_conn_root(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, json!(["single/"]))
}

async fn http_nmos_conn_single(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, json!(["senders/", "receivers/"]))
}

async fn http_nmos_is05_senders(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, state.nmos.is05_sender_ids().await)
}

async fn http_nmos_is05_receivers(State(state): State<AppState>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    nmos_cors_json(StatusCode::OK, state.nmos.is05_receiver_ids().await)
}

async fn http_nmos_is05_sender_root(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    if !state.nmos.sender_exists(&id).await {
        return nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Sender not found", "debug": id}));
    }
    nmos_cors_json(StatusCode::OK, json!(["constraints/", "staged/", "active/", "transportfile/", "transporttype/"]))
}

async fn http_nmos_is05_receiver_root(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    if !state.nmos.receiver_exists(&id).await {
        return nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Receiver not found", "debug": id}));
    }
    nmos_cors_json(StatusCode::OK, json!(["constraints/", "staged/", "active/", "transporttype/"]))
}

async fn http_nmos_is05_sender_tt(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    if !state.nmos.sender_exists(&id).await {
        return nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Sender not found", "debug": id}));
    }
    nmos_cors_json(StatusCode::OK, json!(TRANSPORT_RTP_MCAST))
}

async fn http_nmos_is05_receiver_tt(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    if !state.nmos.receiver_exists(&id).await {
        return nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Receiver not found", "debug": id}));
    }
    nmos_cors_json(StatusCode::OK, json!(TRANSPORT_RTP_MCAST))
}

async fn http_nmos_is05_sender_constraints(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    if !state.nmos.sender_exists(&id).await {
        return nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Sender not found", "debug": id}));
    }
    nmos_cors_json(StatusCode::OK, json!([{ "destination_port": { "minimum": 1024, "maximum": 65535 } }]))
}

async fn http_nmos_is05_receiver_constraints(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    if !state.nmos.receiver_exists(&id).await {
        return nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Receiver not found", "debug": id}));
    }
    nmos_cors_json(StatusCode::OK, json!([{ "destination_port": { "minimum": 1024, "maximum": 65535 } }]))
}

async fn http_nmos_is05_sender_staged_get(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    match state.nmos.sender_staged_json(&id).await {
        Some(v) => nmos_cors_json(StatusCode::OK, v),
        None => nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Sender not found", "debug": id})),
    }
}

async fn http_nmos_is05_receiver_staged_get(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    match state.nmos.receiver_staged_json(&id).await {
        Some(v) => nmos_cors_json(StatusCode::OK, v),
        None => nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Receiver not found", "debug": id})),
    }
}

async fn http_nmos_is05_sender_active(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    match state.nmos.sender_active_json(&id).await {
        Some(v) => nmos_cors_json(StatusCode::OK, v),
        None => nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Sender not found", "debug": id})),
    }
}

async fn http_nmos_is05_receiver_active(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    match state.nmos.receiver_active_json(&id).await {
        Some(v) => nmos_cors_json(StatusCode::OK, v),
        None => nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Receiver not found", "debug": id})),
    }
}

async fn http_nmos_is05_sender_sdp(State(state): State<AppState>, AxumPath(id): AxumPath<String>) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    match state.nmos.sender_transportfile(&id).await {
        Some(sdp) => (
            StatusCode::OK,
            [
                (header::CONTENT_TYPE, "application/sdp"),
                (header::ACCESS_CONTROL_ALLOW_ORIGIN, "*"),
            ],
            sdp,
        )
            .into_response(),
        None => nmos_cors_json(StatusCode::NOT_FOUND, json!({"code": 404, "error": "Sender not found", "debug": id})),
    }
}

async fn http_nmos_is05_sender_staged_patch(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(id): AxumPath<String>,
    Json(req): Json<PatchStagedRequest>,
) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    let is_loopback = AuthManager::is_loopback(addr.ip());
    let is_master_auth = auth_http(&state, &headers, addr.ip())
        .map(|s| s.role == Role::Master)
        .unwrap_or(false);
    let cfg_ok = is_config_mode_allowed(&state).await;
    match state.nmos.patch_sender_staged(&id, req, is_loopback, is_master_auth, cfg_ok).await {
        Ok(v) => nmos_cors_json(StatusCode::OK, v),
        Err(e) => nmos_err_resp(e),
    }
}

async fn http_nmos_is05_receiver_staged_patch(
    State(state): State<AppState>,
    ConnectInfo(addr): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    AxumPath(id): AxumPath<String>,
    Json(req): Json<PatchStagedRequest>,
) -> axum::response::Response {
    if !state.nmos.is_enabled() { return nmos_disabled_resp(); }
    let is_loopback = AuthManager::is_loopback(addr.ip());
    let is_master_auth = auth_http(&state, &headers, addr.ip())
        .map(|s| s.role == Role::Master)
        .unwrap_or(false);
    let cfg_ok = is_config_mode_allowed(&state).await;
    match state.nmos.patch_receiver_staged(&id, req, is_loopback, is_master_auth, cfg_ok).await {
        Ok(v) => nmos_cors_json(StatusCode::OK, v),
        Err(e) => nmos_err_resp(e),
    }
}

#[allow(dead_code)]
const _NMOS_CTRL_MARKER: &str = CONTROL_SR_V1_1;

#[cfg(test)]
mod tests {
    use super::*;
    use crate::auth::Role;

    #[test]
    fn meter_frame_respects_viewport_and_rbac() {
        let mut p = ShmMeterPayload::default();
        p.ch_peak[0] = 0.5;
        p.ch_peak[1] = 0.25;
        p.ch_peak[2] = 1.0;
        p.aux_peak[0] = 0.5;
        p.aux_peak[5] = 0.5;
        p.master_l_peak = 0.8;
        p.master_r_peak = 0.8;

        let snap = MeterFrameSnapshot {
            seq: 42,
            global_clip: true,
            clip_ch_hint: Some(2),
            payload: p,
        };
        let mus = Session {
            username: "m1".to_string(),
            label: "M1".to_string(),
            role: Role::Musician,
            active_desk: ActiveDesk::Master,
            aux_sends: vec![1],
            visible_channels: vec![1, 2],
            token: "t".to_string(),
        };
        let vp = Viewport {
            channels: vec![0, 1, 2],
            buses: vec![0, 5],
            include_master: true,
            hz: 60,
        };
        let frame = encode_meter_frame(&snap, &vp, &mus, 0xFFFF);
        assert_eq!(&frame[0..4], b"OMTR");
        assert_eq!(frame[4], 1);
        assert_eq!(frame[5], 1); // global clip flag
        let count = u16::from_le_bytes([frame[6], frame[7]]);
        // Only ch0, ch1, aux0 (ch2, aux5, master filtered out by RBAC)
        assert_eq!(count, 3);
        assert_eq!(frame.len(), 16 + 3 * 8);
    }

    #[tokio::test]
    async fn e2e_20_ws_clients_viewport_and_rbac() {
        use tokio::net::TcpListener;
        use tokio_tungstenite::connect_async;
        use tokio_tungstenite::tungstenite::Message as WsMsg;

        let auth = AuthManager::from_json_str(
            r#"{
                "users": {
                    "admin": { "label": "Master", "passcode": "0000", "role": "master", "enabled": true, "token": "t_master" },
                    "m1": { "label": "M1", "passcode": "3000", "role": "musician", "enabled": true, "aux_sends": [1], "visible_channels": [1, 2], "token": "t_mus" }
                }
            }"#,
        )
        .unwrap();
        let tmp = std::env::temp_dir().join(format!("olms_e2e_scenes_{}", std::process::id()));
        let scenes = SceneStore::new(&tmp);
        let ipc = EngineIpcClient::new(format!("/tmp/olms_no_sock_{}.sock", std::process::id()));
        let mut mp = ShmMeterPayload::default();
        mp.ch_peak[0] = 0.5;
        mp.ch_peak[1] = 0.7;
        mp.ch_peak[2] = 1.05;
        mp.aux_peak[0] = 0.4;
        let (_mtx, mrx) = watch::channel(Some(MeterFrameSnapshot {
            seq: 1,
            global_clip: true,
            clip_ch_hint: Some(2),
            payload: mp,
        }));
        let (etx, _) = broadcast::channel(64);
        let ws_clients = Arc::new(AtomicUsize::new(0));
        let state = AppState {
            ipc,
            auth,
            scenes,
            nodes: NodesRegistry::from_json_str("{}").unwrap(),
            slave_mirror: SlaveMirror::bind_default().await,
            tempo: TempoManager::new(false),
            nmos: NmosState::disabled(),
            clock: ClockState {
                status_path: std::env::temp_dir().join("olms_unused_clock.json"),
                clock_select_bin: std::env::temp_dir().join("olms_unused_clock.py"),
                runner: crate::clock::ClockRunner::CustomBin(std::path::PathBuf::from("/bin/false")),
            },
            rack_io: RackIoState {
                status_path: std::path::PathBuf::from("/tmp/olms-no-rack-io.json"),
                runner: crate::rack_io::RackIoRunner::CustomBin(std::path::PathBuf::from("/bin/false")),
            },
            diagnostics: DiagnosticsState::from_env(),
            plugin_gui: PluginGuiState::disabled(),
            local_mode: false,
            default_meter_hz: 60,
            meter_rx: mrx,
            events_tx: etx,
            ws_clients: ws_clients.clone(),
            start_time: Instant::now(),
            next_client_id: Arc::new(AtomicU64::new(1)),
            active_sessions: Arc::new(RwLock::new(HashMap::new())),
        };
        let app = build_router(state);
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let srv = tokio::spawn(async move {
            let _ = axum::serve(listener, app.into_make_service_with_connect_info::<SocketAddr>()).await;
        });

        let mut tasks = Vec::new();
        for i in 0..20usize {
            let url = format!("ws://127.0.0.1:{port}/ws");
            let is_master = i < 2;
            tasks.push(tokio::spawn(async move {
                let (ws, _) = connect_async(&url).await.unwrap();
                let (mut tx, mut rx) = ws.split();
                let tok = if is_master { "t_master" } else { "t_mus" };
                tx.send(WsMsg::Text(json!({"type": "auth", "token": tok}).to_string().into())).await.unwrap();
                let chs: Vec<u8> = if is_master { vec![0, 1, 2, 3, 4, 5] } else { vec![0, 1, 2, 3] };
                tx.send(WsMsg::Text(json!({
                    "type": "subscribe_viewport",
                    "channels": chs,
                    "buses": [0, 1],
                    "include_master": true,
                    "hz": 60
                }).to_string().into())).await.unwrap();

                let mut got_auth = false;
                let mut got_bin = false;
                let deadline = tokio::time::Instant::now() + Duration::from_secs(2);
                while tokio::time::Instant::now() < deadline && !(got_auth && got_bin) {
                    if let Ok(Some(Ok(msg))) = tokio::time::timeout(Duration::from_millis(500), rx.next()).await {
                        match msg {
                            WsMsg::Text(t) if t.contains("\"auth_ok\"") => got_auth = true,
                            WsMsg::Binary(b) if b.len() >= 16 && &b[0..4] == b"OMTR" => {
                                let count = u16::from_le_bytes([b[6], b[7]]);
                                let want = if is_master { 10 } else { 3 };
                                if count == want {
                                    got_bin = true;
                                }
                            }
                            _ => {}
                        }
                    }
                }
                assert!(got_auth && got_bin, "client {i} auth={got_auth} bin={got_bin}");
            }));
        }
        for t in tasks {
            t.await.unwrap();
        }
        srv.abort();
        let _ = std::fs::remove_dir_all(&tmp);
    }

    #[tokio::test]
    async fn diagnostics_endpoints_enforce_rbac_and_show_mode_lock() {
        let base = std::env::temp_dir().join(format!("olms_diag_http_{}", std::process::id()));
        let _ = std::fs::create_dir_all(&base);
        let status_file = base.join("status.json");
        let crash_file = base.join("crash-state.json");
        std::fs::write(&status_file, r#"{"op_state":"show"}"#).unwrap();
        std::fs::write(&crash_file, r#"{"unclean_exit":true,"acknowledged":false,"crash_count":1}"#).unwrap();

        let auth = AuthManager::from_json_str(
            r#"{
              "users": {
                "admin": {"password": "p", "role": "master", "token": "t_master"},
                "m1": {"password": "p", "role": "musician", "aux_sends": [1], "token": "t_mus"}
              }
            }"#,
        )
        .unwrap();
        let diag = DiagnosticsState {
            client_errors: Arc::new(RwLock::new(std::collections::VecDeque::new())),
            crash_state_path: crash_file.clone(),
            status_json_path: status_file.clone(),
            bug_report_bin: std::path::PathBuf::from("/bin/false"),
            crash_recorder_bin: base.join("no-recorder.sh"),
        };
        let (_mtx, mrx) = watch::channel(None);
        let (etx, _) = broadcast::channel(16);
        let state = AppState {
            ipc: EngineIpcClient::new(format!("/tmp/olms_no_sock_diag_{}.sock", std::process::id())),
            auth,
            scenes: SceneStore::new(&base.join("scenes")),
            nodes: NodesRegistry::from_json_str("{}").unwrap(),
            slave_mirror: SlaveMirror::bind_default().await,
            diagnostics: diag,
            tempo: TempoManager::new(false),
            nmos: NmosState::disabled(),
            clock: ClockState {
                status_path: std::env::temp_dir().join("olms_unused_clock.json"),
                clock_select_bin: std::env::temp_dir().join("olms_unused_clock.py"),
                runner: crate::clock::ClockRunner::CustomBin(std::path::PathBuf::from("/bin/false")),
            },
            rack_io: RackIoState {
                status_path: std::path::PathBuf::from("/tmp/olms-no-rack-io.json"),
                runner: crate::rack_io::RackIoRunner::CustomBin(std::path::PathBuf::from("/bin/false")),
            },
            plugin_gui: PluginGuiState::disabled(),
            local_mode: false,
            default_meter_hz: 30,
            meter_rx: mrx,
            events_tx: etx,
            ws_clients: Arc::new(AtomicUsize::new(0)),
            start_time: Instant::now(),
            next_client_id: Arc::new(AtomicU64::new(1)),
            active_sessions: Arc::new(RwLock::new(HashMap::new())),
        };
        let app = build_router(state);
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let srv = tokio::spawn(async move {
            let _ = axum::serve(listener, app.into_make_service_with_connect_info::<SocketAddr>()).await;
        });

        async fn http_req(port: u16, method: &str, path: &str, auth: &str, body: &str) -> (u16, String) {
            use tokio::io::{AsyncReadExt, AsyncWriteExt};
            let mut s = tokio::net::TcpStream::connect(("127.0.0.1", port)).await.unwrap();
            let req = format!(
                "{method} {path} HTTP/1.1
Host: 127.0.0.1
Authorization: Bearer {auth}
Content-Type: application/json
Content-Length: {}
Connection: close

{body}",
                body.len()
            );
            s.write_all(req.as_bytes()).await.unwrap();
            let mut resp = String::new();
            s.read_to_string(&mut resp).await.unwrap();
            let status: u16 = resp
                .lines()
                .next()
                .unwrap_or("")
                .split_whitespace()
                .nth(1)
                .unwrap_or("0")
                .parse()
                .unwrap_or(0);
            (status, resp)
        }

        // Musician denied on crash-state and bug-report
        let (st_m, _) = http_req(port, "GET", "/api/v1/diagnostics/crash-state", "t_mus", "").await;
        assert_eq!(st_m, 403);
        let (st_mb, _) = http_req(port, "POST", "/api/v1/diagnostics/bug-report", "t_mus", "{}").await;
        assert_eq!(st_mb, 403);

        // Master blocked in SHOW MODE on bug-report & crash ack
        let (st_show, body_show) = http_req(port, "POST", "/api/v1/diagnostics/bug-report", "t_master", "{}").await;
        assert_eq!(st_show, 403);
        assert!(body_show.contains("locked_in_show_mode"));
        let (st_ack_show, _) = http_req(port, "POST", "/api/v1/diagnostics/crash-state/ack", "t_master", "{}").await;
        assert_eq!(st_ack_show, 403);

        // Master allowed to push client error and read crash-state
        let (st_ce, _) = http_req(
            port,
            "POST",
            "/api/v1/diagnostics/client-error",
            "t_mus",
            r#"{"message":"ws dropped","kind":"ws_disconnect"}"#,
        )
        .await;
        assert_eq!(st_ce, 200);
        let (st_cs, body_cs) = http_req(port, "GET", "/api/v1/diagnostics/crash-state", "t_master", "").await;
        assert_eq!(st_cs, 200);
        assert!(body_cs.contains("unclean_exit"));

        // Switch to CONFIG MODE: ack succeeds
        std::fs::write(&status_file, r#"{"op_state":"config"}"#).unwrap();
        let (st_ack_cfg, body_ack) = http_req(port, "POST", "/api/v1/diagnostics/crash-state/ack", "t_master", "{}").await;
        assert_eq!(st_ack_cfg, 200);
        assert!(body_ack.contains(r#""acknowledged":true"#));

        srv.abort();
        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn tempo_and_fx_sync_endpoints_enforce_rbac() {
        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        let base = std::path::PathBuf::from(format!("/tmp/olms_hub_tempo_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&base).unwrap();
        let auth = AuthManager::from_json_str(
            r#"{
                "users": {
                    "admin": { "passcode": "0000", "role": "master", "enabled": true, "token": "t_master" },
                    "mus": { "passcode": "3000", "role": "musician", "enabled": true, "aux_sends": [1], "token": "t_mus" }
                },
                "roles": {}
            }"#,
        ).unwrap();
        let (_mtx, mrx) = watch::channel(None);
        let (etx, _) = broadcast::channel(16);
        let state = AppState {
            ipc: EngineIpcClient::new(format!("/tmp/olms_no_sock_tempo_{}.sock", std::process::id())),
            auth,
            scenes: SceneStore::new(&base.join("scenes")),
            nodes: NodesRegistry::from_json_str("{}").unwrap(),
            slave_mirror: SlaveMirror::bind_default().await,
            diagnostics: DiagnosticsState {
                client_errors: Arc::new(RwLock::new(std::collections::VecDeque::new())),
                crash_state_path: base.join("crash-state.json"),
                status_json_path: base.join("status.json"),
                bug_report_bin: std::path::PathBuf::from("/bin/false"),
                crash_recorder_bin: base.join("no-recorder.sh"),
            },
            tempo: TempoManager::new(false),
            nmos: NmosState::disabled(),
            clock: ClockState {
                status_path: std::env::temp_dir().join("olms_unused_clock.json"),
                clock_select_bin: std::env::temp_dir().join("olms_unused_clock.py"),
                runner: crate::clock::ClockRunner::CustomBin(std::path::PathBuf::from("/bin/false")),
            },
            rack_io: RackIoState {
                status_path: std::path::PathBuf::from("/tmp/olms-no-rack-io.json"),
                runner: crate::rack_io::RackIoRunner::CustomBin(std::path::PathBuf::from("/bin/false")),
            },
            plugin_gui: PluginGuiState::disabled(),
            local_mode: false,
            default_meter_hz: 30,
            meter_rx: mrx,
            events_tx: etx,
            ws_clients: Arc::new(AtomicUsize::new(0)),
            start_time: Instant::now(),
            next_client_id: Arc::new(AtomicU64::new(1)),
            active_sessions: Arc::new(RwLock::new(HashMap::new())),
        };
        let app = build_router(state);
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        tokio::spawn(async move {
            let _ = axum::serve(listener, app.into_make_service_with_connect_info::<SocketAddr>()).await;
        });

        async fn req(port: u16, method: &str, path: &str, tok: &str, body: &str) -> (u16, String) {
            let mut s = tokio::net::TcpStream::connect(("127.0.0.1", port)).await.unwrap();
            let raw = format!(
                "{method} {path} HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer {tok}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            );
            s.write_all(raw.as_bytes()).await.unwrap();
            let mut resp = String::new();
            s.read_to_string(&mut resp).await.unwrap();
            let code = resp.lines().next().unwrap().split_whitespace().nth(1).unwrap().parse().unwrap();
            let body_out = resp.split("\r\n\r\n").nth(1).unwrap_or("").to_string();
            (code, body_out)
        }

        let (c1, b1) = req(port, "GET", "/api/v1/tempo", "t_mus", "").await;
        assert_eq!(c1, 200);
        assert!(b1.contains("120.0"));

        let (c2, _) = req(port, "POST", "/api/v1/tempo/bpm", "t_mus", r#"{"bpm":140.0}"#).await;
        assert_eq!(c2, 403);

        let (c3, b3) = req(port, "POST", "/api/v1/tempo/bpm", "t_master", r#"{"bpm":142.5}"#).await;
        assert_eq!(c3, 200);
        assert!(b3.contains("142.5"));

        let (c4, b4) = req(port, "POST", "/api/v1/tempo/source", "t_master", r#"{"source":"midi_clock"}"#).await;
        assert_eq!(c4, 200);
        assert!(b4.contains("midi_clock"));

        let (c5, b5) = req(port, "POST", "/api/v1/fx/4/tempo-sync", "t_master", r#"{"enabled":true,"subdivision":1,"feedback":0.45}"#).await;
        assert_eq!(c5, 200);
        assert!(b5.contains(r#""enabled":true"#));

        let (c6, _) = req(port, "POST", "/api/v1/fx/4/tempo-sync", "t_mus", r#"{"enabled":false,"subdivision":0}"#).await;
        assert_eq!(c6, 403);

        let (c7, _) = req(port, "POST", "/api/v1/tempo/tap", "t_master", "{}").await;
        assert_eq!(c7, 200);

        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn single_field_auth_dual_gate_and_switch_desk_e2e() {
        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        use tokio::net::{TcpListener, TcpStream};
        use tokio_tungstenite::connect_async;
        use tokio_tungstenite::tungstenite::Message as WsMsg;

        let base = std::env::temp_dir().join(format!("olms_auth_e2e_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&base).unwrap();

        let auth = AuthManager::from_json_str(
            r#"{
                "users": {
                    "admin": { "label": "Master", "passcode": "0000", "role": "master", "enabled": true, "token": "t_master" },
                    "foh": { "label": "FOH", "passcode": "1000", "role": "foh", "enabled": true, "token": "t_foh" },
                    "monitor": { "label": "Monitor", "passcode": "2000", "role": "monitor", "enabled": true, "token": "t_mon" }
                },
                "roles": {}
            }"#,
        )
        .unwrap();
        let ipc = EngineIpcClient::new(format!("/tmp/olms_no_sock_auth_e2e_{}.sock", std::process::id()));
        let (_mtx, mrx) = watch::channel(None);
        let (etx, _) = broadcast::channel(16);
        let state = AppState {
            ipc: ipc.clone(),
            auth,
            scenes: SceneStore::new(&base.join("scenes")),
            nodes: NodesRegistry::from_json_str("{}").unwrap(),
            slave_mirror: SlaveMirror::bind_default().await,
            diagnostics: DiagnosticsState {
                client_errors: Arc::new(RwLock::new(std::collections::VecDeque::new())),
                crash_state_path: base.join("crash-state.json"),
                status_json_path: base.join("status.json"),
                bug_report_bin: std::path::PathBuf::from("/bin/false"),
                crash_recorder_bin: base.join("no-recorder.sh"),
            },
            tempo: TempoManager::new(false),
            nmos: NmosState::disabled(),
            clock: ClockState {
                status_path: std::env::temp_dir().join("olms_unused_clock.json"),
                clock_select_bin: std::env::temp_dir().join("olms_unused_clock.py"),
                runner: crate::clock::ClockRunner::CustomBin(std::path::PathBuf::from("/bin/false")),
            },
            rack_io: RackIoState {
                status_path: std::path::PathBuf::from("/tmp/olms-no-rack-io.json"),
                runner: crate::rack_io::RackIoRunner::CustomBin(std::path::PathBuf::from("/bin/false")),
            },
            plugin_gui: PluginGuiState::disabled(),
            local_mode: false,
            default_meter_hz: 30,
            meter_rx: mrx,
            events_tx: etx,
            ws_clients: Arc::new(AtomicUsize::new(0)),
            start_time: Instant::now(),
            next_client_id: Arc::new(AtomicU64::new(1)),
            active_sessions: Arc::new(RwLock::new(HashMap::new())),
        };
        let app = build_router(state);
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let srv = tokio::spawn(async move {
            let _ = axum::serve(listener, app.into_make_service_with_connect_info::<SocketAddr>()).await;
        });

        async fn post_login(port: u16, body: &str) -> (u16, String) {
            let mut s = TcpStream::connect(("127.0.0.1", port)).await.unwrap();
            let raw = format!(
                "POST /api/v1/auth/login HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                body.len(),
                body
            );
            s.write_all(raw.as_bytes()).await.unwrap();
            let mut resp = String::new();
            s.read_to_string(&mut resp).await.unwrap();
            let code = resp.lines().next().unwrap().split_whitespace().nth(1).unwrap().parse().unwrap();
            let out = resp.split("\r\n\r\n").nth(1).unwrap_or("").to_string();
            (code, out)
        }

        // Single Engineer mode: master=200 (with default warning), foh/monitor=403 dormant
        let (cm, bm) = post_login(port, r#"{"passcode":"0000"}"#).await;
        assert_eq!(cm, 200);
        assert!(bm.contains(r#""default_master_passcode":true"#));
        assert!(bm.contains(r#""role":"master""#));

        let (cf1, bf1) = post_login(port, r#"{"passcode":"1000"}"#).await;
        assert_eq!(cf1, 403);
        assert!(bf1.contains("role_dormant_in_single_mode"));
        let (cmo1, bmo1) = post_login(port, r#"{"passcode":"2000"}"#).await;
        assert_eq!(cmo1, 403);
        assert!(bmo1.contains("role_dormant_in_single_mode"));

        // Enable Dual Engineer in snapshot -> foh & monitor allowed
        ipc.snapshot.write().await.global.console_mode = 1;
        let (cf2, bf2) = post_login(port, r#"{"passcode":"1000"}"#).await;
        assert_eq!(cf2, 200);
        assert!(bf2.contains(r#""role":"foh""#));
        let (cmo2, bmo2) = post_login(port, r#"{"passcode":"2000"}"#).await;
        assert_eq!(cmo2, 200);
        assert!(bmo2.contains(r#""role":"monitor""#));

        // WS SwitchDesk: master allowed, foh & monitor denied
        let url = format!("ws://127.0.0.1:{port}/ws");
        let (ws_m, _) = connect_async(&url).await.unwrap();
        let (mut tx_m, mut rx_m) = ws_m.split();
        async fn recv_text_containing<S>(rx: &mut S, needle: &str) -> String
        where
            S: futures_util::Stream<Item = Result<WsMsg, tokio_tungstenite::tungstenite::Error>> + Unpin,
        {
            let deadline = tokio::time::Instant::now() + Duration::from_secs(2);
            while tokio::time::Instant::now() < deadline {
                if let Ok(Some(Ok(WsMsg::Text(t)))) = tokio::time::timeout(Duration::from_millis(500), rx.next()).await {
                    let s = t.to_string();
                    if s.contains(needle) {
                        return s;
                    }
                }
            }
            panic!("timed out waiting for WS text containing {needle}");
        }

        tx_m.send(WsMsg::Text(json!({"type":"auth","passcode":"0000"}).to_string().into())).await.unwrap();
        let _ = recv_text_containing(&mut rx_m, r#""type":"auth_ok""#).await;
        tx_m.send(WsMsg::Text(json!({"type":"switch_desk","desk":"monitor"}).to_string().into())).await.unwrap();
        let msg_m = recv_text_containing(&mut rx_m, r#""type":"desk_switched""#).await;
        assert!(msg_m.contains(r#""active_desk":"monitor""#), "{msg_m}");

        let (ws_f, _) = connect_async(&url).await.unwrap();
        let (mut tx_f, mut rx_f) = ws_f.split();
        tx_f.send(WsMsg::Text(json!({"type":"auth","passcode":"1000"}).to_string().into())).await.unwrap();
        let _ = recv_text_containing(&mut rx_f, r#""type":"auth_ok""#).await;
        tx_f.send(WsMsg::Text(json!({"type":"switch_desk","desk":"monitor"}).to_string().into())).await.unwrap();
        let msg_f = recv_text_containing(&mut rx_f, r#""type":"error""#).await;
        assert!(msg_f.contains(r#""error":"unauthorized""#), "{msg_f}");

        srv.abort();
        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn clock_rest_auth_show_lock_validation_and_mock_runner() {
        use std::os::unix::fs::PermissionsExt;
        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        use tokio::net::{TcpListener, TcpStream};

        let base = std::env::temp_dir().join(format!("olms_clock_http_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&base).unwrap();

        let status_json = base.join("status.json");
        std::fs::write(&status_json, r#"{"op_state":"show"}"#).unwrap();

        let clock_json = base.join("clock.json");
        std::fs::write(
            &clock_json,
            r#"{"configured_source":"auto","active_source":"local","active_device":"hw:0,0","lab_certified":true}"#,
        )
        .unwrap();

        let args_log = base.join("runner_args.txt");
        let runner_path = base.join("mock_olms.sh");
        let script = format!(
            "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"{}\"\nprintf '{{\"configured_source\":\"ptp-aes67\",\"active_source\":\"ptp-aes67\",\"active_device\":\"hw:RAVENNA\",\"lab_certified\":false,\"certification_warning\":\"NOT LAB-CERTIFIED\"}}' > \"{}\"\necho mock-ok\n",
            args_log.display(),
            clock_json.display()
        );
        std::fs::write(&runner_path, script).unwrap();
        let mut perms = std::fs::metadata(&runner_path).unwrap().permissions();
        perms.set_mode(0o755);
        std::fs::set_permissions(&runner_path, perms).unwrap();

        let auth = AuthManager::from_json_str(
            r#"{
                "users": {
                    "admin": { "label": "Master", "passcode": "0000", "role": "master", "enabled": true, "token": "t_master" },
                    "mus1": { "label": "Mus1", "passcode": "1111", "role": "musician", "enabled": true, "token": "t_mus", "aux_sends": [1] }
                },
                "roles": {}
            }"#,
        )
        .unwrap();
        let ipc = EngineIpcClient::new(format!("/tmp/olms_no_sock_clk_{}.sock", std::process::id()));
        let (_mtx, mrx) = watch::channel(None);
        let (etx, _) = broadcast::channel(16);
        let state = AppState {
            ipc,
            auth,
            scenes: SceneStore::new(&base.join("scenes")),
            nodes: NodesRegistry::from_json_str("{}").unwrap(),
            slave_mirror: SlaveMirror::bind_default().await,
            diagnostics: DiagnosticsState {
                client_errors: Arc::new(RwLock::new(std::collections::VecDeque::new())),
                crash_state_path: base.join("crash-state.json"),
                status_json_path: status_json.clone(),
                bug_report_bin: std::path::PathBuf::from("/bin/false"),
                crash_recorder_bin: base.join("no-recorder.sh"),
            },
            tempo: TempoManager::new(false),
            nmos: NmosState::disabled(),
            clock: ClockState {
                status_path: clock_json.clone(),
                clock_select_bin: base.join("missing-clock-select.py"),
                runner: crate::clock::ClockRunner::CustomBin(runner_path),
            },
            rack_io: RackIoState {
                status_path: std::path::PathBuf::from("/tmp/olms-no-rack-io.json"),
                runner: crate::rack_io::RackIoRunner::CustomBin(std::path::PathBuf::from("/bin/false")),
            },
            plugin_gui: PluginGuiState::disabled(),
            local_mode: false,
            default_meter_hz: 30,
            meter_rx: mrx,
            events_tx: etx,
            ws_clients: Arc::new(AtomicUsize::new(0)),
            start_time: Instant::now(),
            next_client_id: Arc::new(AtomicU64::new(1)),
            active_sessions: Arc::new(RwLock::new(HashMap::new())),
        };
        let app = build_router(state);
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let srv = tokio::spawn(async move {
            let _ = axum::serve(listener, app.into_make_service_with_connect_info::<SocketAddr>()).await;
        });

        async fn http_req(port: u16, method: &str, path: &str, token: &str, body: &str) -> (u16, String) {
            let mut s = TcpStream::connect(("127.0.0.1", port)).await.unwrap();
            let auth_hdr = if token.is_empty() {
                String::new()
            } else {
                format!("Authorization: Bearer {token}\r\n")
            };
            let raw = format!(
                "{method} {path} HTTP/1.1\r\nHost: localhost\r\n{auth_hdr}Content-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            );
            s.write_all(raw.as_bytes()).await.unwrap();
            let mut resp = String::new();
            s.read_to_string(&mut resp).await.unwrap();
            let code = resp.lines().next().unwrap().split_whitespace().nth(1).unwrap().parse().unwrap();
            let out = resp.split("\r\n\r\n").nth(1).unwrap_or("").to_string();
            (code, out)
        }

        // GET /api/v1/clock/status: 401 unauth, 200 auth
        let (c_u, _) = http_req(port, "GET", "/api/v1/clock/status", "", "").await;
        assert_eq!(c_u, 401);
        let (c_ok, b_ok) = http_req(port, "GET", "/api/v1/clock/status", "t_mus", "").await;
        assert_eq!(c_ok, 200);
        assert!(b_ok.contains(r#""active_device":"hw:0,0""#), "{b_ok}");

        // POST /api/v1/clock/source: 401 unauth, 403 non-master, 423 in SHOW MODE
        let (c_p_u, _) = http_req(port, "POST", "/api/v1/clock/source", "", r#"{"source":"local"}"#).await;
        assert_eq!(c_p_u, 401);
        let (c_p_m, _) = http_req(port, "POST", "/api/v1/clock/source", "t_mus", r#"{"source":"local"}"#).await;
        assert_eq!(c_p_m, 403);
        let (c_show, b_show) = http_req(port, "POST", "/api/v1/clock/source", "t_master", r#"{"source":"local"}"#).await;
        assert_eq!(c_show, 423);
        assert!(b_show.contains("locked_in_show_mode"), "{b_show}");

        // Switch to CONFIG MODE
        std::fs::write(&status_json, r#"{"op_state":"config"}"#).unwrap();

        // 400 validation errors
        let (c_bad_src, _) = http_req(port, "POST", "/api/v1/clock/source", "t_master", r#"{"source":"dante"}"#).await;
        assert_eq!(c_bad_src, 400);
        let (c_inj, _) = http_req(port, "POST", "/api/v1/clock/source", "t_master", r#"{"source":"hw-bridge","device":"hw:1;rm -rf"}"#).await;
        assert_eq!(c_inj, 400);
        let (c_nodev, _) = http_req(port, "POST", "/api/v1/clock/source", "t_master", r#"{"source":"word-clock"}"#).await;
        assert_eq!(c_nodev, 400);

        // 200 valid update in CONFIG MODE with mock runner
        let (c_set, b_set) = http_req(
            port,
            "POST",
            "/api/v1/clock/source",
            "t_master",
            r#"{"source":"ptp-aes67","device":"hw:RAVENNA","fallback":"local","apply":true}"#,
        )
        .await;
        assert_eq!(c_set, 200, "{b_set}");
        assert!(b_set.contains(r#""applied":true"#), "{b_set}");
        assert!(b_set.contains("NOT LAB-CERTIFIED"), "{b_set}");
        let argv = std::fs::read_to_string(&args_log).unwrap();
        assert_eq!(argv.lines().collect::<Vec<_>>(), vec!["set-clock", "ptp-aes67", "--device", "hw:RAVENNA", "--fallback", "local", "--apply"]);

        srv.abort();
        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn rack_io_http_endpoints_enforce_rbac_and_show_mode_locks() {
        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        use tokio::net::{TcpListener, TcpStream};
        let base = std::env::temp_dir().join(format!("olms_rackio_http_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&base).unwrap();

        let status_json = base.join("status.json");
        std::fs::write(&status_json, r#"{"op_state":"show"}"#).unwrap();
        let rack_json = base.join("rack-io.json");
        std::fs::write(&rack_json, r#"{"active_mode":"hybrid_local_primary","gate":"GREEN"}"#).unwrap();

        let args_log = base.join("args.log");
        let runner_path = base.join("mock_runner.sh");
        std::fs::write(
            &runner_path,
            format!("#!/bin/sh\nprintf '%s\\n' \"$@\" > {}\necho ok\n", args_log.display()),
        )
        .unwrap();
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mut perms = std::fs::metadata(&runner_path).unwrap().permissions();
            perms.set_mode(0o755);
            std::fs::set_permissions(&runner_path, perms).unwrap();
        }

        let auth_file = base.join("auth.json");
        std::fs::write(
            &auth_file,
            r#"{"users":{"admin":{"label":"Master","passcode":"0000","role":"master","enabled":true,"token":"t_master"},"u1":{"label":"Drums","passcode":"1111","role":"musician","enabled":true,"aux_sends":[1],"token":"t_mus"}}}"#,
        )
        .unwrap();
        let auth = AuthManager::new(&auth_file);
        let ipc = EngineIpcClient::new(&base.join("no.sock"));
        let (_mtx, mrx) = watch::channel(None);
        let (etx, _) = tokio::sync::broadcast::channel(16);

        let state = AppState {
            ipc,
            auth,
            scenes: SceneStore::new(&base.join("scenes")),
            nodes: NodesRegistry::from_json_str("{}").unwrap(),
            slave_mirror: SlaveMirror::bind_default().await,
            diagnostics: DiagnosticsState {
                client_errors: Arc::new(RwLock::new(std::collections::VecDeque::new())),
                crash_state_path: base.join("crash-state.json"),
                status_json_path: status_json.clone(),
                bug_report_bin: std::path::PathBuf::from("/bin/false"),
                crash_recorder_bin: base.join("no-recorder.sh"),
            },
            tempo: TempoManager::new(false),
            nmos: NmosState::disabled(),
            clock: ClockState {
                status_path: base.join("no-clock.json"),
                clock_select_bin: base.join("no-clock-select.py"),
                runner: crate::clock::ClockRunner::CustomBin(std::path::PathBuf::from("/bin/false")),
            },
            rack_io: RackIoState {
                status_path: rack_json,
                runner: crate::rack_io::RackIoRunner::CustomBin(runner_path),
            },
            plugin_gui: PluginGuiState::disabled(),
            local_mode: false,
            default_meter_hz: 30,
            meter_rx: mrx,
            events_tx: etx,
            ws_clients: Arc::new(AtomicUsize::new(0)),
            start_time: Instant::now(),
            next_client_id: Arc::new(AtomicU64::new(1)),
            active_sessions: Arc::new(RwLock::new(HashMap::new())),
        };

        let app = build_router(state);
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let srv = tokio::spawn(async move {
            let _ = axum::serve(listener, app.into_make_service_with_connect_info::<SocketAddr>()).await;
        });

        async fn req(port: u16, method: &str, path: &str, token: &str, body: &str) -> (u16, String) {
            let mut s = TcpStream::connect(("127.0.0.1", port)).await.unwrap();
            let auth_hdr = if token.is_empty() { String::new() } else { format!("Authorization: Bearer {token}\r\n") };
            let raw = format!(
                "{method} {path} HTTP/1.1\r\nHost: localhost\r\n{auth_hdr}Content-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            );
            s.write_all(raw.as_bytes()).await.unwrap();
            let mut resp = String::new();
            s.read_to_string(&mut resp).await.unwrap();
            let code = resp.lines().next().unwrap().split_whitespace().nth(1).unwrap().parse().unwrap();
            let out = resp.split("\r\n\r\n").nth(1).unwrap_or("").to_string();
            (code, out)
        }

        // GET /status: 401 unauth, 200 auth
        assert_eq!(req(port, "GET", "/api/v1/rack-io/status", "", "").await.0, 401);
        let (c_ok, b_ok) = req(port, "GET", "/api/v1/rack-io/status", "t_mus", "").await;
        assert_eq!(c_ok, 200);
        assert!(b_ok.contains("hybrid_local_primary"), "{b_ok}");

        // SHOW MODE locks: /mode, /calibrate, structural /slot -> 423; non-master -> 403
        assert_eq!(req(port, "POST", "/api/v1/rack-io/mode", "t_mus", r#"{"mode":"local-only"}"#).await.0, 403);
        assert_eq!(req(port, "POST", "/api/v1/rack-io/mode", "t_master", r#"{"mode":"local-only"}"#).await.0, 423);
        assert_eq!(req(port, "POST", "/api/v1/rack-io/calibrate/1", "t_master", r#"{"apply_unity":true}"#).await.0, 423);
        assert_eq!(req(port, "POST", "/api/v1/rack-io/slot/1", "t_master", r#"{"transport":"local"}"#).await.0, 423);

        // Live-safe trim/polarity/bypass allowed even in SHOW MODE -> 200
        let (c_live, _) = req(port, "POST", "/api/v1/rack-io/slot/1", "t_master", r#"{"in_trim_db":3.5,"polarity_invert":true,"bypass":false}"#).await;
        assert_eq!(c_live, 200);

        // CONFIG MODE allows /mode & /calibrate
        std::fs::write(&status_json, r#"{"op_state":"config"}"#).unwrap();
        let (c_bad, _) = req(port, "POST", "/api/v1/rack-io/mode", "t_master", r#"{"mode":"local-only","role":"master"}"#).await;
        assert_eq!(c_bad, 400);
        let (c_m, _) = req(port, "POST", "/api/v1/rack-io/mode", "t_master", r#"{"mode":"hybrid-local","role":"dsp-node","device":"hw:1,0","sample_rate":96000,"integrate":true}"#).await;
        assert_eq!(c_m, 200);
        let (c_cal, _) = req(port, "POST", "/api/v1/rack-io/calibrate/1", "t_master", r#"{"apply_unity":true}"#).await;
        assert_eq!(c_cal, 200);

        srv.abort();
        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn test_plugin_gui_hub_routes_rbac_and_slave_proxy() {
        use std::path::PathBuf;
        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        use tokio::net::{TcpListener, TcpStream};
        let base = std::env::temp_dir().join(format!("olms_pg_hub_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&base).unwrap();

        // Spawn a tiny mock plugin-gui HTTP upstream.
        let up_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let up_addr = up_listener.local_addr().unwrap();
        let up_srv = tokio::spawn(async move {
            loop {
                let Ok((mut s, _)) = up_listener.accept().await else { break };
                tokio::spawn(async move {
                    let mut buf = [0u8; 4096];
                    let n = s.read(&mut buf).await.unwrap_or(0);
                    let req = String::from_utf8_lossy(&buf[..n]);
                    let first = req.lines().next().unwrap_or("");
                    let (status, ctype, body) = if first.starts_with("POST /sessions/open ") {
                        ("200 OK", "application/json", r#"{"ok":true,"session":{"session_id":"sess1234","state":"running","render_mode":"native_stream","title":"MockEQ","format":"lv2"}}"#)
                    } else if first.starts_with("POST /sessions/sess1234/input ") {
                        ("200 OK", "application/json", r#"{"ok":true}"#)
                    } else if first.starts_with("POST /sessions/sess1234/heartbeat ") {
                        ("200 OK", "application/json", r#"{"ok":true,"session":{"session_id":"sess1234","state":"running"}}"#)
                    } else if first.starts_with("GET /sessions/sess1234/http/index.html ") {
                        ("200 OK", "text/html", "<html><body>mock-gui</body></html>")
                    } else if first.starts_with("DELETE /sessions/sess1234 ") {
                        ("200 OK", "application/json", r#"{"ok":true,"closed":true}"#)
                    } else if first.starts_with("POST /bridge/register ") {
                        ("200 OK", "application/json", r#"{"ok":true,"bridge":{"bridge_id":"w1","uncertified_external_bridge":true}}"#)
                    } else if first.starts_with("GET /status ") {
                        ("200 OK", "application/json", r#"{"ok":true,"session_count":1}"#)
                    } else {
                        ("404 Not Found", "application/json", r#"{"error":"not_found"}"#)
                    };
                    let resp = format!("HTTP/1.1 {status}\r\nContent-Type: {ctype}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}", body.len());
                    let _ = s.write_all(resp.as_bytes()).await;
                });
            }
        });

        let auth_json = r#"{
            "users": {
                "admin": {"label":"Master","passcode":"0000","role":"master","enabled":true,"token":"t_master"},
                "foh1": {"label":"FOH","passcode":"1000","role":"foh","enabled":true,"token":"t_foh"},
                "mus1": {"label":"Mus1","passcode":"3000","role":"musician","enabled":true,"aux_sends":[1],"token":"t_mus"}
            }
        }"#;
        let nodes_json = format!(
            r#"{{"self_node_id":"master-1","nodes":[{{"node_id":"rack-slave","role":"plugin-rack","ip":"127.0.0.1","plugin_gui_port":{},"state":"online"}}]}}"#,
            up_addr.port()
        );
        let auth = AuthManager::from_json_str(auth_json).unwrap();
        let nodes = NodesRegistry::from_json_str(&nodes_json).unwrap();
        let wrapper = base.join("wrapper.html");
        std::fs::write(&wrapper, "<html>__OLMS_SESSION_ID__</html>").unwrap();

        let (mtx, mrx) = watch::channel(None);
        drop(mtx);
        let (etx, _) = broadcast::channel(8);
        let state = AppState {
            ipc: EngineIpcClient::new(base.join("no.sock")),
            auth,
            scenes: SceneStore::new(base.join("scenes")),
            nodes,
            slave_mirror: SlaveMirror::bind_default().await,
            diagnostics: DiagnosticsState {
                client_errors: Arc::new(RwLock::new(std::collections::VecDeque::new())),
                crash_state_path: base.join("crash.json"),
                status_json_path: base.join("status.json"),
                bug_report_bin: PathBuf::from("/bin/false"),
                crash_recorder_bin: base.join("no-rec.sh"),
            },
            tempo: TempoManager::new(false),
            nmos: NmosState::disabled(),
            clock: ClockState {
                status_path: base.join("no-clock.json"),
                clock_select_bin: base.join("no-clock.py"),
                runner: crate::clock::ClockRunner::CustomBin(PathBuf::from("/bin/false")),
            },
            rack_io: RackIoState {
                status_path: base.join("no-rack.json"),
                runner: crate::rack_io::RackIoRunner::CustomBin(PathBuf::from("/bin/false")),
            },
            plugin_gui: PluginGuiState::new(up_addr, base.join("pg.json"), wrapper),
            local_mode: false,
            default_meter_hz: 30,
            meter_rx: mrx,
            events_tx: etx,
            ws_clients: Arc::new(AtomicUsize::new(0)),
            start_time: Instant::now(),
            next_client_id: Arc::new(AtomicU64::new(1)),
            active_sessions: Arc::new(RwLock::new(HashMap::new())),
        };

        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let srv = tokio::spawn(async move {
            let _ = axum::serve(listener, build_router(state).into_make_service_with_connect_info::<SocketAddr>()).await;
        });

        async fn call(port: u16, method: &str, path: &str, token: &str, body: &str) -> (u16, String) {
            let mut s = TcpStream::connect(("127.0.0.1", port)).await.unwrap();
            let ah = if token.is_empty() { String::new() } else { format!("Authorization: Bearer {token}\r\n") };
            let raw = format!("{method} {path} HTTP/1.1\r\nHost: localhost\r\n{ah}Content-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}", body.len());
            s.write_all(raw.as_bytes()).await.unwrap();
            let mut resp = String::new();
            s.read_to_string(&mut resp).await.unwrap();
            let code = resp.lines().next().unwrap().split_whitespace().nth(1).unwrap().parse().unwrap();
            let out = resp.split("\r\n\r\n").nth(1).unwrap_or("").to_string();
            (code, out)
        }

        // Unauth -> 401; musician -> 403
        assert_eq!(call(port, "GET", "/api/v1/plugin-gui/status", "", "").await.0, 401);
        assert_eq!(call(port, "GET", "/api/v1/plugin-gui/status", "t_mus", "").await.0, 403);
        assert_eq!(call(port, "POST", "/api/v1/plugin-gui/open", "t_mus", r#"{"format":"lv2","path_or_uri":"urn:a"}"#).await.0, 403);

        // Master opens session proxied to remote Slave node_id -> remembers target!
        let (c_open, b_open) = call(port, "POST", "/api/v1/plugin-gui/open", "t_master", r#"{"node_id":"rack-slave","format":"lv2","path_or_uri":"urn:eq"}"#).await;
        assert_eq!(c_open, 200, "{b_open}");
        assert!(b_open.contains("\"host_node\":\"rack-slave\""), "{b_open}");
        assert!(b_open.contains("/plugin-gui/viewer/sess1234"), "{b_open}");

        // Heartbeat, HTTP proxy, viewer HTML (?token=), bridge IEM guard, close
        assert_eq!(call(port, "POST", "/api/v1/plugin-gui/sessions/sess1234/heartbeat", "t_master", "{}").await.0, 200);
        assert_eq!(call(port, "POST", "/api/v1/plugin-gui/sessions/sess1234/input", "t_mus", r#"{"type":"down","x":10,"y":10}"#).await.0, 403);
        assert_eq!(call(port, "POST", "/api/v1/plugin-gui/sessions/sess1234/input?token=t_master", "", r#"{"type":"down","x":10,"y":10}"#).await.0, 200);
        let (c_html, b_html) = call(port, "GET", "/api/v1/plugin-gui/sessions/sess1234/http/index.html?token=t_master", "", "").await;
        assert_eq!(c_html, 200);
        assert!(b_html.contains("mock-gui"));
        let (c_vw, b_vw) = call(port, "GET", "/plugin-gui/viewer/sess1234?token=t_master", "", "").await;
        assert_eq!(c_vw, 200);
        assert!(b_vw.contains("sess1234"));
        assert_eq!(call(port, "POST", "/api/v1/plugin-gui/bridges/register", "t_master", r#"{"bridge_id":"w1","x11_window_id":"0x40001","iem_path":true}"#).await.0, 403);
        assert_eq!(call(port, "POST", "/api/v1/plugin-gui/bridges/register", "t_master", r#"{"bridge_id":"w1","x11_window_id":"0x40001"}"#).await.0, 200);
        assert_eq!(call(port, "DELETE", "/api/v1/plugin-gui/sessions/sess1234", "t_master", "").await.0, 200);

        srv.abort();
        up_srv.abort();
        let _ = std::fs::remove_dir_all(&base);
    }
}

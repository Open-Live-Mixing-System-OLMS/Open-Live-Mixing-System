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

//! Core 0 pluggable third-party native plugin GUI gateway & multi-node proxy (ADR-017).
//! Zero new crates; forwards authenticated requests strictly to local Core 0 or
//! validated `NodesRegistry` peer endpoints (SSRF-safe, engineering roles only).

use std::collections::HashMap;
use std::net::SocketAddr;
use std::path::PathBuf;
use std::sync::Arc;
use std::time::Duration;

use axum::extract::ws::{Message, WebSocket};
use futures_util::{SinkExt, StreamExt};
use serde_json::{json, Value};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::TcpStream;
use tokio::sync::RwLock;

use crate::auth::Role;

pub const DEFAULT_PLUGIN_GUI_PORT: u16 = 8094;
#[allow(dead_code)]
pub const UNCERTIFIED_BADGE: &str = "Uncertified External Bridge (use at own risk)";
const UPSTREAM_TIMEOUT: Duration = Duration::from_secs(3);
const MAX_RESPONSE_BYTES: usize = 4 * 1024 * 1024;

#[derive(Clone)]
pub struct PluginGuiState {
    pub daemon_addr: SocketAddr,
    pub status_file: PathBuf,
    pub wrapper_html_path: PathBuf,
    pub session_targets: Arc<RwLock<HashMap<String, (SocketAddr, String)>>>,
}

impl PluginGuiState {
    pub fn new(daemon_addr: SocketAddr, status_file: PathBuf, wrapper_html_path: PathBuf) -> Self {
        Self {
            daemon_addr,
            status_file,
            wrapper_html_path,
            session_targets: Arc::new(RwLock::new(HashMap::new())),
        }
    }

    pub fn disabled() -> Self {
        Self::new(
            SocketAddr::from(([127, 0, 0, 1], DEFAULT_PLUGIN_GUI_PORT)),
            PathBuf::from("/run/olms/plugin-gui.json"),
            PathBuf::from("/usr/share/olms/webui/plugin-gui-wrapper.html"),
        )
    }

    pub async fn remember_session(&self, sid: &str, addr: SocketAddr, host_node: &str) {
        let mut map = self.session_targets.write().await;
        map.insert(sid.to_string(), (addr, host_node.to_string()));
    }

    pub async fn resolve_session_target(&self, sid: &str) -> (SocketAddr, String) {
        let map = self.session_targets.read().await;
        map.get(sid)
            .cloned()
            .unwrap_or_else(|| (self.daemon_addr, "Master".to_string()))
    }

    pub async fn forget_session(&self, sid: &str) {
        let mut map = self.session_targets.write().await;
        map.remove(sid);
    }

    pub fn read_local_status_fallback(&self) -> Value {
        if let Ok(raw) = std::fs::read_to_string(&self.status_file) {
            if let Ok(v) = serde_json::from_str::<Value>(&raw) {
                return v;
            }
        }
        json!({
            "ok": true,
            "running": false,
            "adr": "ADR-017",
            "message": "olms-plugin-gui daemon is idle/stopped (0 boot & idle cost).",
            "sessions": [],
            "bridges": [],
        })
    }

    pub fn render_wrapper_html(&self, session_id: &str) -> Result<String, &'static str> {
        validate_ident(session_id)?;
        let tpl = std::fs::read_to_string(&self.wrapper_html_path)
            .unwrap_or_else(|_| FALLBACK_WRAPPER_HTML.to_string());
        Ok(tpl.replace("__OLMS_SESSION_ID__", session_id))
    }
}

const FALLBACK_WRAPPER_HTML: &str = r#"<!doctype html><html><body><p>OLMS Plugin GUI wrapper missing for session __OLMS_SESSION_ID__.</p></body></html>"#;

/// Engineering roles only (`master`, `foh`, `monitor`). Never `musician`.
pub fn authorize_plugin_gui(role: &Role) -> Result<(), &'static str> {
    match role {
        Role::Master | Role::Foh | Role::Monitor => Ok(()),
        Role::Musician | Role::Unknown => Err("plugin_gui_forbidden_for_musician"),
    }
}

pub fn validate_ident(raw: &str) -> Result<(), &'static str> {
    if raw.is_empty() || raw.len() > 64 {
        return Err("invalid_identifier");
    }
    if raw
        .bytes()
        .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b':' | b'-'))
    {
        Ok(())
    } else {
        Err("invalid_identifier")
    }
}

pub fn validate_plugin_format(raw: &str) -> Result<&'static str, &'static str> {
    match raw.trim().to_ascii_lowercase().as_str() {
        "clap" => Ok("clap"),
        "lv2" => Ok("lv2"),
        "vst3" => Ok("vst3"),
        "bridge" => Ok("bridge"),
        _ => Err("invalid_plugin_format"),
    }
}

pub fn validate_x11_window_id(raw: &str) -> Result<(), &'static str> {
    if let Some(hex) = raw.strip_prefix("0x") {
        if !hex.is_empty() && hex.len() <= 16 && hex.bytes().all(|b| b.is_ascii_hexdigit()) {
            return Ok(());
        }
        return Err("invalid_x11_window_id");
    }
    if !raw.is_empty()
        && raw.len() <= 20
        && !raw.starts_with('0')
        && raw.bytes().all(|b| b.is_ascii_digit())
    {
        return Ok(());
    }
    Err("invalid_x11_window_id")
}

pub fn validate_display_name(raw: &str) -> Result<(), &'static str> {
    let Some(num) = raw.strip_prefix(':') else {
        return Err("invalid_display");
    };
    if !num.is_empty() && num.len() <= 3 && num.bytes().all(|b| b.is_ascii_digit()) {
        Ok(())
    } else {
        Err("invalid_display")
    }
}

pub fn validate_path_or_uri(raw: &str) -> Result<(), &'static str> {
    if raw.is_empty() || raw.len() > 512 || raw.contains("..") {
        return Err("invalid_plugin_path_or_uri");
    }
    if raw.bytes().all(|b| {
        b.is_ascii_alphanumeric()
            || matches!(
                b,
                b'.' | b'_' | b':' | b'/' | b'+' | b'=' | b'@' | b'%' | b'~' | b',' | b'-'
            )
    }) {
        Ok(())
    } else {
        Err("invalid_plugin_path_or_uri")
    }
}

pub fn sanitize_proxy_subpath(raw: &str) -> Result<String, &'static str> {
    let clean = raw.trim_start_matches('/');
    if clean.contains('\0')
        || clean.contains('\r')
        || clean.contains('\n')
        || clean.split('/').any(|seg| seg == "..")
    {
        return Err("invalid_proxy_path");
    }
    Ok(clean.to_string())
}

#[derive(Debug)]
pub struct UpstreamResponse {
    pub status: u16,
    pub content_type: String,
    pub etag: Option<String>,
    pub body: Vec<u8>,
}

/// Minimal zero-crate async HTTP/1.1 forwarder over loopback/AoIP LAN TCP.
pub async fn forward_http(
    addr: SocketAddr,
    method: &str,
    path: &str,
    body: Option<&[u8]>,
) -> Result<UpstreamResponse, &'static str> {
    forward_http_with_etag(addr, method, path, body, None).await
}

pub async fn forward_http_with_etag(
    addr: SocketAddr,
    method: &str,
    path: &str,
    body: Option<&[u8]>,
    if_none_match: Option<&str>,
) -> Result<UpstreamResponse, &'static str> {
    let payload = body.unwrap_or(&[]);
    let content_hdr = if body.is_some() {
        format!("Content-Type: application/json\r\nContent-Length: {}\r\n", payload.len())
    } else {
        "Content-Length: 0\r\n".to_string()
    };
    let inm_hdr = match if_none_match.filter(|s| !s.is_empty() && !s.contains('\r') && !s.contains('\n')) {
        Some(v) => format!("If-None-Match: {v}\r\n"),
        None => String::new(),
    };
    let req_head = format!(
        "{method} {path} HTTP/1.1\r\nHost: {addr}\r\n{content_hdr}{inm_hdr}Connection: close\r\n\r\n"
    );

    let fut = async move {
        let mut stream = TcpStream::connect(addr).await.map_err(|_| "upstream_unreachable")?;
        stream
            .write_all(req_head.as_bytes())
            .await
            .map_err(|_| "upstream_write_failed")?;
        if !payload.is_empty() {
            stream
                .write_all(payload)
                .await
                .map_err(|_| "upstream_write_failed")?;
        }
        let mut raw = Vec::with_capacity(4096);
        let mut buf = [0u8; 8192];
        loop {
            let n = stream.read(&mut buf).await.map_err(|_| "upstream_read_failed")?;
            if n == 0 {
                break;
            }
            if raw.len() + n > MAX_RESPONSE_BYTES + 16384 {
                return Err("upstream_response_too_large");
            }
            raw.extend_from_slice(&buf[..n]);
        }
        parse_http_response(&raw)
    };

    tokio::time::timeout(UPSTREAM_TIMEOUT, fut)
        .await
        .map_err(|_| "upstream_timeout")?
}

fn parse_http_response(raw: &[u8]) -> Result<UpstreamResponse, &'static str> {
    let split = raw
        .windows(4)
        .position(|w| w == b"\r\n\r\n")
        .ok_or("upstream_bad_http")?;
    let head = std::str::from_utf8(&raw[..split]).map_err(|_| "upstream_bad_http")?;
    let body = raw[split + 4..].to_vec();
    let mut lines = head.split("\r\n");
    let status_line = lines.next().ok_or("upstream_bad_http")?;
    let status: u16 = status_line
        .split_whitespace()
        .nth(1)
        .ok_or("upstream_bad_http")?
        .parse()
        .map_err(|_| "upstream_bad_http")?;
    let mut content_type = "application/octet-stream".to_string();
    let mut etag: Option<String> = None;
    for line in lines {
        if let Some((k, v)) = line.split_once(':') {
            if k.trim().eq_ignore_ascii_case("content-type") {
                content_type = v.trim().to_string();
            } else if k.trim().eq_ignore_ascii_case("etag") {
                etag = Some(v.trim().to_string());
            }
        }
    }
    Ok(UpstreamResponse {
        status,
        content_type,
        etag,
        body,
    })
}

/// Compact pure-Rust RFC 6455 WebSocket relay to upstream `xpra`/bridge stream endpoint.
pub async fn proxy_ws_to_upstream(mut client_ws: WebSocket, upstream_addr: SocketAddr, path: String) {
    let Ok(Ok(mut tcp)) = tokio::time::timeout(UPSTREAM_TIMEOUT, TcpStream::connect(upstream_addr)).await else {
        let _ = client_ws.close().await;
        return;
    };
    let ws_key = base64_encode(&make_nonce_16());
    let req = format!(
        "GET {path} HTTP/1.1\r\nHost: {upstream_addr}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: {ws_key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
    );
    if tcp.write_all(req.as_bytes()).await.is_err() {
        let _ = client_ws.close().await;
        return;
    }
    let mut hdr = Vec::with_capacity(512);
    let mut b = [0u8; 1];
    loop {
        if hdr.len() > 8192 {
            let _ = client_ws.close().await;
            return;
        }
        match tokio::time::timeout(UPSTREAM_TIMEOUT, tcp.read(&mut b)).await {
            Ok(Ok(1)) => {
                hdr.push(b[0]);
                if hdr.ends_with(b"\r\n\r\n") {
                    break;
                }
            }
            _ => {
                let _ = client_ws.close().await;
                return;
            }
        }
    }
    let Ok(hdr_str) = std::str::from_utf8(&hdr) else {
        let _ = client_ws.close().await;
        return;
    };
    if !hdr_str.lines().next().unwrap_or("").contains(" 101 ") {
        let _ = client_ws.close().await;
        return;
    }
    let expected_accept = ws_accept_key(&ws_key);
    let accept_ok = hdr_str.lines().any(|l| {
        l.split_once(':')
            .map(|(k, v)| k.trim().eq_ignore_ascii_case("sec-websocket-accept") && v.trim() == expected_accept)
            .unwrap_or(false)
    });
    if !accept_ok {
        let _ = client_ws.close().await;
        return;
    }

    let (mut up_r, mut up_w) = tcp.into_split();
    let (mut cl_w, mut cl_r) = client_ws.split();

    let c2u = tokio::spawn(async move {
        while let Some(Ok(msg)) = cl_r.next().await {
            let (opcode, data) = match msg {
                Message::Text(t) => (0x1u8, t.as_bytes().to_vec()),
                Message::Binary(bin) => (0x2u8, bin.to_vec()),
                Message::Ping(p) => (0x9u8, p.to_vec()),
                Message::Pong(p) => (0xAu8, p.to_vec()),
                Message::Close(_) => {
                    let _ = write_ws_client_frame(&mut up_w, 0x8, &[]).await;
                    break;
                }
            };
            if write_ws_client_frame(&mut up_w, opcode, &data).await.is_err() {
                break;
            }
        }
    });

    let u2c = tokio::spawn(async move {
        while let Ok((opcode, payload)) = read_ws_frame(&mut up_r).await {
            let res = match opcode {
                0x1 => match String::from_utf8(payload) {
                    Ok(s) => cl_w.send(Message::Text(s.into())).await,
                    Err(_) => break,
                },
                0x2 => cl_w.send(Message::Binary(payload.into())).await,
                0x9 => cl_w.send(Message::Ping(payload.into())).await,
                0xA => cl_w.send(Message::Pong(payload.into())).await,
                0x8 => {
                    let _ = cl_w.send(Message::Close(None)).await;
                    break;
                }
                _ => Ok(()),
            };
            if res.is_err() {
                break;
            }
        }
    });

    tokio::select! {
        _ = c2u => {},
        _ = u2c => {},
    }
}

async fn write_ws_client_frame<W: AsyncWriteExt + Unpin>(
    w: &mut W,
    opcode: u8,
    payload: &[u8],
) -> std::io::Result<()> {
    let mask = [0x37u8, 0xFA, 0x21, 0x3D];
    let mut head = Vec::with_capacity(14);
    head.push(0x80 | (opcode & 0x0F));
    let len = payload.len();
    if len <= 125 {
        head.push(0x80 | len as u8);
    } else if len <= 65535 {
        head.push(0x80 | 126);
        head.extend_from_slice(&(len as u16).to_be_bytes());
    } else {
        head.push(0x80 | 127);
        head.extend_from_slice(&(len as u64).to_be_bytes());
    }
    head.extend_from_slice(&mask);
    let mut masked = Vec::with_capacity(len);
    for (i, &byte) in payload.iter().enumerate() {
        masked.push(byte ^ mask[i & 3]);
    }
    w.write_all(&head).await?;
    w.write_all(&masked).await?;
    Ok(())
}

async fn read_ws_frame<R: AsyncReadExt + Unpin>(r: &mut R) -> std::io::Result<(u8, Vec<u8>)> {
    let mut hdr = [0u8; 2];
    r.read_exact(&mut hdr).await?;
    let opcode = hdr[0] & 0x0F;
    let masked = (hdr[1] & 0x80) != 0;
    let mut len = (hdr[1] & 0x7F) as usize;
    if len == 126 {
        let mut ext = [0u8; 2];
        r.read_exact(&mut ext).await?;
        len = u16::from_be_bytes(ext) as usize;
    } else if len == 127 {
        let mut ext = [0u8; 8];
        r.read_exact(&mut ext).await?;
        len = u64::from_be_bytes(ext) as usize;
    }
    if len > MAX_RESPONSE_BYTES {
        return Err(std::io::Error::new(std::io::ErrorKind::InvalidData, "ws frame too large"));
    }
    let mut mask = [0u8; 4];
    if masked {
        r.read_exact(&mut mask).await?;
    }
    let mut payload = vec![0u8; len];
    r.read_exact(&mut payload).await?;
    if masked {
        for (i, b) in payload.iter_mut().enumerate() {
            *b ^= mask[i & 3];
        }
    }
    Ok((opcode, payload))
}

fn make_nonce_16() -> [u8; 16] {
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let mut out = [0u8; 16];
    out.copy_from_slice(&nanos.to_le_bytes());
    out
}

fn ws_accept_key(key: &str) -> String {
    const GUID: &str = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    let mut input = Vec::with_capacity(key.len() + GUID.len());
    input.extend_from_slice(key.as_bytes());
    input.extend_from_slice(GUID.as_bytes());
    base64_encode(&sha1_digest(&input))
}

fn base64_encode(bytes: &[u8]) -> String {
    const TBL: &[u8] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity((bytes.len() + 2) / 3 * 4);
    for chunk in bytes.chunks(3) {
        let b0 = chunk[0] as u32;
        let b1 = if chunk.len() > 1 { chunk[1] as u32 } else { 0 };
        let b2 = if chunk.len() > 2 { chunk[2] as u32 } else { 0 };
        let n = (b0 << 16) | (b1 << 8) | b2;
        out.push(TBL[((n >> 18) & 63) as usize] as char);
        out.push(TBL[((n >> 12) & 63) as usize] as char);
        out.push(if chunk.len() > 1 { TBL[((n >> 6) & 63) as usize] as char } else { '=' });
        out.push(if chunk.len() > 2 { TBL[(n & 63) as usize] as char } else { '=' });
    }
    out
}

fn sha1_digest(data: &[u8]) -> [u8; 20] {
    let mut h: [u32; 5] = [0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0];
    let mut msg = data.to_vec();
    let bit_len = (msg.len() as u64) * 8;
    msg.push(0x80);
    while msg.len() % 64 != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bit_len.to_be_bytes());
    for chunk in msg.chunks_exact(64) {
        let mut w = [0u32; 80];
        for i in 0..16 {
            w[i] = u32::from_be_bytes([chunk[i * 4], chunk[i * 4 + 1], chunk[i * 4 + 2], chunk[i * 4 + 3]]);
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }
        let (mut a, mut b, mut c, mut d, mut e) = (h[0], h[1], h[2], h[3], h[4]);
        for (i, &wi) in w.iter().enumerate() {
            let (f, k) = match i {
                0..=19 => ((b & c) | ((!b) & d), 0x5A827999u32),
                20..=39 => (b ^ c ^ d, 0x6ED9EBA1u32),
                40..=59 => ((b & c) | (b & d) | (c & d), 0x8F1BBCDCu32),
                _ => (b ^ c ^ d, 0xCA62C1D6u32),
            };
            let temp = a.rotate_left(5).wrapping_add(f).wrapping_add(e).wrapping_add(k).wrapping_add(wi);
            e = d;
            d = c;
            c = b.rotate_left(30);
            b = a;
            a = temp;
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
    }
    let mut out = [0u8; 20];
    for (i, word) in h.iter().enumerate() {
        out[i * 4..i * 4 + 4].copy_from_slice(&word.to_be_bytes());
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn validates_inputs_and_rbac() {
        assert!(validate_ident("slot-1_lv2:main").is_ok());
        assert!(validate_ident("../evil").is_err());
        assert_eq!(validate_plugin_format("CLAP").unwrap(), "clap");
        assert_eq!(validate_plugin_format("vst3").unwrap(), "vst3");
        assert!(validate_plugin_format("wine_dll").is_err());
        assert!(validate_x11_window_id("0x00400001").is_ok());
        assert!(validate_x11_window_id("12345").is_ok());
        assert!(validate_x11_window_id("0").is_err());
        assert!(validate_display_name(":110").is_ok());
        assert!(validate_display_name("bad").is_err());
        assert!(validate_path_or_uri("http://lsp-plug.in/plugins/lv2/comp_delay_mono").is_ok());
        assert!(validate_path_or_uri("../../etc/passwd").is_err());
        assert!(sanitize_proxy_subpath("index.html").is_ok());
        assert!(sanitize_proxy_subpath("../secret").is_err());

        assert!(authorize_plugin_gui(&Role::Master).is_ok());
        assert!(authorize_plugin_gui(&Role::Foh).is_ok());
        assert!(authorize_plugin_gui(&Role::Monitor).is_ok());
        assert_eq!(
            authorize_plugin_gui(&Role::Unknown),
            Err("plugin_gui_forbidden_for_musician")
        );
        assert_eq!(
            authorize_plugin_gui(&Role::Musician),
            Err("plugin_gui_forbidden_for_musician")
        );
    }

    #[test]
    fn ws_accept_key_matches_rfc6455_vector() {
        assert_eq!(
            ws_accept_key("dGhlIHNhbXBsZSBub25jZQ=="),
            "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="
        );
    }
}

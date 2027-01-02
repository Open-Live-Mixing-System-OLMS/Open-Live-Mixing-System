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

//! 20-tablet concurrent WebSocket load & reconnect harness for Phase B fault-domain proof.

use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use futures_util::{SinkExt, StreamExt};
use serde_json::json;
use tokio_tungstenite::connect_async;
use tokio_tungstenite::tungstenite::Message;

#[tokio::main(flavor = "multi_thread", worker_threads = 4)]
async fn main() {
    let args: Vec<String> = std::env::args().collect();
    let ws_url = args.get(1).cloned().unwrap_or_else(|| "ws://127.0.0.1:8090/ws".to_string());
    let duration_s: u64 = args.get(2).and_then(|s| s.parse().ok()).unwrap_or(20);
    let master_tok = args.get(3).cloned().unwrap_or_else(|| "tok_olms_master_default".to_string());
    let mus_tok = args.get(4).cloned().unwrap_or_else(|| "tok_olms_musician_1".to_string());
    let num_clients: usize = 20;

    let stop = Arc::new(AtomicBool::new(false));
    let connected_now = Arc::new(AtomicUsize::new(0));
    let total_bin_frames = Arc::new(AtomicU64::new(0));
    let total_txt_frames = Arc::new(AtomicU64::new(0));
    let total_reconnects = Arc::new(AtomicU64::new(0));
    let total_cmds_sent = Arc::new(AtomicU64::new(0));

    let mut handles = Vec::new();
    for idx in 0..num_clients {
        let url = ws_url.clone();
        let stop_c = stop.clone();
        let conn_c = connected_now.clone();
        let bin_c = total_bin_frames.clone();
        let txt_c = total_txt_frames.clone();
        let rec_c = total_reconnects.clone();
        let cmd_c = total_cmds_sent.clone();
        let is_master = idx < 2;
        let tok = if is_master { master_tok.clone() } else { mus_tok.clone() };

        handles.push(tokio::spawn(async move {
            let mut first = true;
            while !stop_c.load(Ordering::Relaxed) {
                match connect_async(&url).await {
                    Ok((ws, _)) => {
                        if !first {
                            rec_c.fetch_add(1, Ordering::Relaxed);
                        }
                        first = false;
                        conn_c.fetch_add(1, Ordering::Relaxed);
                        let (mut tx, mut rx) = ws.split();

                        let auth_msg = json!({ "type": "auth", "token": tok }).to_string();
                        if tx.send(Message::Text(auth_msg.into())).await.is_err() {
                            conn_c.fetch_sub(1, Ordering::Relaxed);
                            tokio::time::sleep(Duration::from_millis(150)).await;
                            continue;
                        }
                        let ch_start = ((idx % 4) * 8) as u8;
                        let channels: Vec<u8> = if is_master {
                            (ch_start..ch_start + 16).filter(|&c| c < 48).collect()
                        } else {
                            vec![0, 1, 4, 5]
                        };
                        let sub = json!({
                            "type": "subscribe_viewport",
                            "channels": channels,
                            "buses": [0, 1],
                            "include_master": is_master,
                            "hz": 60,
                        })
                        .to_string();
                        let _ = tx.send(Message::Text(sub.into())).await;

                        let mut cmd_tick = tokio::time::interval(Duration::from_millis(250));
                        let mut phase: u32 = 0;
                        loop {
                            tokio::select! {
                                _ = cmd_tick.tick() => {
                                    if stop_c.load(Ordering::Relaxed) {
                                        break;
                                    }
                                    phase += 1;
                                    if is_master {
                                        let g = 0.6 + 0.1 * ((phase % 5) as f32);
                                        let param_id = (1u32 << 24) | (((idx as u32) % 8) << 16) | 1u32;
                                        let msg = json!({ "type": "set_param", "param_id": param_id, "value": g, "commit": true }).to_string();
                                        if tx.send(Message::Text(msg.into())).await.is_err() {
                                            break;
                                        }
                                        cmd_c.fetch_add(1, Ordering::Relaxed);
                                    } else {
                                        let g = 0.3 + 0.05 * ((phase % 4) as f32);
                                        let param_id = (13u32 << 24) | (0u32 << 16) | (0u32 << 8) | 12u32;
                                        let msg = json!({ "type": "set_param", "param_id": param_id, "value": g, "commit": true }).to_string();
                                        if tx.send(Message::Text(msg.into())).await.is_err() {
                                            break;
                                        }
                                        cmd_c.fetch_add(1, Ordering::Relaxed);
                                    }
                                }
                                maybe = rx.next() => {
                                    match maybe {
                                        Some(Ok(Message::Binary(b))) => {
                                            if b.len() >= 16 && &b[0..4] == b"OMTR" {
                                                bin_c.fetch_add(1, Ordering::Relaxed);
                                            }
                                        }
                                        Some(Ok(Message::Text(_))) => {
                                            txt_c.fetch_add(1, Ordering::Relaxed);
                                        }
                                        Some(Ok(_)) => {}
                                        _ => break,
                                    }
                                }
                            }
                        }
                        conn_c.fetch_sub(1, Ordering::Relaxed);
                    }
                    Err(_) => {
                        tokio::time::sleep(Duration::from_millis(150)).await;
                    }
                }
            }
        }));
    }

    let start = Instant::now();
    while start.elapsed() < Duration::from_secs(duration_s) {
        tokio::time::sleep(Duration::from_secs(2)).await;
        println!(
            "t={:2}s connected={:2}/{} bin_frames={} txt_frames={} cmds={} reconnects={}",
            start.elapsed().as_secs(),
            connected_now.load(Ordering::Relaxed),
            num_clients,
            total_bin_frames.load(Ordering::Relaxed),
            total_txt_frames.load(Ordering::Relaxed),
            total_cmds_sent.load(Ordering::Relaxed),
            total_reconnects.load(Ordering::Relaxed),
        );
    }
    stop.store(true, Ordering::Relaxed);
    for h in handles {
        let _ = h.await;
    }
    println!(
        "DONE bin_frames={} txt_frames={} cmds={} reconnects={}",
        total_bin_frames.load(Ordering::Relaxed),
        total_txt_frames.load(Ordering::Relaxed),
        total_cmds_sent.load(Ordering::Relaxed),
        total_reconnects.load(Ordering::Relaxed),
    );
}

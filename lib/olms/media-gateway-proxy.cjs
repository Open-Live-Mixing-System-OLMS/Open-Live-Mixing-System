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

// OLMS Core v2.0 — Media Gateway supervisor, master-only auth gate, and
// Dual-Port Option A TLS reverse proxy (ADR-011 #2).
// - Spawns /usr/lib/olms/olms-media-gateway (loopback-only C++ daemon)
// - Enforces /etc/olms/auth.json master-only access on /webrtc/*
// - Serves HTTP :8081 (/webrtc/*)
// - When TLS cert/key exist (and OLMS_WEBUI_HTTPS_ENABLE != 0), serves
//   HTTPS :8443 routing /webrtc/* locally and reverse-proxying Web UI +
//   WebSocket upgrades to Open Stage Control on 127.0.0.1:${OLMS_WEBUI_PORT}.
// Plain HTTP :8080 stays completely untouched for --local & musician clients.

'use strict';

const http = require('node:http');
const https = require('node:https');
const net = require('node:net');
const fs = require('node:fs');
const path = require('node:path');
const { spawn } = require('node:child_process');

const BIND_HOST = process.env.OLMS_MG_BIND_HOST || '0.0.0.0';
const MG_HTTP_PORT = parseInt(process.env.OLMS_MG_HTTP_PORT || '8081', 10);
const MG_INTERNAL_PORT = parseInt(process.env.OLMS_MG_INTERNAL_PORT || '18081', 10);
const WEBUI_PORT = parseInt(process.env.OLMS_WEBUI_PORT || '8080', 10);
const PLAYER_HTTP_PORT = parseInt(process.env.OLMS_PLAYER_HTTP_PORT || '8082', 10);
const HTTPS_ENABLE = (process.env.OLMS_WEBUI_HTTPS_ENABLE || 'auto').toLowerCase();
const HTTPS_PORT = parseInt(process.env.OLMS_WEBUI_HTTPS_PORT || '8443', 10);
const TLS_CERT = process.env.OLMS_TLS_CERT || '/etc/olms/tls/olms.crt';
const TLS_KEY = process.env.OLMS_TLS_KEY || '/etc/olms/tls/olms.key';
const AUTH_FILE = process.env.OLMS_AUTH_FILE || '/etc/olms/auth.json';
const CUR_MODE = process.env.OLMS_CUR_MODE || 'prod';
const DAEMON_BIN = process.env.OLMS_MG_BIN || '/usr/lib/olms/olms-media-gateway';

let cachedAuth = { mtimeMs: -1, usersByToken: new Map() };
let shuttingDown = false;
let daemon = null;
let restartTimer = null;

function loadAuth() {
    try {
        const st = fs.statSync(AUTH_FILE);
        if (st.mtimeMs === cachedAuth.mtimeMs) {
            return cachedAuth.usersByToken;
        }
        const raw = JSON.parse(fs.readFileSync(AUTH_FILE, 'utf8'));
        const map = new Map();
        const users = (raw && typeof raw.users === 'object' && raw.users) ? raw.users : {};
        for (const [name, info] of Object.entries(users)) {
            if (info && typeof info.token === 'string' && info.token.length > 0) {
                map.set(info.token, {
                    name,
                    role: String(info.role || 'musician').toLowerCase(),
                });
            }
        }
        cachedAuth = { mtimeMs: st.mtimeMs, usersByToken: map };
    } catch {
        // Keep last valid auth map (empty if never loaded) so errors fail closed.
    }
    return cachedAuth.usersByToken;
}

function isLoopback(addr) {
    return addr === '127.0.0.1' || addr === '::1' || addr === '::ffff:127.0.0.1';
}

function extractToken(req, parsedUrl) {
    const auth = req.headers.authorization;
    if (typeof auth === 'string' && auth.toLowerCase().startsWith('bearer ')) {
        return auth.slice(7).trim();
    }
    const hdr = req.headers['x-olms-token'];
    if (typeof hdr === 'string' && hdr.trim()) {
        return hdr.trim();
    }
    const qt = parsedUrl.searchParams.get('token');
    if (qt && qt.trim()) {
        return qt.trim();
    }
    return '';
}

function authorizeMaster(req, parsedUrl) {
    const token = extractToken(req, parsedUrl);
    if (token) {
        const users = loadAuth();
        const entry = users.get(token);
        if (entry && entry.role === 'master') {
            return { ok: true, user: entry.name };
        }
        return { ok: false, reason: 'master role required' };
    }
    // Match osc-lua-api.md §3: auto-master on loopback ONLY in --local mode when no token is provided.
    if (CUR_MODE === 'local' && isLoopback(req.socket.remoteAddress || '')) {
        return { ok: true, user: 'local-master' };
    }
    return { ok: false, reason: 'master role required' };
}

function setCorsHeaders(req, res) {
    const origin = req.headers.origin;
    if (origin) {
        res.setHeader('Access-Control-Allow-Origin', origin);
        res.setHeader('Vary', 'Origin');
    } else {
        res.setHeader('Access-Control-Allow-Origin', '*');
    }
    res.setHeader('Access-Control-Allow-Methods', 'GET, POST, OPTIONS');
    res.setHeader('Access-Control-Allow-Headers', 'Content-Type, Authorization, X-OLMS-Token');
}

function sendJson(res, code, obj) {
    const body = Buffer.from(JSON.stringify(obj), 'utf8');
    res.writeHead(code, {
        'Content-Type': 'application/json',
        'Content-Length': body.length,
        'Cache-Control': 'no-store',
    });
    res.end(body);
}

const ALLOWED_MG_PATHS = new Set(['/offer', '/talkback', '/hangup', '/status']);

// Bare-bones diagnostic HTML player served same-origin on :8443 (HTTPS) and :8081 (HTTP)
// so getUserMedia() and RTCPeerConnection operate outside Open Stage Control's ScriptVm sandbox.
// Operational styling is deferred to P2-05.
const PLAYER_HTML = `<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>OLMS Comms (Diag)</title>
<style>
  body { font-family: monospace; background: #141414; color: #e6e6e6; margin: 16px; }
  h2 { margin: 0 0 8px 0; font-size: 16px; }
  .row { margin: 10px 0; display: flex; flex-wrap: wrap; gap: 8px; align-items: center; }
  button { padding: 8px 14px; font-family: monospace; font-size: 13px; cursor: pointer; }
  button.active { background: #c62828; color: #fff; border: 1px solid #ff8a80; }
  input { padding: 6px 8px; font-family: monospace; width: 220px; background: #222; color: #eee; border: 1px solid #555; }
  .warn { background: #4a2a00; border: 1px solid #ff9800; padding: 8px; margin: 8px 0; display: none; }
  #status { padding: 6px 8px; background: #1e1e1e; border: 1px solid #444; }
  audio { width: 100%; max-width: 420px; }
</style>
</head>
<body>
<h2>OLMS WebRTC Comms (Diagnostic — Master Only)</h2>
<div id="httpWarn" class="warn">Plain HTTP on a remote host blocks microphone access (getUserMedia). Open this page via HTTPS (:8443) for Talkback.</div>
<div class="row">
  <label for="tok">Master Token:</label>
  <input id="tok" type="password" placeholder="auto on --local / ?token=...">
</div>
<div class="row">
  <button id="btnConnect">Connect Monitor + Talkback</button>
  <button id="btnDisconnect" disabled>Disconnect</button>
</div>
<div class="row">
  <button id="btnPtt" disabled>Talkback PTT (Hold)</button>
  <button id="btnLatch" disabled>Talkback Latch: OFF</button>
</div>
<div class="row">
  <audio id="monAudio" autoplay playsinline controls></audio>
</div>
<div id="status">Disconnected.</div>
<script>
(() => {
  const qs = new URLSearchParams(location.search);
  const tokEl = document.getElementById('tok');
  if (qs.get('token')) tokEl.value = qs.get('token');
  const statusEl = document.getElementById('status');
  const warnEl = document.getElementById('httpWarn');
  const btnConn = document.getElementById('btnConnect');
  const btnDisc = document.getElementById('btnDisconnect');
  const btnPtt = document.getElementById('btnPtt');
  const btnLatch = document.getElementById('btnLatch');
  const audioEl = document.getElementById('monAudio');

  const isLocal = location.hostname === '127.0.0.1' || location.hostname === 'localhost' || location.hostname === '::1';
  if (!window.isSecureContext && !isLocal) warnEl.style.display = 'block';

  let pc = null;
  let micStream = null;
  let sessionId = 'diag-' + Math.random().toString(36).slice(2, 10);
  let latchOn = false;

  function headers() {
    const h = { 'Content-Type': 'application/json' };
    if (tokEl.value.trim()) h['Authorization'] = 'Bearer ' + tokEl.value.trim();
    return h;
  }

  function log(msg) { statusEl.textContent = msg; }

  async function setTalkback(active) {
    try {
      const r = await fetch('/webrtc/talkback', { method: 'POST', headers: headers(), body: JSON.stringify({ active: !!active }) });
      if (!r.ok) log('Talkback gate error: HTTP ' + r.status);
    } catch (e) { log('Talkback gate failed: ' + e.message); }
    if (micStream) micStream.getAudioTracks().forEach(t => { t.enabled = !!active; });
  }

  async function disconnect() {
    latchOn = false;
    btnLatch.textContent = 'Talkback Latch: OFF';
    btnLatch.classList.remove('active');
    btnPtt.classList.remove('active');
    try { await fetch('/webrtc/hangup', { method: 'POST', headers: headers(), body: JSON.stringify({ session_id: sessionId }) }); } catch {}
    if (pc) { try { pc.close(); } catch {} pc = null; }
    if (micStream) { micStream.getTracks().forEach(t => t.stop()); micStream = null; }
    audioEl.srcObject = null;
    btnConn.disabled = false; btnDisc.disabled = true; btnPtt.disabled = true; btnLatch.disabled = true;
    log('Disconnected.');
  }

  btnConn.addEventListener('click', async () => {
    btnConn.disabled = true;
    log('Connecting (host ICE only)...');
    try {
      pc = new RTCPeerConnection({ iceServers: [] });
      pc.ontrack = (ev) => {
        if (ev.streams && ev.streams[0]) audioEl.srcObject = ev.streams[0];
        else audioEl.srcObject = new MediaStream([ev.track]);
      };
      pc.onconnectionstatechange = () => {
        log('State: ' + pc.connectionState + (micStream ? ' (Monitor+Talkback)' : ' (Monitor only)'));
        if (pc.connectionState === 'failed' || pc.connectionState === 'closed') disconnect();
      };

      // Try capturing mic for Talkback when Secure Context is available.
      if (navigator.mediaDevices && navigator.mediaDevices.getUserMedia) {
        try {
          micStream = await navigator.mediaDevices.getUserMedia({ audio: { echoCancellation: true, noiseSuppression: true, channelCount: 1 } });
          micStream.getAudioTracks().forEach(t => { t.enabled = false; pc.addTrack(t, micStream); });
        } catch (err) {
          log('Mic unavailable (' + err.message + '); connecting Monitor/PFL only.');
        }
      }

      if (!micStream) {
        pc.addTransceiver('audio', { direction: 'recvonly' });
      } else {
        const tx = pc.getTransceivers()[0];
        if (tx) tx.direction = 'sendrecv';
      }

      const offer = await pc.createOffer();
      await pc.setLocalDescription(offer);
      await new Promise((resolve) => {
        if (pc.iceGatheringState === 'complete') return resolve();
        const t = setTimeout(resolve, 2500);
        pc.addEventListener('icegatheringstatechange', () => {
          if (pc.iceGatheringState === 'complete') { clearTimeout(t); resolve(); }
        });
      });

      const resp = await fetch('/webrtc/offer', {
        method: 'POST',
        headers: headers(),
        body: JSON.stringify({ type: 'offer', sdp: pc.localDescription.sdp, session_id: sessionId })
      });
      if (!resp.ok) throw new Error('HTTP ' + resp.status);
      const answer = await resp.json();
      await pc.setRemoteDescription(new RTCSessionDescription({ type: 'answer', sdp: answer.sdp }));

      btnDisc.disabled = false;
      btnPtt.disabled = !micStream;
      btnLatch.disabled = !micStream;
      log('Connected (' + (micStream ? 'Monitor + Talkback' : 'Monitor only') + ').');
    } catch (e) {
      log('Connect error: ' + e.message);
      await disconnect();
    }
  });

  btnDisc.addEventListener('click', disconnect);
  btnPtt.addEventListener('pointerdown', (e) => { e.preventDefault(); if (!latchOn) { btnPtt.classList.add('active'); setTalkback(true); } });
  const endPtt = () => { if (!latchOn) { btnPtt.classList.remove('active'); setTalkback(false); } };
  btnPtt.addEventListener('pointerup', endPtt);
  btnPtt.addEventListener('pointerleave', endPtt);
  btnPtt.addEventListener('pointercancel', endPtt);

  btnLatch.addEventListener('click', () => {
    latchOn = !latchOn;
    btnLatch.textContent = 'Talkback Latch: ' + (latchOn ? 'ON' : 'OFF');
    btnLatch.classList.toggle('active', latchOn);
    setTalkback(latchOn);
  });

  window.addEventListener('beforeunload', () => { try { navigator.sendBeacon('/webrtc/hangup', JSON.stringify({ session_id: sessionId })); } catch {} });
})();
</script>
</body>
</html>
`;

function handleWebRtc(req, res, parsedUrl) {
    if (req.method === 'GET' && parsedUrl.pathname === '/webrtc/player.html') {
        const buf = Buffer.from(PLAYER_HTML, 'utf8');
        res.writeHead(200, {
            'Content-Type': 'text/html; charset=utf-8',
            'Content-Length': buf.length,
            'Cache-Control': 'no-store',
        });
        res.end(buf);
        return;
    }

    setCorsHeaders(req, res);
    if (req.method === 'OPTIONS') {
        res.writeHead(204);
        res.end();
        return;
    }

    const auth = authorizeMaster(req, parsedUrl);
    if (!auth.ok) {
        sendJson(res, 403, { error: auth.reason });
        return;
    }

    const subPath = parsedUrl.pathname.replace(/^\/webrtc/, '') || '/';
    if (!ALLOWED_MG_PATHS.has(subPath)) {
        sendJson(res, 404, { error: 'unknown webrtc endpoint' });
        return;
    }

    const upstreamReq = http.request({
        hostname: '127.0.0.1',
        port: MG_INTERNAL_PORT,
        path: subPath,
        method: req.method,
        headers: {
            'Content-Type': req.headers['content-type'] || 'application/json',
            ...(req.headers['content-length'] ? { 'Content-Length': req.headers['content-length'] } : {}),
        },
        timeout: 10000,
    }, (upstreamRes) => {
        res.writeHead(upstreamRes.statusCode || 502, {
            'Content-Type': upstreamRes.headers['content-type'] || 'application/json',
            'Cache-Control': 'no-store',
        });
        upstreamRes.pipe(res);
    });

    upstreamReq.on('timeout', () => {
        upstreamReq.destroy();
        if (!res.headersSent) sendJson(res, 504, { error: 'media gateway timeout' });
    });

    upstreamReq.on('error', () => {
        if (!res.headersSent) sendJson(res, 503, { error: 'media gateway unavailable' });
    });

    req.pipe(upstreamReq);
}

function proxyHttpToWebUi(req, res) {
    const fwdHeaders = { ...req.headers };
    fwdHeaders.host = `127.0.0.1:${WEBUI_PORT}`;
    fwdHeaders['x-forwarded-proto'] = 'https';

    const upstreamReq = http.request({
        hostname: '127.0.0.1',
        port: WEBUI_PORT,
        path: req.url,
        method: req.method,
        headers: fwdHeaders,
    }, (upstreamRes) => {
        res.writeHead(upstreamRes.statusCode || 502, upstreamRes.headers);
        upstreamRes.pipe(res);
    });

    upstreamReq.on('error', () => {
        if (!res.headersSent) {
            res.writeHead(502, { 'Content-Type': 'text/plain' });
            res.end('OLMS Web UI backend unavailable\n');
        }
    });

    req.pipe(upstreamReq);
}

function proxyHttpToPlayer(req, res) {
    const clientIp = (req.socket && req.socket.remoteAddress) || '';
    const headers = {
        ...req.headers,
        host: `127.0.0.1:${PLAYER_HTTP_PORT}`,
        'x-forwarded-proto': 'https',
        'x-olms-proxied': 'https-proxy',
        'x-olms-client-ip': clientIp,
    };
    const upstream = http.request({
        hostname: '127.0.0.1',
        port: PLAYER_HTTP_PORT,
        path: req.url || '/player/status',
        method: req.method || 'GET',
        headers,
    }, (upRes) => {
        res.writeHead(upRes.statusCode || 502, upRes.headers);
        upRes.pipe(res);
    });
    upstream.on('error', () => {
        if (!res.headersSent) sendJson(res, 503, { ok: false, error: 'player service unavailable' });
    });
    req.pipe(upstream);
}

function proxyWsUpgrade(req, clientSocket, head) {
    const isPlayer = String(req.url || '').startsWith('/player/');
    const targetPort = isPlayer ? PLAYER_HTTP_PORT : WEBUI_PORT;
    const clientIp = (req.socket && req.socket.remoteAddress) || '';
    const upstreamSocket = net.connect(targetPort, '127.0.0.1', () => {
        const lines = [`${req.method} ${req.url} HTTP/${req.httpVersion}`];
        for (let i = 0; i < req.rawHeaders.length; i += 2) {
            const k = req.rawHeaders[i];
            const v = req.rawHeaders[i + 1];
            if (k.toLowerCase() === 'host') {
                lines.push(`Host: 127.0.0.1:${targetPort}`);
            } else {
                lines.push(`${k}: ${v}`);
            }
        }
        lines.push('X-Forwarded-Proto: https');
        if (isPlayer) {
            lines.push('X-OLMS-Proxied: https-proxy', `X-OLMS-Client-Ip: ${clientIp}`);
        }
        lines.push('', '');
        upstreamSocket.write(lines.join('\r\n'));
        if (head && head.length) upstreamSocket.write(head);
        upstreamSocket.pipe(clientSocket);
        clientSocket.pipe(upstreamSocket);
    });

    const cleanup = () => {
        if (!clientSocket.destroyed) clientSocket.destroy();
        if (!upstreamSocket.destroyed) upstreamSocket.destroy();
    };
    upstreamSocket.on('error', cleanup);
    clientSocket.on('error', cleanup);
}

function startDaemon() {
    if (shuttingDown) return;
    if (!fs.existsSync(DAEMON_BIN)) {
        console.error(`[olms-mg-proxy] Daemon binary not found: ${DAEMON_BIN}`);
        return;
    }
    daemon = spawn(DAEMON_BIN, [], {
        stdio: 'inherit',
        env: { ...process.env, OLMS_MG_INTERNAL_PORT: String(MG_INTERNAL_PORT) },
    });
    daemon.on('exit', (code, signal) => {
        daemon = null;
        if (!shuttingDown) {
            console.error(`[olms-mg-proxy] Daemon exited (code=${code}, signal=${signal}); restarting in 2 s`);
            restartTimer = setTimeout(startDaemon, 2000);
        }
    });
}

function createHttpSignalingServer() {
    const srv = http.createServer((req, res) => {
        const parsedUrl = new URL(req.url || '/', `http://${req.headers.host || 'localhost'}`);
        if (parsedUrl.pathname.startsWith('/webrtc/')) {
            handleWebRtc(req, res, parsedUrl);
            return;
        }
        if (parsedUrl.pathname === '/healthz') {
            sendJson(res, 200, { ok: true, mode: CUR_MODE, https_enabled: Boolean(httpsServer) });
            return;
        }
        sendJson(res, 404, { error: 'not found' });
    });
    srv.listen(MG_HTTP_PORT, BIND_HOST, () => {
        console.log(`[olms-mg-proxy] HTTP signaling listening on ${BIND_HOST}:${MG_HTTP_PORT} (master-only /webrtc/*)`);
    });
    return srv;
}

function tryCreateHttpsProxy() {
    if (HTTPS_ENABLE === '0' || HTTPS_ENABLE === 'false' || HTTPS_ENABLE === 'off') {
        console.log('[olms-mg-proxy] HTTPS :8443 disabled by config.');
        return null;
    }
    let key;
    let cert;
    try {
        key = fs.readFileSync(TLS_KEY);
        cert = fs.readFileSync(TLS_CERT);
    } catch (err) {
        if (HTTPS_ENABLE === '1' || HTTPS_ENABLE === 'true' || HTTPS_ENABLE === 'on') {
            console.error(`[olms-mg-proxy] HTTPS enabled but TLS files unreadable (${TLS_CERT}, ${TLS_KEY}): ${err.message}`);
        } else {
            console.log(`[olms-mg-proxy] HTTPS proxy inactive (run 'sudo olms tls-init' to enable :${HTTPS_PORT}).`);
        }
        return null;
    }

    const srv = https.createServer({ key, cert }, (req, res) => {
        const parsedUrl = new URL(req.url || '/', `https://${req.headers.host || 'localhost'}`);
        if (parsedUrl.pathname.startsWith('/webrtc/')) {
            handleWebRtc(req, res, parsedUrl);
            return;
        }
        if (parsedUrl.pathname.startsWith('/player/')) {
            proxyHttpToPlayer(req, res);
            return;
        }
        proxyHttpToWebUi(req, res);
    });
    srv.on('upgrade', proxyWsUpgrade);
    srv.listen(HTTPS_PORT, BIND_HOST, () => {
        console.log(`[olms-mg-proxy] HTTPS Dual-Port proxy listening on ${BIND_HOST}:${HTTPS_PORT} -> 127.0.0.1:${WEBUI_PORT} + /webrtc/*`);
    });
    return srv;
}

// Sanity check auth dir readability notice.
if (!fs.existsSync(AUTH_FILE)) {
    console.warn(`[olms-mg-proxy] Warning: ${AUTH_FILE} not found; remote /webrtc/* requests will fail closed (403).`);
}
loadAuth();
startDaemon();
const httpServer = createHttpSignalingServer();
const httpsServer = tryCreateHttpsProxy();

function shutdown() {
    if (shuttingDown) return;
    shuttingDown = true;
    if (restartTimer) clearTimeout(restartTimer);
    try { httpServer.close(); } catch {}
    if (httpsServer) { try { httpsServer.close(); } catch {} }
    if (daemon) {
        try { daemon.kill('SIGTERM'); } catch {}
        setTimeout(() => {
            if (daemon) { try { daemon.kill('SIGKILL'); } catch {} }
            process.exit(0);
        }, 2000).unref();
    } else {
        process.exit(0);
    }
}

process.on('SIGTERM', shutdown);
process.on('SIGINT', shutdown);

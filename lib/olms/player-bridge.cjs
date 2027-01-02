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

// OLMS Core v2.0 — Stereo Media Player Supervisor, master-only HTTP/WS bridge,
// atomic browser upload, pre-show USB courier import, emergency RAM pre-load,
// and OLMS-KEY manifest-only sync (ADR-012, P2-06).
// Zero external npm dependencies (native Node.js http/fs/crypto + RFC 6455 WS).

'use strict';

const http = require('node:http');
const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');
const { spawn, execFile } = require('node:child_process');

const BIND_HOST = (process.env.OLMS_PLAYER_BIND_HOST || '0.0.0.0').trim();
const HTTP_PORT = parseInt(process.env.OLMS_PLAYER_HTTP_PORT || '8082', 10);
const INTERNAL_PORT = parseInt(process.env.OLMS_PLAYER_INTERNAL_PORT || '18082', 10);
const AUTH_FILE = process.env.OLMS_AUTH_FILE || '/etc/olms/auth.json';
const CUR_MODE = (process.env.OLMS_CUR_MODE || 'prod').toLowerCase();
const DAEMON_BIN = process.env.OLMS_PLAYER_BIN || '/usr/lib/olms/olms-player';
const REC_MEDIA_DIR = process.env.OLMS_PLAYER_MEDIA_DIR || '/mnt/olms-rec/media';
const FALLBACK_MEDIA_DIR = process.env.OLMS_PLAYER_FALLBACK_MEDIA_DIR || '/var/lib/olms/media';
const PLAYLISTS_DIR = process.env.OLMS_PLAYER_PLAYLISTS_DIR || '/var/lib/olms/playlists';
const OLMS_KEY_MOUNT = process.env.OLMS_KEY_MOUNT || '/mnt/olms-key';
const MAX_UPLOAD_MB = Math.max(1, parseInt(process.env.OLMS_PLAYER_MAX_UPLOAD_MB || '200', 10));
const MAX_UPLOAD_BYTES = MAX_UPLOAD_MB * 1024 * 1024;
const MAX_MANIFEST_BYTES = 256 * 1024; // OLMS-KEY strictly small JSON/M3U metadata only
const USB_TOPOLOGY_TOOL = process.env.OLMS_USB_TOPOLOGY_TOOL || (
    fs.existsSync('/usr/share/olms/tools/olms-usb-topology.sh')
        ? '/usr/share/olms/tools/olms-usb-topology.sh'
        : path.resolve(__dirname, '../../tools/olms-usb-topology.sh')
);

const ALLOWED_EXTS = new Set([
    '.mp3', '.wav', '.flac', '.ogg', '.m4a', '.aiff', '.aif', '.aifc', '.opus',
]);
const MANIFEST_EXTS = new Set(['.json', '.m3u', '.m3u8']);

let cachedAuth = { mtimeMs: -1, usersByToken: new Map() };
let shuttingDown = false;
let daemon = null;
let restartTimer = null;
const wsClients = new Set();
let lastStatusJson = '';
let pollTimer = null;

function ensureDir(dirPath) {
    try {
        fs.mkdirSync(dirPath, { recursive: true });
        return true;
    } catch {
        return false;
    }
}

function isWritableDir(dirPath) {
    try {
        if (!ensureDir(dirPath)) return false;
        fs.accessSync(dirPath, fs.constants.R_OK | fs.constants.W_OK);
        return true;
    } catch {
        return false;
    }
}

function resolveMediaDir() {
    if (isWritableDir(REC_MEDIA_DIR)) {
        return { dir: REC_MEDIA_DIR, usingFallback: false };
    }
    ensureDir(FALLBACK_MEDIA_DIR);
    return { dir: FALLBACK_MEDIA_DIR, usingFallback: true };
}

function loadAuth() {
    try {
        const st = fs.statSync(AUTH_FILE);
        if (st.mtimeMs === cachedAuth.mtimeMs) return cachedAuth.usersByToken;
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
        // Fail closed keeping previous map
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
    if (typeof hdr === 'string' && hdr.trim()) return hdr.trim();
    const qt = parsedUrl ? parsedUrl.searchParams.get('token') : '';
    if (qt && qt.trim()) return qt.trim();
    return '';
}

function authorizeMaster(req, parsedUrl) {
    const token = extractToken(req, parsedUrl);
    if (token) {
        const entry = loadAuth().get(token);
        if (entry && entry.role === 'master') return { ok: true, user: entry.name };
        return { ok: false, reason: 'master role required' };
    }
    const remote = (req.socket && req.socket.remoteAddress) || '';
    const proxied = Boolean(req.headers['x-forwarded-for'] || req.headers['x-olms-proxied']);
    if (CUR_MODE === 'local' && isLoopback(remote) && !proxied) {
        return { ok: true, user: 'local-master' };
    }
    // Same-origin proxy from :8080/:8443 passes original client IP in x-olms-client-ip
    if (CUR_MODE === 'local' && isLoopback(remote) && isLoopback(String(req.headers['x-olms-client-ip'] || ''))) {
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
    res.setHeader('Access-Control-Allow-Headers', 'Authorization, Content-Type, X-OLMS-Token, X-Filename');
    res.setHeader('Access-Control-Allow-Methods', 'GET, POST, PUT, DELETE, OPTIONS');
}

function sendJson(res, status, obj) {
    const body = Buffer.from(JSON.stringify(obj), 'utf8');
    res.writeHead(status, {
        'Content-Type': 'application/json; charset=utf-8',
        'Content-Length': body.length,
        'Cache-Control': 'no-store',
    });
    res.end(body);
}

function sanitizeFilename(raw) {
    if (typeof raw !== 'string') return '';
    const base = path.basename(raw.replace(/\\/g, '/')).trim();
    if (!base || base === '.' || base === '..' || base.includes('\0')) return '';
    const cleaned = base.replace(/[^a-zA-Z0-9._\- ()+]/g, '_');
    return cleaned.slice(0, 180);
}

function hasAllowedExt(filename) {
    return ALLOWED_EXTS.has(path.extname(filename).toLowerCase());
}

function validateAudioMagic(buf, ext) {
    if (!Buffer.isBuffer(buf) || buf.length < 12) return false;
    const e = ext.toLowerCase();
    const ascii = (start, len) => buf.subarray(start, start + len).toString('ascii');
    if (e === '.wav') return ascii(0, 4) === 'RIFF' && ascii(8, 4) === 'WAVE';
    if (e === '.flac') return ascii(0, 4) === 'fLaC';
    if (e === '.ogg' || e === '.opus') return ascii(0, 4) === 'OggS';
    if (e === '.m4a') return ascii(4, 4) === 'ftyp';
    if (e === '.aiff' || e === '.aif' || e === '.aifc') {
        return ascii(0, 4) === 'FORM' && (ascii(8, 4) === 'AIFF' || ascii(8, 4) === 'AIFC');
    }
    if (e === '.mp3') {
        if (ascii(0, 3) === 'ID3') return true;
        return buf[0] === 0xff && (buf[1] & 0xe0) === 0xe0;
    }
    return false;
}

function resolveInside(rootDir, filename) {
    const clean = sanitizeFilename(filename);
    if (!clean) return null;
    const rootReal = fs.existsSync(rootDir) ? fs.realpathSync(rootDir) : path.resolve(rootDir);
    const full = path.resolve(rootReal, clean);
    if (!full.startsWith(rootReal + path.sep)) return null;
    return { clean, full };
}

function readJsonBody(req, maxBytes = 256 * 1024) {
    return new Promise((resolve, reject) => {
        const chunks = [];
        let total = 0;
        req.on('data', (c) => {
            total += c.length;
            if (total > maxBytes) {
                reject(new Error('body too large'));
                req.destroy();
                return;
            }
            chunks.push(c);
        });
        req.on('end', () => {
            if (total === 0) return resolve({});
            try {
                resolve(JSON.parse(Buffer.concat(chunks).toString('utf8')));
            } catch {
                reject(new Error('invalid JSON body'));
            }
        });
        req.on('error', reject);
    });
}

function daemonRequest(method, reqPath, bodyObj = null) {
    return new Promise((resolve, reject) => {
        const bodyBuf = bodyObj ? Buffer.from(JSON.stringify(bodyObj), 'utf8') : null;
        const opts = {
            hostname: '127.0.0.1',
            port: INTERNAL_PORT,
            path: reqPath,
            method,
            timeout: 8000,
            headers: bodyBuf
                ? { 'Content-Type': 'application/json', 'Content-Length': bodyBuf.length }
                : {},
        };
        const r = http.request(opts, (resp) => {
            const chunks = [];
            resp.on('data', (c) => chunks.push(c));
            resp.on('end', () => {
                const raw = Buffer.concat(chunks).toString('utf8');
                try {
                    resolve({ status: resp.statusCode || 500, json: JSON.parse(raw), raw });
                } catch {
                    resolve({ status: resp.statusCode || 500, json: { ok: false, raw }, raw });
                }
            });
        });
        r.on('timeout', () => {
            r.destroy(new Error('olms-player daemon timeout'));
        });
        r.on('error', reject);
        if (bodyBuf) r.write(bodyBuf);
        r.end();
    });
}

function runUsbTopology() {
    return new Promise((resolve) => {
        if (!fs.existsSync(USB_TOPOLOGY_TOOL)) {
            resolve({ controllers: [], collisions: [], unavailable: true });
            return;
        }
        execFile(USB_TOPOLOGY_TOOL, ['--json'], { timeout: 5000 }, (err, stdout) => {
            if (err) {
                resolve({ controllers: [], collisions: [], error: err.message });
                return;
            }
            try {
                resolve(JSON.parse(stdout));
            } catch {
                resolve({ controllers: [], collisions: [], error: 'invalid topology json' });
            }
        });
    });
}

function listUsbBlockDevices() {
    const usbDevs = new Map();
    try {
        for (const blk of fs.readdirSync('/sys/block')) {
            if (blk.startsWith('loop') || blk.startsWith('ram') || blk.startsWith('zram') || blk.startsWith('dm-')) {
                continue;
            }
            const devLink = `/sys/block/${blk}/device`;
            if (!fs.existsSync(devLink)) continue;
            const resolved = fs.realpathSync(devLink);
            if (!resolved.includes('/usb')) continue;
            let model = '';
            const modelPath = `${devLink}/model`;
            if (fs.existsSync(modelPath)) model = fs.readFileSync(modelPath, 'utf8').trim();
            usbDevs.set(`/dev/${blk}`, model);
        }
    } catch {
        // ignore sysfs read errors
    }
    return usbDevs;
}

function listMountedUsbDrives() {
    const usbBlocks = listUsbBlockDevices();
    const drives = [];
    try {
        const mounts = fs.readFileSync('/proc/mounts', 'utf8').split(/\r?\n/);
        for (const line of mounts) {
            const parts = line.split(' ');
            if (parts.length < 3) continue;
            const [dev, mnt, fstype] = parts;
            const mountpoint = mnt.replace(/\\040/g, ' ');
            if (mountpoint === '/mnt/olms-rec' || mountpoint === OLMS_KEY_MOUNT) continue;
            const baseDev = dev.replace(/p?\d+$/, '');
            if (usbBlocks.has(baseDev)) {
                drives.push({
                    device: dev,
                    mountpoint,
                    fstype,
                    model: usbBlocks.get(baseDev) || '',
                });
            }
        }
    } catch {
        // ignore
    }
    return drives;
}

function scanAudioFiles(rootDir, maxEntries = 250) {
    const out = [];
    const walk = (dir, depth) => {
        if (depth > 3 || out.length >= maxEntries) return;
        let entries;
        try {
            entries = fs.readdirSync(dir, { withFileTypes: true });
        } catch {
            return;
        }
        for (const ent of entries) {
            if (out.length >= maxEntries) break;
            if (ent.name.startsWith('.')) continue;
            const full = path.join(dir, ent.name);
            if (ent.isDirectory()) {
                walk(full, depth + 1);
            } else if (ent.isFile() && hasAllowedExt(ent.name)) {
                try {
                    const st = fs.statSync(full);
                    out.push({
                        name: ent.name,
                        path: full,
                        size_bytes: st.size,
                        mtime_ms: Math.round(st.mtimeMs),
                    });
                } catch {
                    // skip vanished
                }
            }
        }
    };
    walk(rootDir, 0);
    out.sort((a, b) => a.name.localeCompare(b.name));
    return out;
}

function listLibrary() {
    const { dir, usingFallback } = resolveMediaDir();
    const files = scanAudioFiles(dir, 500).map((f) => ({
        name: f.name,
        path: f.path,
        ext: path.extname(f.name).toLowerCase(),
        size_bytes: f.size_bytes,
        mtime_ms: f.mtime_ms,
    }));
    return { dir, using_fallback: usingFallback, files };
}

function fsyncFileAndRename(tmpPath, destPath) {
    const fd = fs.openSync(tmpPath, 'r+');
    try {
        fs.fsyncSync(fd);
    } finally {
        fs.closeSync(fd);
    }
    fs.renameSync(tmpPath, destPath);
}

function handleUpload(req, res, parsedUrl) {
    const rawName = req.headers['x-filename'] || parsedUrl.searchParams.get('filename') || '';
    const clean = sanitizeFilename(String(rawName));
    if (!clean || !hasAllowedExt(clean)) {
        sendJson(res, 400, {
            error: 'invalid filename or unsupported extension (allowed: mp3, wav, flac, ogg, m4a, aiff, aif, aifc, opus)',
        });
        req.resume();
        return;
    }
    const { dir, usingFallback } = resolveMediaDir();
    ensureDir(dir);
    const dest = resolveInside(dir, clean);
    if (!dest) {
        sendJson(res, 400, { error: 'invalid target path' });
        req.resume();
        return;
    }

    const tmpName = `.olms-upload-${crypto.randomBytes(6).toString('hex')}.tmp`;
    const tmpPath = path.join(dir, tmpName);
    const out = fs.createWriteStream(tmpPath, { mode: 0o664 });
    let bytes = 0;
    let head = Buffer.alloc(0);
    let aborted = false;

    const cleanup = () => {
        try { out.destroy(); } catch {}
        try { fs.unlinkSync(tmpPath); } catch {}
    };

    req.on('data', (chunk) => {
        if (aborted) return;
        bytes += chunk.length;
        if (bytes > MAX_UPLOAD_BYTES) {
            aborted = true;
            cleanup();
            if (!res.headersSent) sendJson(res, 413, { error: `upload exceeds ${MAX_UPLOAD_MB} MB limit` });
            req.destroy();
            return;
        }
        if (head.length < 32) {
            head = Buffer.concat([head, chunk.subarray(0, 32 - head.length)]);
        }
        if (!out.write(chunk)) {
            req.pause();
            out.once('drain', () => req.resume());
        }
    });

    req.on('end', () => {
        if (aborted) return;
        out.end(() => {
            if (!validateAudioMagic(head, path.extname(clean))) {
                cleanup();
                sendJson(res, 400, { error: 'file magic header does not match audio format' });
                return;
            }
            try {
                fsyncFileAndRename(tmpPath, dest.full);
                sendJson(res, 200, {
                    ok: true,
                    name: dest.clean,
                    path: dest.full,
                    size_bytes: bytes,
                    using_fallback: usingFallback,
                });
            } catch (err) {
                cleanup();
                sendJson(res, 500, { error: `atomic move failed: ${err.message}` });
            }
        });
    });

    req.on('error', (err) => {
        if (aborted) return;
        aborted = true;
        cleanup();
        if (!res.headersSent) sendJson(res, 500, { error: err.message });
    });
}

function sanitizePlaylistName(raw) {
    const s = String(raw || '').trim().replace(/\.json$/i, '');
    if (!/^[a-zA-Z0-9._\-]{1,80}$/.test(s)) return '';
    return s;
}

function syncPlaylistsToOlmsKey() {
    if (!fs.existsSync(OLMS_KEY_MOUNT) || !isWritableDir(OLMS_KEY_MOUNT)) {
        return { ok: false, status: 404, error: 'OLMS-KEY not mounted or not writable', mount: OLMS_KEY_MOUNT };
    }
    ensureDir(PLAYLISTS_DIR);
    const destDir = path.join(OLMS_KEY_MOUNT, 'olms', 'playlists');
    ensureDir(destDir);
    const synced = [];
    const rejected = [];

    for (const ent of fs.readdirSync(PLAYLISTS_DIR, { withFileTypes: true })) {
        if (!ent.isFile()) continue;
        const ext = path.extname(ent.name).toLowerCase();
        if (!MANIFEST_EXTS.has(ext)) {
            rejected.push({ name: ent.name, reason: 'non-manifest file forbidden on OLMS-KEY' });
            continue;
        }
        const src = path.join(PLAYLISTS_DIR, ent.name);
        const st = fs.statSync(src);
        if (st.size > MAX_MANIFEST_BYTES) {
            rejected.push({ name: ent.name, reason: `exceeds ${MAX_MANIFEST_BYTES} B manifest cap` });
            continue;
        }
        const dst = path.join(destDir, ent.name);
        const tmp = path.join(destDir, `.${ent.name}.tmp`);
        fs.copyFileSync(src, tmp);
        fsyncFileAndRename(tmp, dst);
        synced.push({ name: ent.name, size_bytes: st.size });
    }
    return { ok: true, status: 200, mount: OLMS_KEY_MOUNT, dest: destDir, synced, rejected };
}

// --- Zero-dependency RFC 6455 WebSocket helpers ---
function wsEncodeFrame(text) {
    const payload = Buffer.from(text, 'utf8');
    const len = payload.length;
    let hdr;
    if (len < 126) {
        hdr = Buffer.alloc(2);
        hdr[0] = 0x81;
        hdr[1] = len;
    } else if (len < 65536) {
        hdr = Buffer.alloc(4);
        hdr[0] = 0x81;
        hdr[1] = 126;
        hdr.writeUInt16BE(len, 2);
    } else {
        hdr = Buffer.alloc(10);
        hdr[0] = 0x81;
        hdr[1] = 127;
        hdr.writeBigUInt64BE(BigInt(len), 2);
    }
    return Buffer.concat([hdr, payload]);
}

function wsBroadcast(obj) {
    if (wsClients.size === 0) return;
    const frame = wsEncodeFrame(JSON.stringify(obj));
    for (const sock of wsClients) {
        if (sock.destroyed) {
            wsClients.delete(sock);
            continue;
        }
        try {
            sock.write(frame);
        } catch {
            wsClients.delete(sock);
        }
    }
}

function handleWsUpgrade(req, socket) {
    const parsedUrl = new URL(req.url || '/', `http://${req.headers.host || 'localhost'}`);
    if (parsedUrl.pathname !== '/player/ws') {
        socket.end('HTTP/1.1 404 Not Found\r\n\r\n');
        return;
    }
    const auth = authorizeMaster(req, parsedUrl);
    if (!auth.ok) {
        socket.end('HTTP/1.1 403 Forbidden\r\n\r\n');
        return;
    }
    const key = req.headers['sec-websocket-key'];
    if (!key) {
        socket.end('HTTP/1.1 400 Bad Request\r\n\r\n');
        return;
    }
    const accept = crypto
        .createHash('sha1')
        .update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11')
        .digest('base64');
    socket.write(
        'HTTP/1.1 101 Switching Protocols\r\n' +
        'Upgrade: websocket\r\n' +
        'Connection: Upgrade\r\n' +
        `Sec-WebSocket-Accept: ${accept}\r\n\r\n`
    );
    wsClients.add(socket);

    daemonRequest('GET', '/internal/status')
        .then((r) => {
            if (!socket.destroyed && r.status === 200) socket.write(wsEncodeFrame(r.raw));
        })
        .catch(() => {});

    let buf = Buffer.alloc(0);
    socket.on('data', (chunk) => {
        buf = Buffer.concat([buf, chunk]);
        while (buf.length >= 2) {
            const opcode = buf[0] & 0x0f;
            const masked = (buf[1] & 0x80) !== 0;
            let len = buf[1] & 0x7f;
            let off = 2;
            if (len === 126) {
                if (buf.length < 4) return;
                len = buf.readUInt16BE(2);
                off = 4;
            } else if (len === 127) {
                if (buf.length < 10) return;
                len = Number(buf.readBigUInt64BE(2));
                off = 10;
            }
            const maskLen = masked ? 4 : 0;
            if (buf.length < off + maskLen + len) return;
            const mask = masked ? buf.subarray(off, off + 4) : null;
            off += maskLen;
            const payload = Buffer.from(buf.subarray(off, off + len));
            buf = buf.subarray(off + len);
            if (masked) {
                for (let i = 0; i < payload.length; ++i) payload[i] ^= mask[i & 3];
            }
            if (opcode === 0x08) {
                socket.end();
                wsClients.delete(socket);
                return;
            }
            if (opcode === 0x09) {
                // Ping -> Pong
                socket.write(Buffer.concat([Buffer.from([0x8a, payload.length]), payload]));
                continue;
            }
            if (opcode === 0x01) {
                try {
                    const cmd = JSON.parse(payload.toString('utf8'));
                    daemonRequest('POST', '/internal/cmd', cmd)
                        .then((r) => {
                            if (r.status === 200) wsBroadcast(r.json);
                            else if (!socket.destroyed) socket.write(wsEncodeFrame(r.raw));
                        })
                        .catch(() => {});
                } catch {
                    if (!socket.destroyed) socket.write(wsEncodeFrame(JSON.stringify({ ok: false, error: 'invalid JSON' })));
                }
            }
        }
    });
    socket.on('close', () => wsClients.delete(socket));
    socket.on('error', () => wsClients.delete(socket));
}

async function handleRequest(req, res) {
    setCorsHeaders(req, res);
    if ((req.method || 'GET').toUpperCase() === 'OPTIONS') {
        res.writeHead(204);
        res.end();
        return;
    }

    const parsedUrl = new URL(req.url || '/', `http://${req.headers.host || 'localhost'}`);
    const p = parsedUrl.pathname;
    const method = (req.method || 'GET').toUpperCase();

    // Unauthenticated health probe (non-sensitive summary)
    if (p === '/player/healthz' || p === '/healthz') {
        const { dir, usingFallback } = resolveMediaDir();
        try {
            const st = await daemonRequest('GET', '/internal/status');
            sendJson(res, 200, {
                ok: true,
                mode: CUR_MODE,
                media_dir: dir,
                using_fallback: usingFallback,
                jack_connected: Boolean(st.json && st.json.jack_connected),
                engine_patched: Boolean(st.json && st.json.engine_patched),
                formats: Array.from(ALLOWED_EXTS),
            });
        } catch {
            sendJson(res, 503, { ok: false, mode: CUR_MODE, media_dir: dir, daemon_ready: false });
        }
        return;
    }

    if (!p.startsWith('/player/')) {
        sendJson(res, 404, { error: 'not found' });
        return;
    }

    const auth = authorizeMaster(req, parsedUrl);
    if (!auth.ok) {
        sendJson(res, 403, { error: auth.reason });
        return;
    }

    if (method === 'GET' && p === '/player/status') {
        try {
            const r = await daemonRequest('GET', '/internal/status');
            const { dir, usingFallback } = resolveMediaDir();
            sendJson(res, r.status, Object.assign({}, r.json, { media_dir: dir, using_fallback: usingFallback }));
        } catch (err) {
            sendJson(res, 503, { ok: false, error: `player daemon unavailable: ${err.message}` });
        }
        return;
    }

    const deckMatch = p.match(/^\/player\/deck\/([ab])\/([a-z-]+)$/i);
    if (method === 'POST' && deckMatch) {
        const deck = deckMatch[1].toLowerCase();
        const rawAction = deckMatch[2].toLowerCase();
        const actionMap = { 'emergency-preload': 'emergency_preload', 'clear-fault': 'clear_fault' };
        const action = actionMap[rawAction] || rawAction;
        let body;
        try {
            body = await readJsonBody(req);
        } catch (err) {
            sendJson(res, 400, { ok: false, error: err.message });
            return;
        }
        if (action === 'load' && body.path && !path.isAbsolute(body.path)) {
            const { dir } = resolveMediaDir();
            const r = resolveInside(dir, body.path);
            if (!r) {
                sendJson(res, 400, { ok: false, error: 'invalid track path' });
                return;
            }
            body.path = r.full;
        }
        if (action === 'emergency_preload') {
            if (!body.path || !path.isAbsolute(body.path)) {
                sendJson(res, 400, { ok: false, error: 'absolute USB track path required' });
                return;
            }
            const topo = await runUsbTopology();
            const warn = Array.isArray(topo.collisions) && topo.collisions.length > 0;
            try {
                const r = await daemonRequest('POST', '/internal/cmd', Object.assign({}, body, { deck, action }));
                sendJson(res, r.status, Object.assign({}, r.json, {
                    usb_topology: topo,
                    shared_controller_warning: warn,
                }));
                if (r.status === 200) wsBroadcast(r.json);
            } catch (err) {
                sendJson(res, 503, { ok: false, error: err.message });
            }
            return;
        }
        try {
            const r = await daemonRequest('POST', '/internal/cmd', Object.assign({}, body, { deck, action }));
            sendJson(res, r.status, r.json);
            if (r.status === 200) wsBroadcast(r.json);
        } catch (err) {
            sendJson(res, 503, { ok: false, error: err.message });
        }
        return;
    }

    if (method === 'GET' && p === '/player/library') {
        sendJson(res, 200, Object.assign({ ok: true }, listLibrary()));
        return;
    }

    const libDel = p.match(/^\/player\/library\/(.+)$/);
    if (method === 'DELETE' && libDel) {
        const name = decodeURIComponent(libDel[1]);
        const { dir } = resolveMediaDir();
        const target = resolveInside(dir, name);
        if (!target || !fs.existsSync(target.full)) {
            sendJson(res, 404, { ok: false, error: 'file not found' });
            return;
        }
        try {
            fs.unlinkSync(target.full);
            sendJson(res, 200, { ok: true, deleted: target.clean });
        } catch (err) {
            sendJson(res, 500, { ok: false, error: err.message });
        }
        return;
    }

    if (method === 'POST' && p === '/player/upload') {
        handleUpload(req, res, parsedUrl);
        return;
    }

    if (method === 'GET' && p === '/player/usb/drives') {
        const topo = await runUsbTopology();
        const drives = listMountedUsbDrives().map((d) => ({
            ...d,
            files: scanAudioFiles(d.mountpoint, 100),
        }));
        sendJson(res, 200, {
            ok: true,
            drives,
            usb_topology: topo,
            shared_controller_warning: Array.isArray(topo.collisions) && topo.collisions.length > 0,
        });
        return;
    }

    if (method === 'POST' && p === '/player/usb/import') {
        let body;
        try {
            body = await readJsonBody(req);
        } catch (err) {
            sendJson(res, 400, { ok: false, error: err.message });
            return;
        }
        const paths = Array.isArray(body.paths) ? body.paths : [];
        if (paths.length === 0) {
            sendJson(res, 400, { ok: false, error: 'paths array required' });
            return;
        }
        const { dir, usingFallback } = resolveMediaDir();
        ensureDir(dir);
        const imported = [];
        const failed = [];
        for (const srcRaw of paths) {
            const src = String(srcRaw || '');
            const ext = path.extname(src).toLowerCase();
            if (!path.isAbsolute(src) || src.includes('..') || !hasAllowedExt(src) || !fs.existsSync(src)) {
                failed.push({ path: src, error: 'invalid or unsupported file' });
                continue;
            }
            const dest = resolveInside(dir, path.basename(src));
            if (!dest) {
                failed.push({ path: src, error: 'invalid destination name' });
                continue;
            }
            const tmp = path.join(dir, `.olms-import-${crypto.randomBytes(6).toString('hex')}.tmp`);
            try {
                fs.copyFileSync(src, tmp);
                fsyncFileAndRename(tmp, dest.full);
                const st = fs.statSync(dest.full);
                imported.push({ name: dest.clean, path: dest.full, size_bytes: st.size });
            } catch (err) {
                try { fs.unlinkSync(tmp); } catch {}
                failed.push({ path: src, error: err.message });
            }
        }
        sendJson(res, 200, {
            ok: true,
            media_dir: dir,
            using_fallback: usingFallback,
            imported,
            failed,
            safe_to_unplug: failed.length === 0,
        });
        return;
    }

    if (method === 'POST' && p === '/player/playlists/sync-key') {
        const r = syncPlaylistsToOlmsKey();
        sendJson(res, r.status, r);
        return;
    }

    if (method === 'GET' && p === '/player/playlists') {
        ensureDir(PLAYLISTS_DIR);
        const list = [];
        for (const ent of fs.readdirSync(PLAYLISTS_DIR, { withFileTypes: true })) {
            if (!ent.isFile() || !ent.name.endsWith('.json')) continue;
            try {
                const raw = JSON.parse(fs.readFileSync(path.join(PLAYLISTS_DIR, ent.name), 'utf8'));
                list.push({
                    name: ent.name.slice(0, -5),
                    track_count: Array.isArray(raw.tracks) ? raw.tracks.length : 0,
                });
            } catch {
                // skip bad manifest
            }
        }
        sendJson(res, 200, { ok: true, playlists: list });
        return;
    }

    const plMatch = p.match(/^\/player\/playlists\/([^/]+)$/);
    if (plMatch) {
        const name = sanitizePlaylistName(decodeURIComponent(plMatch[1]));
        if (!name) {
            sendJson(res, 400, { ok: false, error: 'invalid playlist name' });
            return;
        }
        ensureDir(PLAYLISTS_DIR);
        const jsonPath = path.join(PLAYLISTS_DIR, `${name}.json`);
        const m3uPath = path.join(PLAYLISTS_DIR, `${name}.m3u`);
        if (method === 'GET') {
            if (!fs.existsSync(jsonPath)) {
                sendJson(res, 404, { ok: false, error: 'playlist not found' });
                return;
            }
            sendJson(res, 200, { ok: true, playlist: JSON.parse(fs.readFileSync(jsonPath, 'utf8')) });
            return;
        }
        if (method === 'PUT') {
            let body;
            try {
                body = await readJsonBody(req, MAX_MANIFEST_BYTES);
            } catch (err) {
                sendJson(res, 400, { ok: false, error: err.message });
                return;
            }
            const tracks = Array.isArray(body.tracks) ? body.tracks.map(String) : [];
            const manifest = {
                name,
                mode: body.mode === 'continuous' ? 'continuous' : 'single_cue',
                loop: Boolean(body.loop),
                crossfade_ms: Math.max(0, Math.min(10000, Number(body.crossfade_ms || 0))),
                tracks,
                updated_at: new Date().toISOString(),
            };
            const tmpJ = `${jsonPath}.tmp`;
            fs.writeFileSync(tmpJ, JSON.stringify(manifest, null, 2), 'utf8');
            fsyncFileAndRename(tmpJ, jsonPath);
            const tmpM = `${m3uPath}.tmp`;
            fs.writeFileSync(tmpM, '#EXTM3U\n' + tracks.join('\n') + '\n', 'utf8');
            fsyncFileAndRename(tmpM, m3uPath);
            sendJson(res, 200, { ok: true, playlist: manifest });
            return;
        }
        if (method === 'DELETE') {
            try { if (fs.existsSync(jsonPath)) fs.unlinkSync(jsonPath); } catch {}
            try { if (fs.existsSync(m3uPath)) fs.unlinkSync(m3uPath); } catch {}
            sendJson(res, 200, { ok: true, deleted: name });
            return;
        }
    }

    sendJson(res, 404, { error: 'not found' });
}

function startDaemon() {
    if (shuttingDown) return;
    if (!fs.existsSync(DAEMON_BIN)) {
        console.error(`[olms-player-bridge] Daemon binary not found: ${DAEMON_BIN}`);
        return;
    }
    daemon = spawn(DAEMON_BIN, [], {
        stdio: 'inherit',
        env: { ...process.env, OLMS_PLAYER_INTERNAL_PORT: String(INTERNAL_PORT) },
    });
    daemon.on('exit', (code, signal) => {
        daemon = null;
        if (!shuttingDown) {
            console.error(`[olms-player-bridge] Daemon exited (code=${code}, signal=${signal}); restarting in 2 s`);
            restartTimer = setTimeout(startDaemon, 2000);
        }
    });
}

function startWsTelemetryPoll() {
    pollTimer = setInterval(async () => {
        if (wsClients.size === 0) return;
        try {
            const r = await daemonRequest('GET', '/internal/status');
            if (r.status !== 200) return;
            const d = r.json && r.json.decks;
            const active = d && (
                (d.a && (d.a.state === 'playing' || d.a.state === 'fading')) ||
                (d.b && (d.b.state === 'playing' || d.b.state === 'fading'))
            );
            if (active || r.raw !== lastStatusJson) {
                lastStatusJson = r.raw;
                wsBroadcast(r.json);
            }
        } catch {
            // daemon restarting
        }
    }, 200);
}

loadAuth();
startDaemon();
startWsTelemetryPoll();

const server = http.createServer(handleRequest);
server.on('upgrade', handleWsUpgrade);
server.listen(HTTP_PORT, BIND_HOST, () => {
    console.log(`[olms-player-bridge] HTTP/WS listening on ${BIND_HOST}:${HTTP_PORT} (master-only /player/*)`);
});

function shutdown() {
    if (shuttingDown) return;
    shuttingDown = true;
    if (restartTimer) clearTimeout(restartTimer);
    if (pollTimer) clearInterval(pollTimer);
    for (const sock of wsClients) { try { sock.destroy(); } catch {} }
    try { server.close(); } catch {}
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

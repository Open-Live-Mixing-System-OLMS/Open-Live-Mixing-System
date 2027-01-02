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

// OLMS Core v2.0 — Open Stage Control preload HTTP bridge & bind guard (P2-05 2B).
// - Preserves net.Server.prototype.listen host restriction when OLMS_WEBUI_BIND_HOST
//   is non-wildcard (--local / --test / --virtual).
// - Hooks http.createServer to serve same-origin /olms-sponsors/* endpoints
//   directly on Open Stage Control's HTTP listener (:8080, proxied on HTTPS :8443).
// - Injects <script defer src="/olms-sponsors/skin-loader.js"></script> into
//   HTML responses for GET / and GET /index.html.
// - Zero shell execution, strict path-traversal protection, SHOW MODE & master gates.

"use strict";

const http = require("node:http");
const net = require("node:net");
const fs = require("node:fs");
const path = require("node:path");
const { execFile } = require("node:child_process");

const targetHost = (process.env.OLMS_WEBUI_BIND_HOST || "").trim();
const targetPort = Number(process.env.OLMS_WEBUI_PORT || "8080");

const SPONSOR_PACK_DIR = process.env.OLMS_SPONSOR_PACK_DIR || "/var/lib/olms/sponsor-pack";
const STATUS_FILE = process.env.OLMS_STATUS_FILE || "/run/olms/status.json";
const HW_PROFILE_FILE = process.env.OLMS_HW_PROFILE_FILE || "/etc/olms/hardware-profile.json";
const AUTH_FILE = process.env.OLMS_AUTH_FILE || "/etc/olms/auth.json";
const WEBUI_DIR = process.env.OLMS_WEBUI_DIR || (
    fs.existsSync("/usr/share/olms/webui")
        ? "/usr/share/olms/webui"
        : path.resolve(__dirname, "../../webui")
);
const TOOLS_DIR = process.env.OLMS_TOOLS_DIR || (
    fs.existsSync("/usr/share/olms/tools")
        ? "/usr/share/olms/tools"
        : path.resolve(__dirname, "../../tools")
);

const MAX_SKIN_BODY_BYTES = 4096;
const MAX_UPLOAD_BYTES = 25 * 1024 * 1024;
const SKIN_LOADER_TAG = '<script defer src="/olms-sponsors/skin-loader.js"></script>';

const MIME_MAP = {
    ".jpeg": "image/jpeg",
    ".jpg": "image/jpeg",
    ".png": "image/png",
    ".svg": "image/svg+xml",
    ".webp": "image/webp",
    ".gif": "image/gif",
    ".css": "text/css; charset=utf-8",
    ".js": "application/javascript; charset=utf-8",
    ".json": "application/json; charset=utf-8",
    ".html": "text/html; charset=utf-8",
    ".md": "text/plain; charset=utf-8",
    ".txt": "text/plain; charset=utf-8",
};

// 1. Bind-host guard (supersedes webui-bind-guard.cjs cleanly)
if (targetHost && targetHost !== "0.0.0.0" && targetHost !== "::") {
    const origListen = net.Server.prototype.listen;
    net.Server.prototype.listen = function olmsBoundListen(...args) {
        if (args.length > 0) {
            const first = args[0];
            if ((typeof first === "number" && first === targetPort) ||
                (typeof first === "string" && Number(first) === targetPort)) {
                if (typeof args[1] === "string") {
                    args[1] = targetHost;
                } else {
                    args.splice(1, 0, targetHost);
                }
            } else if (
                first &&
                typeof first === "object" &&
                Number(first.port) === targetPort &&
                !first.host
            ) {
                args[0] = Object.assign({}, first, { host: targetHost });
            }
        }
        return origListen.apply(this, args);
    };
}

let cachedAuth = { mtimeMs: -1, usersByToken: new Map() };

function readJsonSafe(filePath) {
    try {
        return JSON.parse(fs.readFileSync(filePath, "utf8"));
    } catch (_) {
        return null;
    }
}

function getStatusData() {
    const st = readJsonSafe(STATUS_FILE);
    return (st && typeof st === "object") ? st : {};
}

function isShowModeActive() {
    const st = getStatusData();
    return String(st.op_state || "").toLowerCase() === "show" && Boolean(st.ready);
}

function loadAuthTokens() {
    try {
        const stat = fs.statSync(AUTH_FILE);
        if (stat.mtimeMs === cachedAuth.mtimeMs) {
            return cachedAuth.usersByToken;
        }
        const raw = JSON.parse(fs.readFileSync(AUTH_FILE, "utf8"));
        const map = new Map();
        const users = (raw && typeof raw.users === "object" && raw.users) ? raw.users : {};
        for (const [name, info] of Object.entries(users)) {
            if (info && typeof info.token === "string" && info.token.length > 0) {
                map.set(info.token, {
                    name,
                    role: String(info.role || "musician").toLowerCase(),
                });
            }
        }
        cachedAuth = { mtimeMs: stat.mtimeMs, usersByToken: map };
    } catch (_) {
        // Keep previous map on transient read errors
    }
    return cachedAuth.usersByToken;
}

function isLoopback(addr) {
    return addr === "127.0.0.1" || addr === "::1" || addr === "::ffff:127.0.0.1";
}

function extractToken(req) {
    const hdr = req.headers["x-olms-token"];
    if (typeof hdr === "string" && hdr.trim()) return hdr.trim();
    const auth = req.headers["authorization"];
    if (typeof auth === "string") {
        const m = auth.match(/^Bearer\s+(.+)$/i);
        if (m && m[1].trim()) return m[1].trim();
    }
    return "";
}

function isMasterRequest(req) {
    const st = getStatusData();
    const mode = String(st.mode || "idle").toLowerCase();
    const remote = (req.socket && req.socket.remoteAddress) || "";
    if (isLoopback(remote) && mode !== "prod") {
        return true;
    }
    const token = extractToken(req);
    if (!token) return false;
    const map = loadAuthTokens();
    const user = map.get(token);
    return Boolean(user && user.role === "master");
}

function sendJson(res, statusCode, obj) {
    const body = Buffer.from(JSON.stringify(obj), "utf8");
    res.writeHead(statusCode, {
        "Content-Type": "application/json; charset=utf-8",
        "Content-Length": body.length,
        "Cache-Control": "no-store",
    });
    res.end(body);
}

function sendText(res, statusCode, text, contentType) {
    const body = Buffer.from(text, "utf8");
    res.writeHead(statusCode, {
        "Content-Type": contentType || "text/plain; charset=utf-8",
        "Content-Length": body.length,
        "Cache-Control": "no-store",
    });
    res.end(body);
}

function readBodyLimited(req, maxBytes) {
    return new Promise((resolve, reject) => {
        const chunks = [];
        let total = 0;
        let aborted = false;
        req.on("data", (chunk) => {
            if (aborted) return;
            total += chunk.length;
            if (total > maxBytes) {
                aborted = true;
                const err = new Error("Payload too large");
                err.code = "PAYLOAD_TOO_LARGE";
                reject(err);
                req.destroy();
                return;
            }
            chunks.push(chunk);
        });
        req.on("end", () => {
            if (!aborted) resolve(Buffer.concat(chunks));
        });
        req.on("error", (err) => {
            if (!aborted) reject(err);
        });
    });
}

function readManifest() {
    const manifestPath = path.join(SPONSOR_PACK_DIR, "current", "manifest.json");
    const m = readJsonSafe(manifestPath);
    if (!m || typeof m !== "object" || !Array.isArray(m.sponsors)) {
        return null;
    }
    return m;
}

function readActiveSkin() {
    const skinPath = path.join(SPONSOR_PACK_DIR, "active-skin.json");
    const s = readJsonSafe(skinPath);
    if (!s || typeof s !== "object" || typeof s.slug !== "string") {
        return { slug: "default", brand_label: "OLMS Default", raw_css: null };
    }
    return s;
}

function writeActiveSkinAtomic(data) {
    fs.mkdirSync(SPONSOR_PACK_DIR, { recursive: true });
    const target = path.join(SPONSOR_PACK_DIR, "active-skin.json");
    const tmp = path.join(SPONSOR_PACK_DIR, `.active-skin.tmp-${process.pid}-${Date.now()}`);
    fs.writeFileSync(tmp, JSON.stringify(data, null, 2) + "\n", { encoding: "utf8", mode: 0o644 });
    fs.renameSync(tmp, target);
}

function resolveCurrentSkinInfo(manifest) {
    const active = readActiveSkin();
    if (!active.slug || active.slug === "default" || !manifest) {
        return {
            active_skin: "default",
            brand_label: "OLMS Default",
            active_css_url: null,
        };
    }
    const found = manifest.sponsors.find((sp) => sp && sp.slug === active.slug && sp.skin && sp.skin.raw_css);
    if (!found) {
        return {
            active_skin: "default",
            brand_label: "OLMS Default",
            active_css_url: null,
        };
    }
    const ver = encodeURIComponent(String(manifest.pack_version || "1"));
    return {
        active_skin: found.slug,
        brand_label: found.skin.brand_label || `Skin powered by ${found.name}`,
        active_css_url: `/olms-sponsors/assets/${found.skin.raw_css}?v=${ver}`,
    };
}

function serveStaticFile(res, filePath, contentType, cacheControl) {
    fs.readFile(filePath, (err, data) => {
        if (err) {
            sendText(res, 404, "Not Found\n");
            return;
        }
        res.writeHead(200, {
            "Content-Type": contentType,
            "Content-Length": data.length,
            "Cache-Control": cacheControl || "no-store",
            "X-Content-Type-Options": "nosniff",
        });
        res.end(data);
    });
}

function runSponsorTool(args, timeoutMs) {
    const script = path.join(TOOLS_DIR, "olms-sponsor-pack.py");
    return new Promise((resolve) => {
        execFile("python3", [script, ...args], { timeout: timeoutMs || 25000, maxBuffer: 2 * 1024 * 1024 }, (err, stdout, stderr) => {
            let parsed = null;
            const outText = String(stdout || "").trim();
            if (outText) {
                try {
                    parsed = JSON.parse(outText);
                } catch (_) {
                    parsed = null;
                }
            }
            resolve({ err, stdout: outText, stderr: String(stderr || "").trim(), json: parsed });
        });
    });
}

function handleSponsorRoute(req, res, pathname) {
    const method = (req.method || "GET").toUpperCase();

    if (method === "GET" && pathname === "/olms-sponsors/manifest.json") {
        const manifest = readManifest();
        if (!manifest) {
            sendJson(res, 200, {
                installed: false,
                schema_version: 1,
                pack_version: null,
                sponsors: [],
                empty_slot_cta: null,
            });
            return;
        }
        sendJson(res, 200, Object.assign({ installed: true }, manifest));
        return;
    }

    if (method === "GET" && pathname === "/olms-sponsors/app.html") {
        serveStaticFile(res, path.join(WEBUI_DIR, "sponsors-app.html"), "text/html; charset=utf-8", "no-store");
        return;
    }

    if (method === "GET" && pathname === "/olms-sponsors/skin-loader.js") {
        serveStaticFile(res, path.join(WEBUI_DIR, "skin-loader.js"), "application/javascript; charset=utf-8", "no-store");
        return;
    }

    if (method === "GET" && pathname === "/olms-sponsors/status") {
        const manifest = readManifest();
        const st = getStatusData();
        const hw = readJsonSafe(HW_PROFILE_FILE) || {};
        const skinInfo = resolveCurrentSkinInfo(manifest);
        const sponsors = manifest ? manifest.sponsors : [];
        const skinCount = sponsors.filter((s) => s && s.skin && s.skin.raw_css).length;
        const tierInputs = Number(hw.tier || hw.inputs || 0) || null;
        const bufferCfg = (hw && typeof hw.buffer === "string" && hw.buffer.trim()) ? hw.buffer.trim() : null;
        sendJson(res, 200, {
            installed: Boolean(manifest),
            pack_version: manifest ? manifest.pack_version : null,
            generated_at: manifest ? manifest.generated_at : null,
            sponsor_count: sponsors.length,
            skin_count: skinCount,
            op_state: String(st.op_state || "show").toLowerCase(),
            mode: String(st.mode || "idle").toLowerCase(),
            show_mode_locked: isShowModeActive(),
            is_master: isMasterRequest(req),
            engine_ready: Boolean(st.ready),
            engine_phase: String(st.phase || "idle"),
            engine_message: String(st.message || ""),
            tier_inputs: tierInputs,
            buffer_cfg: bufferCfg,
            active_skin: skinInfo.active_skin,
            brand_label: skinInfo.brand_label,
            active_css_url: skinInfo.active_css_url,
        });
        return;
    }

    if (method === "GET" && pathname.startsWith("/olms-sponsors/assets/")) {
        let relRaw = pathname.slice("/olms-sponsors/assets/".length);
        let rel;
        try {
            rel = decodeURIComponent(relRaw);
        } catch (_) {
            sendText(res, 400, "Bad Request\n");
            return;
        }
        if (!rel || rel.includes("\0") || rel.includes("\\") || rel.startsWith("/")) {
            sendText(res, 400, "Bad Request\n");
            return;
        }
        const parts = rel.split("/");
        if (parts.some((p) => p === "" || p === "." || p === "..")) {
            sendText(res, 403, "Forbidden\n");
            return;
        }
        const currentLink = path.join(SPONSOR_PACK_DIR, "current");
        let realCurrent;
        try {
            realCurrent = fs.realpathSync(currentLink);
        } catch (_) {
            sendText(res, 404, "Sponsor pack not installed\n");
            return;
        }
        const candidate = path.resolve(realCurrent, rel);
        if (!candidate.startsWith(realCurrent + path.sep)) {
            sendText(res, 403, "Forbidden\n");
            return;
        }
        let realTarget;
        try {
            realTarget = fs.realpathSync(candidate);
        } catch (_) {
            sendText(res, 404, "Not Found\n");
            return;
        }
        if (!realTarget.startsWith(realCurrent + path.sep)) {
            sendText(res, 403, "Forbidden\n");
            return;
        }
        const base = path.basename(realTarget);
        const ext = path.extname(realTarget).toLowerCase();
        const contentType = MIME_MAP[ext] || (base === "NOTICE" ? "text/plain; charset=utf-8" : "application/octet-stream");
        serveStaticFile(res, realTarget, contentType, "public, max-age=300");
        return;
    }

    if (method === "POST" && pathname === "/olms-sponsors/skin") {
        readBodyLimited(req, MAX_SKIN_BODY_BYTES).then((buf) => {
            let payload;
            try {
                payload = JSON.parse(buf.toString("utf8") || "{}");
            } catch (_) {
                sendJson(res, 400, { status: "error", error: "Invalid JSON body." });
                return;
            }
            const slug = String(payload.slug || "default").trim().toLowerCase();
            const manifest = readManifest();
            if (slug === "default") {
                const saved = {
                    slug: "default",
                    brand_label: "OLMS Default",
                    raw_css: null,
                    updated_at: new Date().toISOString(),
                };
                writeActiveSkinAtomic(saved);
                sendJson(res, 200, {
                    status: "ok",
                    active_skin: "default",
                    brand_label: "OLMS Default",
                    active_css_url: null,
                });
                return;
            }
            const found = manifest && manifest.sponsors.find((sp) => sp && sp.slug === slug && sp.skin && sp.skin.raw_css);
            if (!found) {
                sendJson(res, 404, { status: "error", error: `Unknown or unavailable skin: ${slug}` });
                return;
            }
            const saved = {
                slug: found.slug,
                brand_label: found.skin.brand_label || `Skin powered by ${found.name}`,
                raw_css: found.skin.raw_css,
                updated_at: new Date().toISOString(),
            };
            writeActiveSkinAtomic(saved);
            const ver = encodeURIComponent(String(manifest.pack_version || "1"));
            sendJson(res, 200, {
                status: "ok",
                active_skin: saved.slug,
                brand_label: saved.brand_label,
                active_css_url: `/olms-sponsors/assets/${saved.raw_css}?v=${ver}`,
            });
        }).catch((err) => {
            if (err && err.code === "PAYLOAD_TOO_LARGE") {
                sendJson(res, 413, { status: "error", error: "Request body too large." });
            } else {
                sendJson(res, 400, { status: "error", error: "Failed to read request body." });
            }
        });
        return;
    }

    if (method === "POST" && pathname === "/olms-sponsors/sync") {
        if (!isMasterRequest(req)) {
            sendJson(res, 403, { status: "error", error: "Master access required." });
            return;
        }
        if (isShowModeActive()) {
            sendJson(res, 403, { status: "error", error: "Sponsor pack updates are locked during live SHOW MODE." });
            return;
        }
        runSponsorTool([
            "sync",
            "--root", SPONSOR_PACK_DIR,
            "--status-file", STATUS_FILE,
            "--timeout", "6",
            "--json",
        ], 25000).then((r) => {
            if (r.json) {
                const code = r.err ? 500 : 200;
                sendJson(res, code, r.json);
            } else {
                sendJson(res, 500, { status: "error", error: r.stderr || (r.err && r.err.message) || "Sync failed." });
            }
        });
        return;
    }

    if (method === "POST" && pathname === "/olms-sponsors/upload") {
        if (!isMasterRequest(req)) {
            sendJson(res, 403, { status: "error", error: "Master access required." });
            return;
        }
        if (isShowModeActive()) {
            sendJson(res, 403, { status: "error", error: "Sponsor pack uploads are locked during live SHOW MODE." });
            return;
        }
        readBodyLimited(req, MAX_UPLOAD_BYTES).then((buf) => {
            if (!buf || buf.length === 0) {
                sendJson(res, 400, { status: "error", error: "Empty upload payload." });
                return;
            }
            const tmpFile = `/tmp/olms-sp-upload-${process.pid}-${Date.now()}.tar.gz`;
            try {
                fs.writeFileSync(tmpFile, buf, { mode: 0o600 });
            } catch (err) {
                sendJson(res, 500, { status: "error", error: "Failed to stage uploaded archive." });
                return;
            }
            runSponsorTool([
                "install",
                tmpFile,
                "--root", SPONSOR_PACK_DIR,
                "--status-file", STATUS_FILE,
                "--json",
            ], 25000).then((r) => {
                if (r.json) {
                    sendJson(res, r.err ? 422 : 200, r.json);
                } else {
                    sendJson(res, r.err ? 422 : 500, {
                        status: "error",
                        error: r.stderr || (r.err && r.err.message) || "Invalid sponsor pack archive.",
                    });
                }
            }).finally(() => {
                try {
                    fs.unlinkSync(tmpFile);
                } catch (_) {
                    // ignore cleanup race
                }
            });
        }).catch((err) => {
            if (err && err.code === "PAYLOAD_TOO_LARGE") {
                sendJson(res, 413, { status: "error", error: "Archive exceeds 25 MB limit." });
            } else {
                sendJson(res, 400, { status: "error", error: "Upload interrupted." });
            }
        });
        return;
    }

    sendJson(res, 404, { status: "error", error: "Unknown sponsor endpoint." });
}

function wrapHtmlInjection(res) {
    const origWriteHead = res.writeHead;
    const origSetHeader = res.setHeader;
    const origWrite = res.write;
    const origEnd = res.end;

    let statusCode = 200;
    let statusMessage;
    let capturedHeaders = null;
    let shouldInject = null;
    const bufferedChunks = [];

    function isHtmlCandidate(hdrObj) {
        let ct = "";
        let ce = "";
        if (hdrObj) {
            for (const [k, v] of Object.entries(hdrObj)) {
                const lk = k.toLowerCase();
                if (lk === "content-type") ct = String(v || "");
                if (lk === "content-encoding") ce = String(v || "");
            }
        }
        if (!ct) ct = String(res.getHeader("content-type") || "");
        if (!ce) ce = String(res.getHeader("content-encoding") || "");
        return (!ct || ct.toLowerCase().includes("text/html")) && !ce;
    }

    res.setHeader = function (name, value) {
        if (String(name).toLowerCase() === "content-length" && shouldInject === true) {
            return res;
        }
        return origSetHeader.call(res, name, value);
    };

    res.writeHead = function (code, reasonOrHeaders, maybeHeaders) {
        statusCode = code;
        if (typeof reasonOrHeaders === "string") {
            statusMessage = reasonOrHeaders;
            capturedHeaders = maybeHeaders ? Object.assign({}, maybeHeaders) : {};
        } else {
            capturedHeaders = reasonOrHeaders ? Object.assign({}, reasonOrHeaders) : {};
        }
        shouldInject = (code === 200) && isHtmlCandidate(capturedHeaders);
        if (!shouldInject) {
            return origWriteHead.apply(res, arguments);
        }
        return res;
    };

    res.write = function (chunk, encoding, cb) {
        if (shouldInject === null) {
            shouldInject = (res.statusCode === 200) && isHtmlCandidate(null);
        }
        if (shouldInject) {
            bufferedChunks.push(Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk, encoding || "utf8"));
            if (typeof cb === "function") cb();
            return true;
        }
        return origWrite.apply(res, arguments);
    };

    res.end = function (chunk, encoding, cb) {
        if (shouldInject === null) {
            shouldInject = (res.statusCode === 200) && isHtmlCandidate(null);
        }
        if (!shouldInject) {
            return origEnd.apply(res, arguments);
        }
        if (chunk !== undefined && chunk !== null && typeof chunk !== "function") {
            bufferedChunks.push(Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk, encoding || "utf8"));
        }
        let html = Buffer.concat(bufferedChunks).toString("utf8");
        if (/<\/body>/i.test(html) && !html.includes("/olms-sponsors/skin-loader.js")) {
            if (/<\/body>/i.test(html)) {
                html = html.replace(/<\/body>/i, `${SKIN_LOADER_TAG}\n</body>`);
            } else {
                html += `\n${SKIN_LOADER_TAG}\n`;
            }
        }
        const outBuf = Buffer.from(html, "utf8");
        const finalHeaders = Object.assign({}, capturedHeaders || {});
        for (const k of Object.keys(finalHeaders)) {
            if (k.toLowerCase() === "content-length") delete finalHeaders[k];
        }
        finalHeaders["Content-Length"] = outBuf.length;
        try {
            res.removeHeader("Content-Length");
        } catch (_) {
            // ignore
        }
        if (statusMessage !== undefined) {
            origWriteHead.call(res, statusCode, statusMessage, finalHeaders);
        } else {
            origWriteHead.call(res, statusCode, finalHeaders);
        }
        const doneCb = typeof chunk === "function" ? chunk : (typeof encoding === "function" ? encoding : cb);
        return origEnd.call(res, outBuf, doneCb);
    };
}

const PLAYER_HTTP_PORT = Number(process.env.OLMS_PLAYER_HTTP_PORT || "8082");

function proxyPlayerHttp(req, res) {
    const clientIp = (req.socket && req.socket.remoteAddress) || "";
    const headers = Object.assign({}, req.headers, {
        host: `127.0.0.1:${PLAYER_HTTP_PORT}`,
        "x-olms-proxied": "webui",
        "x-olms-client-ip": clientIp,
    });
    const upstream = http.request({
        hostname: "127.0.0.1",
        port: PLAYER_HTTP_PORT,
        path: req.url || "/player/status",
        method: req.method || "GET",
        headers,
    }, (upRes) => {
        res.writeHead(upRes.statusCode || 502, upRes.headers);
        upRes.pipe(res);
    });
    upstream.on("error", () => {
        if (!res.headersSent) sendJson(res, 503, { ok: false, error: "player service unavailable" });
    });
    req.pipe(upstream);
}

function proxyPlayerUpgrade(req, clientSocket, head) {
    const clientIp = (req.socket && req.socket.remoteAddress) || "";
    const up = net.connect(PLAYER_HTTP_PORT, "127.0.0.1", () => {
        const lines = [`${req.method} ${req.url} HTTP/${req.httpVersion}`];
        for (let i = 0; i < req.rawHeaders.length; i += 2) {
            const k = req.rawHeaders[i];
            const v = req.rawHeaders[i + 1];
            if (k.toLowerCase() === "host") lines.push(`Host: 127.0.0.1:${PLAYER_HTTP_PORT}`);
            else lines.push(`${k}: ${v}`);
        }
        lines.push("X-OLMS-Proxied: webui", `X-OLMS-Client-Ip: ${clientIp}`, "", "");
        up.write(lines.join("\r\n"));
        if (head && head.length) up.write(head);
        up.pipe(clientSocket);
        clientSocket.pipe(up);
    });
    const cleanup = () => {
        if (!clientSocket.destroyed) clientSocket.destroy();
        if (!up.destroyed) up.destroy();
    };
    up.on("error", cleanup);
    clientSocket.on("error", cleanup);
}

// 2. Hook http.createServer to mount /olms-sponsors/* on Open Stage Control's HTTP server
const origCreateServer = http.createServer;
http.createServer = function olmsPatchedCreateServer(...args) {
    let options = null;
    let listener = null;
    if (typeof args[0] === "function") {
        listener = args[0];
    } else if (args[0] && typeof args[0] === "object") {
        options = args[0];
        if (typeof args[1] === "function") listener = args[1];
    }

    const wrappedListener = listener
        ? function olmsHttpDispatcher(req, res) {
            const rawUrl = String(req.url || "/");
            const qIdx = rawUrl.indexOf("?");
            const pathname = qIdx >= 0 ? rawUrl.slice(0, qIdx) : rawUrl;
            if (pathname.startsWith("/olms-sponsors/")) {
                handleSponsorRoute(req, res, pathname);
                return;
            }
            if (pathname.startsWith("/player/")) {
                proxyPlayerHttp(req, res);
                return;
            }
            if ((req.method || "GET").toUpperCase() === "GET" && (pathname === "/" || pathname === "/index.html")) {
                wrapHtmlInjection(res);
            }
            return listener.call(this, req, res);
        }
        : undefined;

    const srv = (options && wrappedListener)
        ? origCreateServer.call(http, options, wrappedListener)
        : (wrappedListener ? origCreateServer.call(http, wrappedListener) : origCreateServer.apply(http, args));
    const origEmit = srv.emit;
    srv.emit = function (event, ...evArgs) {
        if (event === "upgrade" && evArgs[0] && String(evArgs[0].url || "").startsWith("/player/")) {
            proxyPlayerUpgrade(evArgs[0], evArgs[1], evArgs[2]);
            return true;
        }
        return origEmit.call(this, event, ...evArgs);
    };
    return srv;
};

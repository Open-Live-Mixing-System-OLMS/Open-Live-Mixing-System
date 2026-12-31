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
//
// OLMS live Founding Angels skin loader (P2-05 2B).
// Runs in the top-level Open Stage Control document so swapping a raw
// <slug>.css color skin updates the entire console instantaneously with
// zero reload and zero OSC/audio interruption.

(function () {
    "use strict";

    const LINK_ID = "olms-active-skin-css";
    const STORAGE_KEY = "olms_active_skin";
    const SPLASH_ID = "olms-startup-splash-overlay";
    const SPLASH_SESSION_KEY = "olms_splash_dismissed";

    function mountStartupSplash(force) {
        if (!document.body) return;
        if (!force) {
            try {
                if (window.sessionStorage.getItem(SPLASH_SESSION_KEY) === "1") return;
            } catch (_) {}
        }
        if (document.getElementById(SPLASH_ID)) return;
        const overlay = document.createElement("div");
        overlay.id = SPLASH_ID;
        overlay.style.cssText = [
            "position:fixed",
            "inset:0",
            "z-index:99999",
            "background:var(--olms-bg,#0f141c)",
            "opacity:1",
            "transition:opacity 0.22s ease",
        ].join(";");
        const frame = document.createElement("iframe");
        frame.src = "/olms-sponsors/app.html?mode=splash";
        frame.title = "OLMS Startup Splash";
        frame.style.cssText = "width:100%;height:100%;border:0;display:block;";
        overlay.appendChild(frame);
        document.body.appendChild(overlay);
    }

    function dismissStartupSplash() {
        try {
            window.sessionStorage.setItem(SPLASH_SESSION_KEY, "1");
        } catch (_) {}
        const overlay = document.getElementById(SPLASH_ID);
        if (!overlay) return;
        overlay.style.opacity = "0";
        setTimeout(() => {
            if (overlay.parentNode) overlay.parentNode.removeChild(overlay);
        }, 220);
    }

    function applyOlmsSkin(slug, cssUrl, brandLabel) {
        const cleanSlug = (typeof slug === "string" && slug.trim()) ? slug.trim().toLowerCase() : "default";
        const root = document.documentElement;
        const body = document.body;
        let link = document.getElementById(LINK_ID);

        if (cleanSlug === "default" || !cssUrl) {
            if (link && link.parentNode) {
                link.parentNode.removeChild(link);
            }
            root.removeAttribute("data-olms-skin");
            if (body) body.removeAttribute("data-olms-skin");
        } else {
            if (!link) {
                link = document.createElement("link");
                link.id = LINK_ID;
                link.rel = "stylesheet";
                link.type = "text/css";
                document.head.appendChild(link);
            }
            if (link.getAttribute("href") !== cssUrl) {
                link.setAttribute("href", cssUrl);
            }
            root.setAttribute("data-olms-skin", cleanSlug);
            if (body) body.setAttribute("data-olms-skin", cleanSlug);
        }

        try {
            window.localStorage.setItem(STORAGE_KEY, JSON.stringify({
                slug: cleanSlug,
                cssUrl: cssUrl || null,
                brandLabel: brandLabel || "OLMS Default",
            }));
        } catch (_) {
            // ignore storage errors
        }
    }

    function getAuthToken() {
        try {
            const raw = window.localStorage.getItem("olms_auth_session");
            if (!raw) return "";
            const parsed = JSON.parse(raw);
            return (parsed && typeof parsed.token === "string") ? parsed.token : "";
        } catch (_) {
            return "";
        }
    }

    // Expose narrow helpers for same-origin /olms-sponsors/app.html iframe
    window.__olmsApplySkin = applyOlmsSkin;
    window.__olmsGetAuthToken = getAuthToken;

    // Instant paint from local cache while reconciling with server
    try {
        const cached = window.localStorage.getItem(STORAGE_KEY);
        if (cached) {
            const parsed = JSON.parse(cached);
            if (parsed && parsed.slug && parsed.slug !== "default" && parsed.cssUrl) {
                applyOlmsSkin(parsed.slug, parsed.cssUrl, parsed.brandLabel);
            }
        }
    } catch (_) {
        // ignore cache errors
    }

    // Reconcile with authoritative server state
    function syncFromServer() {
        fetch("/olms-sponsors/status", { cache: "no-store" })
            .then((r) => (r.ok ? r.json() : null))
            .then((st) => {
                if (!st) return;
                applyOlmsSkin(st.active_skin || "default", st.active_css_url || null, st.brand_label || "OLMS Default");
            })
            .catch(() => {
                // Keep cached skin when unreachable
            });
    }

    window.addEventListener("message", (ev) => {
        if (ev.origin !== window.location.origin) return;
        const data = ev.data;
        if (!data || typeof data !== "object") return;
        if (data.type === "olms-apply-skin") {
            applyOlmsSkin(data.slug || "default", data.cssUrl || null, data.brandLabel || "OLMS Default");
        } else if (data.type === "olms-dismiss-splash") {
            dismissStartupSplash();
        } else if (data.type === "olms-open-splash") {
            mountStartupSplash(true);
        }
    });

    function boot() {
        syncFromServer();
        mountStartupSplash(false);
    }

    if (document.readyState === "loading") {
        document.addEventListener("DOMContentLoaded", boot);
    } else {
        boot();
    }
})();

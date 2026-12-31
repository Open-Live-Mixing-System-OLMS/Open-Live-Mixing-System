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
// OLMS Founding Angels sponsor pack & active skin mtime watcher (P2-05 2B).
// Emits /olms/sponsor/{active_skin,brand_badge,pack_version} to UI clients.

"use strict";

function createSponsorBridge(opts) {
    const fs = opts.fs;
    const path = opts.path;
    const sponsorPackDir = opts.sponsorPackDir || "/var/lib/olms/sponsor-pack";
    const emitUI = opts.emitUI || function () {};

    const manifestPath = path.join(sponsorPackDir, "current", "manifest.json");
    const activeSkinPath = path.join(sponsorPackDir, "active-skin.json");

    let manifestMtime = -1;
    let skinMtime = -1;

    let cachedVersion = "-";
    let cachedSkin = "default";
    let cachedBadge = "OLMS Default";

    function getMtime(p) {
        try {
            return fs.statSync(p).mtimeMs;
        } catch (_) {
            return 0;
        }
    }

    function readJsonSafe(p) {
        try {
            return JSON.parse(fs.readFileSync(p, "utf8"));
        } catch (_) {
            return null;
        }
    }

    function pushAll() {
        emitUI("/olms/sponsor/active_skin", cachedSkin);
        emitUI("/olms/sponsor/brand_badge", cachedBadge);
        emitUI("/olms/sponsor/pack_version", cachedVersion);
    }

    function poll(force) {
        const mm = getMtime(manifestPath);
        const sm = getMtime(activeSkinPath);
        let changed = Boolean(force);

        if (force || mm !== manifestMtime) {
            manifestMtime = mm;
            const m = mm ? readJsonSafe(manifestPath) : null;
            cachedVersion = (m && m.pack_version) ? String(m.pack_version) : "-";
            changed = true;
        }

        if (force || sm !== skinMtime) {
            skinMtime = sm;
            const s = sm ? readJsonSafe(activeSkinPath) : null;
            if (s && typeof s.slug === "string" && s.slug && s.slug !== "default") {
                cachedSkin = s.slug;
                cachedBadge = (typeof s.brand_label === "string" && s.brand_label)
                    ? s.brand_label
                    : `Skin powered by ${s.slug}`;
            } else {
                cachedSkin = "default";
                cachedBadge = "OLMS Default";
            }
            changed = true;
        }

        if (changed) pushAll();
    }

    return {
        poll,
        pushAll,
        getState: () => ({
            activeSkin: cachedSkin,
            brandBadge: cachedBadge,
            packVersion: cachedVersion,
        }),
    };
}

module.exports = { createSponsorBridge };

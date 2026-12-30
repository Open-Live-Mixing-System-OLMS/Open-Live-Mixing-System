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

// Restricts Open Stage Control HTTP server bind address when OLMS_WEBUI_BIND_HOST
// is set to a non-wildcard host (e.g. 127.0.0.1 for --local / --test / --virtual),
// since Open Stage Control v1.31.x calls server.listen(port) without a --host flag.

"use strict";

const net = require("net");

const targetHost = (process.env.OLMS_WEBUI_BIND_HOST || "").trim();
const targetPort = Number(process.env.OLMS_WEBUI_PORT || "8080");

if (targetHost && targetHost !== "0.0.0.0" && targetHost !== "::") {
    const origListen = net.Server.prototype.listen;
    net.Server.prototype.listen = function olmsBoundListen(...args) {
        if (args.length > 0) {
            const first = args[0];
            if (typeof first === "number" && first === targetPort) {
                if (typeof args[1] === "string") {
                    args[1] = targetHost;
                } else {
                    args.splice(1, 0, targetHost);
                }
            } else if (typeof first === "string" && Number(first) === targetPort) {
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

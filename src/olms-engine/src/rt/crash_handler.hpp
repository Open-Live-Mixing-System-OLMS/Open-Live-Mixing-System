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

#ifndef OLMS_ENGINE_RT_CRASH_HANDLER_HPP
#define OLMS_ENGINE_RT_CRASH_HANDLER_HPP

namespace olms::rt {

// Installs an async-signal-safe fatal crash handler (SIGSEGV, SIGABRT, SIGBUS,
// SIGFPE, SIGILL) using a pre-allocated 64 KB sigaltstack.
// Writes a compact backtrace summary into crash_dir (or $OLMS_CRASH_DIR, or
// /var/lib/olms/reports/crashes) with zero heap allocation, then re-raises the
// default signal disposition so systemd records the true failure signal.
void install_crash_handler(const char* service_name,
                           const char* crash_dir = nullptr) noexcept;

} // namespace olms::rt

#endif // OLMS_ENGINE_RT_CRASH_HANDLER_HPP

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

#include "rt/crash_handler.hpp"

#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace olms::rt {

namespace {

static constexpr size_t kAltStackSize = 65536;
static constexpr size_t kMaxFrames = 32;
static constexpr size_t kPathBufSize = 512;
static constexpr size_t kNameBufSize = 64;

alignas(16) unsigned char g_altstack[kAltStackSize];
char g_service_name[kNameBufSize] = "olms";
char g_crash_dir[kPathBufSize] = "/var/lib/olms/reports/crashes";
volatile sig_atomic_t g_installed = 0;

void safe_copy(char* dst, size_t dst_cap, const char* src) noexcept {
    if (!dst || dst_cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (i + 1 < dst_cap && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

size_t safe_len(const char* s) noexcept {
    size_t n = 0;
    while (s && s[n] != '\0') ++n;
    return n;
}

void write_all_fd(int fd, const char* buf, size_t len) noexcept {
    size_t off = 0;
    while (off < len) {
        const ssize_t w = ::write(fd, buf + off, len - off);
        if (w <= 0) break;
        off += static_cast<size_t>(w);
    }
}

void write_cstr_fd(int fd, const char* s) noexcept {
    write_all_fd(fd, s, safe_len(s));
}

size_t append_str(char* dst, size_t pos, size_t cap, const char* s) noexcept {
    size_t i = 0;
    while (pos + 1 < cap && s && s[i] != '\0') {
        dst[pos++] = s[i++];
    }
    dst[pos] = '\0';
    return pos;
}

size_t append_u64(char* dst, size_t pos, size_t cap, uint64_t val) noexcept {
    char tmp[24];
    size_t n = 0;
    if (val == 0) {
        tmp[n++] = '0';
    } else {
        while (val > 0 && n < sizeof(tmp)) {
            tmp[n++] = static_cast<char>('0' + (val % 10ULL));
            val /= 10ULL;
        }
    }
    while (n > 0 && pos + 1 < cap) {
        dst[pos++] = tmp[--n];
    }
    dst[pos] = '\0';
    return pos;
}

const char* signal_name(int sig) noexcept {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGABRT: return "SIGABRT";
        case SIGBUS:  return "SIGBUS";
        case SIGFPE:  return "SIGFPE";
        case SIGILL:  return "SIGILL";
        default:      return "UNKNOWN";
    }
}

void fatal_signal_handler(int sig) noexcept {
    struct timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    const uint64_t epoch = (ts.tv_sec > 0) ? static_cast<uint64_t>(ts.tv_sec) : 0ULL;
    const uint64_t pid = static_cast<uint64_t>(::getpid());

    char path[kPathBufSize];
    size_t p = 0;
    p = append_str(path, p, sizeof(path), g_crash_dir);
    if (p > 0 && path[p - 1] != '/') {
        p = append_str(path, p, sizeof(path), "/");
    }
    p = append_str(path, p, sizeof(path), "crash-");
    p = append_str(path, p, sizeof(path), g_service_name);
    p = append_str(path, p, sizeof(path), "-");
    p = append_u64(path, p, sizeof(path), epoch);
    p = append_str(path, p, sizeof(path), "-");
    p = append_u64(path, p, sizeof(path), pid);
    append_str(path, p, sizeof(path), ".txt");

    const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0664);
    if (fd >= 0) {
        char hdr[256];
        size_t h = 0;
        h = append_str(hdr, h, sizeof(hdr), "service: ");
        h = append_str(hdr, h, sizeof(hdr), g_service_name);
        h = append_str(hdr, h, sizeof(hdr), "\npid: ");
        h = append_u64(hdr, h, sizeof(hdr), pid);
        h = append_str(hdr, h, sizeof(hdr), "\nsignal: ");
        h = append_u64(hdr, h, sizeof(hdr), static_cast<uint64_t>(sig));
        h = append_str(hdr, h, sizeof(hdr), " (");
        h = append_str(hdr, h, sizeof(hdr), signal_name(sig));
        h = append_str(hdr, h, sizeof(hdr), ")\nepoch: ");
        h = append_u64(hdr, h, sizeof(hdr), epoch);
        h = append_str(hdr, h, sizeof(hdr), "\nbacktrace:\n");
        write_all_fd(fd, hdr, h);

        void* frames[kMaxFrames];
        const int nframes = ::backtrace(frames, static_cast<int>(kMaxFrames));
        if (nframes > 0) {
            ::backtrace_symbols_fd(frames, nframes, fd);
        } else {
            write_cstr_fd(fd, "<empty>\n");
        }
        ::close(fd);
    }

    sigset_t unblock{};
    ::sigemptyset(&unblock);
    ::sigaddset(&unblock, sig);
    ::sigprocmask(SIG_UNBLOCK, &unblock, nullptr);
    ::raise(sig);
    ::_exit(128 + sig);
}

} // namespace

void install_crash_handler(const char* service_name,
                           const char* crash_dir) noexcept {
    if (g_installed) return;

    safe_copy(g_service_name, sizeof(g_service_name), service_name ? service_name : "olms");

    const char* dir = crash_dir;
    if (!dir || dir[0] == '\0') {
        const char* env = std::getenv("OLMS_CRASH_DIR");
        if (env && env[0] != '\0') {
            dir = env;
        }
    }
    if (dir && dir[0] != '\0') {
        safe_copy(g_crash_dir, sizeof(g_crash_dir), dir);
    }

    ::mkdir(g_crash_dir, 0775);

    stack_t ss{};
    ss.ss_sp = g_altstack;
    ss.ss_size = kAltStackSize;
    ss.ss_flags = 0;
    ::sigaltstack(&ss, nullptr);

    struct sigaction sa{};
    sa.sa_handler = &fatal_signal_handler;
    ::sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_ONSTACK | SA_RESETHAND;

    const int sigs[] = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL};
    for (int s : sigs) {
        ::sigaction(s, &sa, nullptr);
    }
    g_installed = 1;
}

} // namespace olms::rt

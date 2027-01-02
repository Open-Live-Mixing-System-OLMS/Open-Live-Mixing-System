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

#ifndef OLMS_ENGINE_SANDBOX_SHM_HPP
#define OLMS_ENGINE_SANDBOX_SHM_HPP

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <linux/futex.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "plugins/plugin_host_common.hpp"

#if defined(__clang__) && __has_feature(realtime_sanitizer)
#include <sanitizer/rtsan_interface.h>
#define OLMS_RTSAN_SCOPED_ALLOW_FUTEX() \
    struct OlmsRtsanGuard { \
        OlmsRtsanGuard() noexcept { __rtsan_disable(); } \
        ~OlmsRtsanGuard() noexcept { __rtsan_enable(); } \
    } olms_rtsan_guard_{}
#else
#define OLMS_RTSAN_SCOPED_ALLOW_FUTEX() do {} while (0)
#endif

namespace olms::sandbox {

static constexpr uint64_t kSandboxShmMagic = 0x4F4C4D5353425831ULL; // "OLMSSBX1"
static constexpr uint32_t kSandboxShmVersion = 1;
static constexpr uint32_t kSandboxMaxBlock = 256;
static constexpr uint32_t kSandboxMaxParams = 64;
static constexpr uint32_t kSandboxDefaultTimeoutUs = 400; // strictly < 450 us

enum class SandboxMode : uint32_t {
    ZeroBlockSync     = 0,
    OneBlockDoubleBuf = 1,
};

// Cross-process memfd SHM layout (strictly POD, zero pointers, cache-line separated).
struct SandboxShm {
    uint64_t magic;
    uint32_t version;
    uint32_t mode;          // SandboxMode
    uint32_t channels;      // 1 or 2
    uint32_t sample_rate;
    uint32_t max_block;
    uint32_t timeout_us;
    uint32_t slot_nframes[2];

    // Cross-process futex words — MUST use FUTEX_WAIT / FUTEX_WAKE WITHOUT _PRIVATE.
    alignas(64) std::atomic<uint32_t> req_seq;
    alignas(64) std::atomic<uint32_t> done_seq;
    alignas(64) std::atomic<uint32_t> worker_ready;
    alignas(64) std::atomic<uint32_t> worker_fault;
    alignas(64) std::atomic<uint32_t> stop_flag;
    alignas(64) std::atomic<uint64_t> last_proc_ns;

    // Embedded lock-free SPSC parameter ring (host Core 0 -> sandbox worker).
    alignas(64) std::atomic<uint32_t> param_head;
    alignas(64) std::atomic<uint32_t> param_tail;
    plugins::ParamChange params[kSandboxMaxParams];

    // Double-buffered audio arrays: [slot 0..1][ch 0..1][frame 0..255]
    alignas(64) float in_buf[2][2][kSandboxMaxBlock];
    alignas(64) float out_buf[2][2][kSandboxMaxBlock];
};

// Cross-process futex wake (NO _PRIVATE flag).
inline void futex_wake_shared(std::atomic<uint32_t>* addr, int count = 1) noexcept {
    OLMS_RTSAN_SCOPED_ALLOW_FUTEX();
    syscall(SYS_futex,
            reinterpret_cast<uint32_t*>(addr),
            FUTEX_WAKE,
            count,
            nullptr,
            nullptr,
            0);
}

// Cross-process futex wait (NO _PRIVATE flag), indefinite.
inline int futex_wait_shared(std::atomic<uint32_t>* addr, uint32_t expected) noexcept {
    return static_cast<int>(syscall(SYS_futex,
                                    reinterpret_cast<uint32_t*>(addr),
                                    FUTEX_WAIT,
                                    expected,
                                    nullptr,
                                    nullptr,
                                    0));
}

// Cross-process futex wait with absolute CLOCK_MONOTONIC deadline (NO _PRIVATE flag).
// FUTEX_WAIT_BITSET without FUTEX_CLOCK_REALTIME interprets timeout as CLOCK_MONOTONIC absolute.
inline int futex_wait_shared_abs_monotonic(std::atomic<uint32_t>* addr,
                                           uint32_t expected,
                                           uint64_t deadline_ns) noexcept {
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(deadline_ns / 1000000000ULL);
    ts.tv_nsec = static_cast<long>(deadline_ns % 1000000000ULL);
    return static_cast<int>(syscall(SYS_futex,
                                    reinterpret_cast<uint32_t*>(addr),
                                    FUTEX_WAIT_BITSET,
                                    expected,
                                    &ts,
                                    nullptr,
                                    FUTEX_BITSET_MATCH_ANY));
}

// AF_UNIX SOCK_SEQPACKET control protocol between host and olms-plugin-sandbox.
enum class SandboxCmdType : uint32_t {
    AttachShm = 1, // carries memfd via SCM_RIGHTS
    LoadClap  = 2,
    LoadLv2   = 3,
    GetState  = 4,
    SetState  = 5,
    Ping      = 6,
    Shutdown  = 7,
    ReplyOk   = 100,
    ReplyErr  = 101,
};

struct SandboxMsgHeader {
    uint32_t type;       // SandboxCmdType
    uint32_t u32_arg;    // plugin_index / channels / error code
    uint32_t payload_len;
    uint32_t reserved;
};

struct SandboxLoadPayload {
    uint32_t plugin_index;
    uint32_t channels;
    uint32_t max_block;
    double sample_rate;
    char path_or_uri[512];
};

inline bool send_msg_with_fd(int sock,
                             const SandboxMsgHeader& hdr,
                             const void* payload,
                             size_t payload_len,
                             int fd_to_send) noexcept {
    struct iovec iov[2]{};
    iov[0].iov_base = const_cast<SandboxMsgHeader*>(&hdr);
    iov[0].iov_len = sizeof(hdr);
    int iov_cnt = 1;
    if (payload && payload_len > 0) {
        iov[1].iov_base = const_cast<void*>(payload);
        iov[1].iov_len = payload_len;
        iov_cnt = 2;
    }

    struct msghdr msg{};
    msg.msg_iov = iov;
    msg.msg_iovlen = static_cast<size_t>(iov_cnt);

    char cmsg_buf[CMSG_SPACE(sizeof(int))]{};
    if (fd_to_send >= 0) {
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));
    }

    ssize_t n = -1;
    do {
        n = sendmsg(sock, &msg, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    return n == static_cast<ssize_t>(sizeof(hdr) + payload_len);
}

inline bool recv_msg_with_fd(int sock,
                             SandboxMsgHeader& hdr,
                             void* payload_buf,
                             size_t payload_cap,
                             int* out_fd) noexcept {
    if (out_fd) *out_fd = -1;
    struct iovec iov[2]{};
    iov[0].iov_base = &hdr;
    iov[0].iov_len = sizeof(hdr);
    int iov_cnt = 1;
    if (payload_buf && payload_cap > 0) {
        iov[1].iov_base = payload_buf;
        iov[1].iov_len = payload_cap;
        iov_cnt = 2;
    }

    struct msghdr msg{};
    msg.msg_iov = iov;
    msg.msg_iovlen = static_cast<size_t>(iov_cnt);

    char cmsg_buf[CMSG_SPACE(sizeof(int))]{};
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);

    ssize_t n = -1;
    do {
        n = recvmsg(sock, &msg, 0);
    } while (n < 0 && errno == EINTR);
    if (n < static_cast<ssize_t>(sizeof(hdr))) return false;

    if (out_fd) {
        for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
             cmsg != nullptr;
             cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
                cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
                std::memcpy(out_fd, CMSG_DATA(cmsg), sizeof(int));
                break;
            }
        }
    }
    return true;
}

} // namespace olms::sandbox

#endif // OLMS_ENGINE_SANDBOX_SHM_HPP

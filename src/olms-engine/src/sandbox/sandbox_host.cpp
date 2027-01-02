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

#include "sandbox/sandbox_host.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <poll.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "rt/rt_utils.hpp"

extern char** environ;

namespace olms::sandbox {

namespace {

int open_pidfd(pid_t pid) noexcept {
#ifdef SYS_pidfd_open
    return static_cast<int>(syscall(SYS_pidfd_open, pid, 0));
#else
    (void)pid;
    return -1;
#endif
}

} // namespace

SandboxHost::~SandboxHost() {
    stop();
}

uint32_t SandboxHost::latency_samples() const noexcept {
    if (cfg_.mode == SandboxMode::OneBlockDoubleBuf) {
        return cfg_.max_block;
    }
    return plugin_latency_;
}

bool SandboxHost::create_shm() noexcept {
    destroy_shm();
    memfd_ = memfd_create("olms-sandbox", MFD_CLOEXEC);
    if (memfd_ < 0) {
        std::fprintf(stderr, "SandboxHost: memfd_create failed: %s\n", std::strerror(errno));
        return false;
    }
    if (ftruncate(memfd_, static_cast<off_t>(sizeof(SandboxShm))) != 0) {
        std::fprintf(stderr, "SandboxHost: ftruncate failed: %s\n", std::strerror(errno));
        close(memfd_);
        memfd_ = -1;
        return false;
    }
    void* p = mmap(nullptr, sizeof(SandboxShm), PROT_READ | PROT_WRITE, MAP_SHARED, memfd_, 0);
    if (p == MAP_FAILED) {
        std::fprintf(stderr, "SandboxHost: mmap failed: %s\n", std::strerror(errno));
        close(memfd_);
        memfd_ = -1;
        return false;
    }
    shm_ = static_cast<SandboxShm*>(p);
    std::memset(shm_, 0, sizeof(SandboxShm));
    mlock(shm_, sizeof(SandboxShm)); // best-effort

    shm_->magic = kSandboxShmMagic;
    shm_->version = kSandboxShmVersion;
    shm_->mode = static_cast<uint32_t>(cfg_.mode);
    shm_->channels = static_cast<uint32_t>(cfg_.width);
    shm_->sample_rate = static_cast<uint32_t>(cfg_.sample_rate);
    shm_->max_block = std::min<uint32_t>(cfg_.max_block, kSandboxMaxBlock);
    shm_->timeout_us = (cfg_.timeout_us > 0 && cfg_.timeout_us < 450)
                           ? cfg_.timeout_us
                           : kSandboxDefaultTimeoutUs;
    return true;
}

void SandboxHost::destroy_shm() noexcept {
    if (shm_) {
        munmap(shm_, sizeof(SandboxShm));
        shm_ = nullptr;
    }
    if (memfd_ >= 0) {
        close(memfd_);
        memfd_ = -1;
    }
}

void SandboxHost::terminate_child() noexcept {
    const int cfd = ctrl_fd_.exchange(-1, std::memory_order_acq_rel);
    if (cfd >= 0) {
        SandboxMsgHeader h{};
        h.type = static_cast<uint32_t>(SandboxCmdType::Shutdown);
        send_msg_with_fd(cfd, h, nullptr, 0, -1);
        close(cfd);
    }

    const int pfd = pidfd_.exchange(-1, std::memory_order_acq_rel);
    if (pfd >= 0) close(pfd);

    const pid_t pid = child_pid_.exchange(-1, std::memory_order_acq_rel);
    if (pid > 0) {
        if (shm_) {
            shm_->stop_flag.store(1, std::memory_order_release);
            futex_wake_shared(&shm_->req_seq, 1);
        }
        int status = 0;
        bool reaped = false;
        for (int i = 0; i < 30; ++i) {
            const pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid || r < 0) {
                reaped = true;
                break;
            }
            usleep(2000);
        }
        if (!reaped) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
        }
    }
}

bool SandboxHost::spawn_and_load() noexcept {
    if (!shm_ || memfd_ < 0 || cfg_.sandbox_bin.empty()) return false;

    int sv[2]{-1, -1};
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
        std::fprintf(stderr, "SandboxHost: socketpair failed: %s\n", std::strerror(errno));
        return false;
    }

    // Use posix_spawn() so Linux uses CLONE_VM | CLONE_VFORK and avoids COW page faults
    // on the RT audio thread during live sandbox respawn.
    int child_fd = 3;
    while (child_fd == sv[0] || child_fd == sv[1]) ++child_fd;

    char fd_str[16]{};
    char core_str[16]{};
    char prio_str[16]{};
    std::snprintf(fd_str, sizeof(fd_str), "%d", child_fd);
    std::snprintf(core_str, sizeof(core_str), "%d", cfg_.worker_rt_core);
    std::snprintf(prio_str, sizeof(prio_str), "%d", cfg_.worker_rt_prio);

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        close(sv[0]);
        close(sv[1]);
        return false;
    }
    // dup2 clears FD_CLOEXEC on child_fd in child; sv[0]/sv[1] remain SOCK_CLOEXEC.
    if (posix_spawn_file_actions_adddup2(&actions, sv[1], child_fd) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        close(sv[0]);
        close(sv[1]);
        return false;
    }

    char* const args[] = {
        const_cast<char*>(cfg_.sandbox_bin.c_str()),
        const_cast<char*>("--ctrl-fd"),
        fd_str,
        const_cast<char*>("--rt-core"),
        core_str,
        const_cast<char*>("--rt-prio"),
        prio_str,
        nullptr,
    };

    pid_t pid = -1;
    const int sp_rc = posix_spawn(&pid, cfg_.sandbox_bin.c_str(), &actions, nullptr, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(sv[1]);
    if (sp_rc != 0 || pid <= 0) {
        std::fprintf(stderr, "SandboxHost: posix_spawn failed: %s\n", std::strerror(sp_rc));
        close(sv[0]);
        return false;
    }
    ctrl_fd_.store(sv[0], std::memory_order_release);
    child_pid_.store(pid, std::memory_order_release);
    pidfd_.store(open_pidfd(pid), std::memory_order_release);

    // Reset SHM sequence counters cleanly before child attaches.
    shm_->req_seq.store(0, std::memory_order_relaxed);
    shm_->done_seq.store(0, std::memory_order_relaxed);
    shm_->worker_ready.store(0, std::memory_order_relaxed);
    shm_->worker_fault.store(0, std::memory_order_relaxed);
    shm_->stop_flag.store(0, std::memory_order_relaxed);
    shm_->param_head.store(0, std::memory_order_relaxed);
    shm_->param_tail.store(0, std::memory_order_relaxed);

    // 1. Send memfd via SCM_RIGHTS
    SandboxMsgHeader h{};
    h.type = static_cast<uint32_t>(SandboxCmdType::AttachShm);
    if (!send_msg_with_fd(sv[0], h, nullptr, 0, memfd_)) {
        terminate_child();
        return false;
    }
    SandboxMsgHeader rh{};
    if (!recv_msg_with_fd(sv[0], rh, nullptr, 0, nullptr) ||
        rh.type != static_cast<uint32_t>(SandboxCmdType::ReplyOk)) {
        terminate_child();
        return false;
    }

    // 2. Load CLAP or LV2 plugin inside sandbox
    SandboxLoadPayload lp{};
    lp.plugin_index = cfg_.plugin_index;
    lp.channels = static_cast<uint32_t>(cfg_.width);
    lp.max_block = std::min<uint32_t>(cfg_.max_block, kSandboxMaxBlock);
    lp.sample_rate = cfg_.sample_rate;
    std::strncpy(lp.path_or_uri, cfg_.path_or_uri.c_str(), sizeof(lp.path_or_uri) - 1);

    h.type = static_cast<uint32_t>(
        cfg_.format == plugins::PluginFormat::LV2 ? SandboxCmdType::LoadLv2
                                                  : SandboxCmdType::LoadClap);
    h.payload_len = sizeof(lp);
    if (!send_msg_with_fd(sv[0], h, &lp, sizeof(lp), -1)) {
        terminate_child();
        return false;
    }
    if (!recv_msg_with_fd(sv[0], rh, nullptr, 0, nullptr) ||
        rh.type != static_cast<uint32_t>(SandboxCmdType::ReplyOk)) {
        terminate_child();
        return false;
    }

    plugin_latency_ = rh.u32_arg;
    return true;
}

void SandboxHost::push_param_shm(uint32_t param_id, float value) noexcept {
    if (!shm_) return;
    const uint32_t head = shm_->param_head.load(std::memory_order_relaxed);
    const uint32_t tail = shm_->param_tail.load(std::memory_order_acquire);
    if (head - tail >= kSandboxMaxParams) return;
    shm_->params[head % kSandboxMaxParams] = plugins::ParamChange{param_id, value};
    shm_->param_head.store(head + 1, std::memory_order_release);
}

void SandboxHost::replay_state_and_params() noexcept {
    std::lock_guard<std::mutex> lock(state_mu_);
    const int cfd = ctrl_fd_.load(std::memory_order_acquire);
    if (cfd >= 0 && !saved_state_.empty()) {
        SandboxMsgHeader h{};
        h.type = static_cast<uint32_t>(SandboxCmdType::SetState);
        h.payload_len = static_cast<uint32_t>(saved_state_.size());
        if (send_msg_with_fd(cfd, h, saved_state_.data(), saved_state_.size(), -1)) {
            SandboxMsgHeader rh{};
            recv_msg_with_fd(cfd, rh, nullptr, 0, nullptr);
        }
    }
    for (const auto& kv : saved_params_) {
        push_param_shm(kv.first, kv.second);
    }
}

bool SandboxHost::start(const SandboxConfig& cfg) noexcept {
    stop();
    cfg_ = cfg;
    if (cfg_.timeout_us == 0 || cfg_.timeout_us >= 450) {
        cfg_.timeout_us = kSandboxDefaultTimeoutUs;
    }
    if (!create_shm()) return false;
    if (!spawn_and_load()) {
        destroy_shm();
        return false;
    }

    next_seq_ = 0;
    prev_seq_ = 0;
    primed_ = false;
    wet_gain_ = 1.0f;
    last_wet_[0] = last_wet_[1] = 0.0f;
    residual_[0] = residual_[1] = 0.0f;
    residual_rem_ = 0;
    handled_fault_seq_ = 0;
    rt_fault_seq_.store(0, std::memory_order_relaxed);
    reset_seq_req_.store(false, std::memory_order_relaxed);
    healthy_.store(true, std::memory_order_release);
    stop_watchdog_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    if (pthread_create(&watchdog_thread_, nullptr, &SandboxHost::watchdog_entry, this) != 0) {
        stop();
        return false;
    }
    watchdog_running_ = true;
    return true;
}

void SandboxHost::stop() noexcept {
    healthy_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    stop_watchdog_.store(true, std::memory_order_release);

    if (watchdog_running_) {
        pthread_join(watchdog_thread_, nullptr);
        watchdog_running_ = false;
    }

    for (int i = 0; i < 50 && rt_in_shm_.load(std::memory_order_acquire) != 0; ++i) {
        usleep(1000);
    }

    terminate_child();
    destroy_shm();
}

bool SandboxHost::set_param(uint32_t param_id, float value) noexcept {
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        saved_params_[param_id] = value;
    }
    push_param_shm(param_id, value);
    return true;
}

bool SandboxHost::snapshot_state() noexcept {
    const int cfd = ctrl_fd_.load(std::memory_order_acquire);
    if (cfd < 0) return false;
    SandboxMsgHeader h{};
    h.type = static_cast<uint32_t>(SandboxCmdType::GetState);
    if (!send_msg_with_fd(cfd, h, nullptr, 0, -1)) return false;

    std::vector<uint8_t> buf(65536);
    SandboxMsgHeader rh{};
    if (!recv_msg_with_fd(cfd, rh, buf.data(), buf.size(), nullptr)) return false;
    if (rh.type != static_cast<uint32_t>(SandboxCmdType::ReplyOk) || rh.payload_len == 0) {
        return false;
    }
    buf.resize(std::min<size_t>(rh.payload_len, buf.size()));
    std::lock_guard<std::mutex> lock(state_mu_);
    saved_state_ = std::move(buf);
    return true;
}

void* SandboxHost::watchdog_entry(void* arg) noexcept {
    static_cast<SandboxHost*>(arg)->watchdog_loop();
    return nullptr;
}

namespace {
void log_sandbox_event_core0(const char* event_name,
                             const char* plugin_path,
                             pid_t child_pid,
                             uint64_t faults,
                             uint64_t timeouts,
                             uint64_t nan_faults,
                             uint64_t restarts) noexcept {
    const char* env_dir = std::getenv("OLMS_CRASH_DIR");
    const char* dir = (env_dir && env_dir[0] != '\0') ? env_dir : "/var/lib/olms/reports/crashes";
    char path[512];
    std::snprintf(path, sizeof(path), "%s/sandbox-events.jsonl", dir);
    struct stat st{};
    if (::stat(path, &st) == 0 && st.st_size > 524288) {
        char rot[520];
        std::snprintf(rot, sizeof(rot), "%s.1", path);
        ::rename(path, rot);
    }
    struct timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    char safe_path[192]{};
    size_t j = 0;
    for (size_t i = 0; plugin_path && plugin_path[i] != '\0' && j + 1 < sizeof(safe_path); ++i) {
        const char ch = plugin_path[i];
        safe_path[j++] = (ch == '"' || ch == '\\' || ch < 32) ? '_' : ch;
    }
    FILE* f = std::fopen(path, "a");
    if (!f) return;
    std::fprintf(f,
                 "{\"ts\":%lld,\"event\":\"%s\",\"plugin\":\"%s\",\"pid\":%d,\"faults\":%llu,\"timeouts\":%llu,\"nan_faults\":%llu,\"restarts\":%llu}\n",
                 static_cast<long long>(ts.tv_sec),
                 event_name,
                 safe_path,
                 static_cast<int>(child_pid),
                 static_cast<unsigned long long>(faults),
                 static_cast<unsigned long long>(timeouts),
                 static_cast<unsigned long long>(nan_faults),
                 static_cast<unsigned long long>(restarts));
    std::fclose(f);
}
} // namespace

void SandboxHost::watchdog_loop() noexcept {
    rt::pin_thread_to_core(0);

    while (!stop_watchdog_.load(std::memory_order_acquire)) {
        const int pfd = pidfd_.load(std::memory_order_acquire);
        bool need_restart = false;

        if (pfd >= 0) {
            struct pollfd fds[1]{};
            fds[0].fd = pfd;
            fds[0].events = POLLIN;
            const int pr = poll(fds, 1, 10);
            if (pr > 0 && (fds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
                need_restart = true;
            }
        } else {
            usleep(10000);
        }

        const uint32_t fseq = rt_fault_seq_.load(std::memory_order_acquire);
        if (fseq != handled_fault_seq_) {
            handled_fault_seq_ = fseq;
            need_restart = true;
        }

        if (!need_restart || stop_watchdog_.load(std::memory_order_acquire)) {
            continue;
        }

        const pid_t failed_pid = child_pid_.load(std::memory_order_acquire);
        log_sandbox_event_core0("fault_bypass",
                                cfg_.path_or_uri.c_str(),
                                failed_pid,
                                fault_count_.load(std::memory_order_relaxed),
                                timeout_count_.load(std::memory_order_relaxed),
                                nan_fault_count_.load(std::memory_order_relaxed),
                                restart_count_.load(std::memory_order_relaxed));

        healthy_.store(false, std::memory_order_release);
        for (int i = 0; i < 50 && rt_in_shm_.load(std::memory_order_acquire) != 0; ++i) {
            usleep(1000);
        }

        terminate_child();

        if (stop_watchdog_.load(std::memory_order_acquire)) break;
        if (restart_count_.load(std::memory_order_relaxed) >= cfg_.max_restarts) {
            log_sandbox_event_core0("max_restarts_exceeded",
                                    cfg_.path_or_uri.c_str(),
                                    failed_pid,
                                    fault_count_.load(std::memory_order_relaxed),
                                    timeout_count_.load(std::memory_order_relaxed),
                                    nan_fault_count_.load(std::memory_order_relaxed),
                                    restart_count_.load(std::memory_order_relaxed));
            continue;
        }

        if (spawn_and_load()) {
            replay_state_and_params();
            const uint64_t rc = restart_count_.fetch_add(1, std::memory_order_relaxed) + 1;
            reset_seq_req_.store(true, std::memory_order_release);
            healthy_.store(true, std::memory_order_release);
            log_sandbox_event_core0("respawn_ok",
                                    cfg_.path_or_uri.c_str(),
                                    child_pid_.load(std::memory_order_acquire),
                                    fault_count_.load(std::memory_order_relaxed),
                                    timeout_count_.load(std::memory_order_relaxed),
                                    nan_fault_count_.load(std::memory_order_relaxed),
                                    rc);
        } else {
            const uint64_t rc = restart_count_.fetch_add(1, std::memory_order_relaxed) + 1;
            log_sandbox_event_core0("respawn_failed",
                                    cfg_.path_or_uri.c_str(),
                                    failed_pid,
                                    fault_count_.load(std::memory_order_relaxed),
                                    timeout_count_.load(std::memory_order_relaxed),
                                    nan_fault_count_.load(std::memory_order_relaxed),
                                    rc);
        }
    }
}

void SandboxHost::trip_fault_rt(bool is_timeout,
                                bool is_nan,
                                const float* dry_l,
                                const float* dry_r) noexcept {
    healthy_.store(false, std::memory_order_release);
    fault_count_.fetch_add(1, std::memory_order_relaxed);
    if (is_timeout) timeout_count_.fetch_add(1, std::memory_order_relaxed);
    if (is_nan) nan_fault_count_.fetch_add(1, std::memory_order_relaxed);
    rt_fault_seq_.fetch_add(1, std::memory_order_release);

    residual_[0] = last_wet_[0] - (dry_l ? dry_l[0] : 0.0f);
    residual_[1] = last_wet_[1] - (dry_r ? dry_r[0] : 0.0f);
    residual_rem_ = kBypassRampSamples;
    wet_gain_ = 0.0f;
}

void SandboxHost::apply_bypass_or_crossfade_rt(float* out_l,
                                               float* out_r,
                                               const float* dry_l,
                                               const float* dry_r,
                                               const float* wet_l,
                                               const float* wet_r,
                                               bool have_wet,
                                               uint32_t nframes,
                                               bool stereo) noexcept {
    const float inv_ramp = 1.0f / static_cast<float>(kBypassRampSamples);

    if (!have_wet) {
        for (uint32_t i = 0; i < nframes; ++i) {
            float fade = 0.0f;
            if (residual_rem_ > 0) {
                fade = static_cast<float>(residual_rem_) * inv_ramp;
                --residual_rem_;
            }
            out_l[i] = dry_l[i] + residual_[0] * fade;
            if (stereo) {
                out_r[i] = dry_r[i] + residual_[1] * fade;
            }
        }
        last_wet_[0] = out_l[nframes - 1];
        if (stereo) last_wet_[1] = out_r[nframes - 1];
        return;
    }

    if (__builtin_expect(wet_gain_ >= 1.0f && residual_rem_ == 0, 1)) {
        std::memcpy(out_l, wet_l, nframes * sizeof(float));
        if (stereo) std::memcpy(out_r, wet_r, nframes * sizeof(float));
    } else {
        for (uint32_t i = 0; i < nframes; ++i) {
            wet_gain_ = std::min(1.0f, wet_gain_ + inv_ramp);
            const float dg = 1.0f - wet_gain_;
            out_l[i] = dry_l[i] * dg + wet_l[i] * wet_gain_;
            if (stereo) {
                out_r[i] = dry_r[i] * dg + wet_r[i] * wet_gain_;
            }
        }
        residual_rem_ = 0;
    }
    last_wet_[0] = out_l[nframes - 1];
    if (stereo) last_wet_[1] = out_r[nframes - 1];
}

void SandboxHost::process_mono(float* buf, uint32_t nframes) noexcept {
    if (__builtin_expect(nframes == 0, 0)) return;
    if (nframes > kSandboxMaxBlock) nframes = kSandboxMaxBlock;

    std::memcpy(dry_copy_[0], buf, nframes * sizeof(float));

    if (__builtin_expect(!healthy_.load(std::memory_order_acquire) || !shm_, 0)) {
        apply_bypass_or_crossfade_rt(buf, nullptr, dry_copy_[0], nullptr, nullptr, nullptr, false, nframes, false);
        return;
    }

    rt_in_shm_.fetch_add(1, std::memory_order_acq_rel);
    if (!healthy_.load(std::memory_order_acquire) ||
        shm_->worker_ready.load(std::memory_order_acquire) == 0) {
        rt_in_shm_.fetch_sub(1, std::memory_order_acq_rel);
        apply_bypass_or_crossfade_rt(buf, nullptr, dry_copy_[0], nullptr, nullptr, nullptr, false, nframes, false);
        return;
    }

    if (__builtin_expect(reset_seq_req_.load(std::memory_order_acquire), 0)) {
        reset_seq_req_.store(false, std::memory_order_relaxed);
        next_seq_ = 0;
        prev_seq_ = 0;
        primed_ = false;
    }

    bool have_wet = false;
    if (cfg_.mode == SandboxMode::ZeroBlockSync) {
        const uint32_t seq = ++next_seq_;
        std::memcpy(shm_->in_buf[0][0], dry_copy_[0], nframes * sizeof(float));
        shm_->slot_nframes[0] = nframes;
        shm_->req_seq.store(seq, std::memory_order_release);
        futex_wake_shared(&shm_->req_seq, 1);

        const uint64_t deadline_ns = rt::monotonic_ns() + static_cast<uint64_t>(shm_->timeout_us) * 1000ULL;
        bool completed = false;
        while (true) {
            const uint32_t done = shm_->done_seq.load(std::memory_order_acquire);
            if (done == seq) {
                completed = true;
                break;
            }
            if (shm_->worker_ready.load(std::memory_order_acquire) == 0) break;
            if (rt::monotonic_ns() >= deadline_ns) break;
            futex_wait_shared_abs_monotonic(&shm_->done_seq, done, deadline_ns);
        }

        if (!completed) {
            trip_fault_rt(true, false, dry_copy_[0], nullptr);
        } else if (shm_->worker_fault.exchange(0, std::memory_order_relaxed) != 0) {
            trip_fault_rt(false, true, dry_copy_[0], nullptr);
        } else {
            std::memcpy(wet_copy_[0], shm_->out_buf[0][0], nframes * sizeof(float));
            if (plugins::sanitize_audio(wet_copy_[0], nframes) > 0) {
                trip_fault_rt(false, true, dry_copy_[0], nullptr);
            } else {
                have_wet = true;
            }
        }
    } else {
        const uint32_t prev_slot = prev_seq_ & 1u;
        if (primed_) {
            const uint32_t done = shm_->done_seq.load(std::memory_order_acquire);
            if (done < prev_seq_) {
                trip_fault_rt(true, false, dry_copy_[0], nullptr);
                rt_in_shm_.fetch_sub(1, std::memory_order_acq_rel);
                apply_bypass_or_crossfade_rt(buf, nullptr, dry_copy_[0], nullptr, nullptr, nullptr, false, nframes, false);
                return;
            }
            if (shm_->worker_fault.exchange(0, std::memory_order_relaxed) != 0) {
                trip_fault_rt(false, true, dry_copy_[0], nullptr);
                rt_in_shm_.fetch_sub(1, std::memory_order_acq_rel);
                apply_bypass_or_crossfade_rt(buf, nullptr, dry_copy_[0], nullptr, nullptr, nullptr, false, nframes, false);
                return;
            }
            std::memcpy(wet_copy_[0], shm_->out_buf[prev_slot][0], nframes * sizeof(float));
            if (plugins::sanitize_audio(wet_copy_[0], nframes) > 0) {
                trip_fault_rt(false, true, dry_copy_[0], nullptr);
            } else {
                have_wet = true;
            }
        } else {
            std::memset(wet_copy_[0], 0, nframes * sizeof(float));
            have_wet = true;
        }

        const uint32_t seq = ++next_seq_;
        const uint32_t curr_slot = seq & 1u;
        std::memcpy(shm_->in_buf[curr_slot][0], dry_copy_[0], nframes * sizeof(float));
        shm_->slot_nframes[curr_slot] = nframes;
        shm_->req_seq.store(seq, std::memory_order_release);
        futex_wake_shared(&shm_->req_seq, 1);
        prev_seq_ = seq;
        primed_ = true;
    }

    rt_in_shm_.fetch_sub(1, std::memory_order_acq_rel);
    apply_bypass_or_crossfade_rt(buf, nullptr, dry_copy_[0], nullptr, wet_copy_[0], nullptr, have_wet, nframes, false);
}

void SandboxHost::process_stereo(float* buf_l, float* buf_r, uint32_t nframes) noexcept {
    if (__builtin_expect(nframes == 0, 0)) return;
    if (nframes > kSandboxMaxBlock) nframes = kSandboxMaxBlock;

    std::memcpy(dry_copy_[0], buf_l, nframes * sizeof(float));
    std::memcpy(dry_copy_[1], buf_r, nframes * sizeof(float));

    if (__builtin_expect(!healthy_.load(std::memory_order_acquire) || !shm_, 0)) {
        apply_bypass_or_crossfade_rt(buf_l, buf_r, dry_copy_[0], dry_copy_[1], nullptr, nullptr, false, nframes, true);
        return;
    }

    rt_in_shm_.fetch_add(1, std::memory_order_acq_rel);
    if (!healthy_.load(std::memory_order_acquire) ||
        shm_->worker_ready.load(std::memory_order_acquire) == 0) {
        rt_in_shm_.fetch_sub(1, std::memory_order_acq_rel);
        apply_bypass_or_crossfade_rt(buf_l, buf_r, dry_copy_[0], dry_copy_[1], nullptr, nullptr, false, nframes, true);
        return;
    }

    if (__builtin_expect(reset_seq_req_.load(std::memory_order_acquire), 0)) {
        reset_seq_req_.store(false, std::memory_order_relaxed);
        next_seq_ = 0;
        prev_seq_ = 0;
        primed_ = false;
    }

    bool have_wet = false;
    if (cfg_.mode == SandboxMode::ZeroBlockSync) {
        const uint32_t seq = ++next_seq_;
        std::memcpy(shm_->in_buf[0][0], dry_copy_[0], nframes * sizeof(float));
        std::memcpy(shm_->in_buf[0][1], dry_copy_[1], nframes * sizeof(float));
        shm_->slot_nframes[0] = nframes;
        shm_->req_seq.store(seq, std::memory_order_release);
        futex_wake_shared(&shm_->req_seq, 1);

        const uint64_t deadline_ns = rt::monotonic_ns() + static_cast<uint64_t>(shm_->timeout_us) * 1000ULL;
        bool completed = false;
        while (true) {
            const uint32_t done = shm_->done_seq.load(std::memory_order_acquire);
            if (done == seq) {
                completed = true;
                break;
            }
            if (shm_->worker_ready.load(std::memory_order_acquire) == 0) break;
            if (rt::monotonic_ns() >= deadline_ns) break;
            futex_wait_shared_abs_monotonic(&shm_->done_seq, done, deadline_ns);
        }

        if (!completed) {
            trip_fault_rt(true, false, dry_copy_[0], dry_copy_[1]);
        } else if (shm_->worker_fault.exchange(0, std::memory_order_relaxed) != 0) {
            trip_fault_rt(false, true, dry_copy_[0], dry_copy_[1]);
        } else {
            std::memcpy(wet_copy_[0], shm_->out_buf[0][0], nframes * sizeof(float));
            std::memcpy(wet_copy_[1], shm_->out_buf[0][1], nframes * sizeof(float));
            const uint32_t bad = plugins::sanitize_audio(wet_copy_[0], nframes) +
                                 plugins::sanitize_audio(wet_copy_[1], nframes);
            if (bad > 0) {
                trip_fault_rt(false, true, dry_copy_[0], dry_copy_[1]);
            } else {
                have_wet = true;
            }
        }
    } else {
        const uint32_t prev_slot = prev_seq_ & 1u;
        if (primed_) {
            const uint32_t done = shm_->done_seq.load(std::memory_order_acquire);
            if (done < prev_seq_) {
                trip_fault_rt(true, false, dry_copy_[0], dry_copy_[1]);
                rt_in_shm_.fetch_sub(1, std::memory_order_acq_rel);
                apply_bypass_or_crossfade_rt(buf_l, buf_r, dry_copy_[0], dry_copy_[1], nullptr, nullptr, false, nframes, true);
                return;
            }
            if (shm_->worker_fault.exchange(0, std::memory_order_relaxed) != 0) {
                trip_fault_rt(false, true, dry_copy_[0], dry_copy_[1]);
                rt_in_shm_.fetch_sub(1, std::memory_order_acq_rel);
                apply_bypass_or_crossfade_rt(buf_l, buf_r, dry_copy_[0], dry_copy_[1], nullptr, nullptr, false, nframes, true);
                return;
            }
            std::memcpy(wet_copy_[0], shm_->out_buf[prev_slot][0], nframes * sizeof(float));
            std::memcpy(wet_copy_[1], shm_->out_buf[prev_slot][1], nframes * sizeof(float));
            const uint32_t bad = plugins::sanitize_audio(wet_copy_[0], nframes) +
                                 plugins::sanitize_audio(wet_copy_[1], nframes);
            if (bad > 0) {
                trip_fault_rt(false, true, dry_copy_[0], dry_copy_[1]);
            } else {
                have_wet = true;
            }
        } else {
            std::memset(wet_copy_[0], 0, nframes * sizeof(float));
            std::memset(wet_copy_[1], 0, nframes * sizeof(float));
            have_wet = true;
        }

        const uint32_t seq = ++next_seq_;
        const uint32_t curr_slot = seq & 1u;
        std::memcpy(shm_->in_buf[curr_slot][0], dry_copy_[0], nframes * sizeof(float));
        std::memcpy(shm_->in_buf[curr_slot][1], dry_copy_[1], nframes * sizeof(float));
        shm_->slot_nframes[curr_slot] = nframes;
        shm_->req_seq.store(seq, std::memory_order_release);
        futex_wake_shared(&shm_->req_seq, 1);
        prev_seq_ = seq;
        primed_ = true;
    }

    rt_in_shm_.fetch_sub(1, std::memory_order_acq_rel);
    apply_bypass_or_crossfade_rt(buf_l, buf_r, dry_copy_[0], dry_copy_[1], wet_copy_[0], wet_copy_[1], have_wet, nframes, true);
}

void SandboxHost::rt_mono_thunk(void* ctx, float* buf, uint32_t nframes) noexcept {
    static_cast<SandboxHost*>(ctx)->process_mono(buf, nframes);
}

void SandboxHost::rt_stereo_thunk(void* ctx, float* buf_l, float* buf_r, uint32_t nframes) noexcept {
    static_cast<SandboxHost*>(ctx)->process_stereo(buf_l, buf_r, nframes);
}

} // namespace olms::sandbox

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

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#include "plugins/clap_host.hpp"
#include "plugins/lv2_host.hpp"
#include "rt/crash_handler.hpp"
#include "rt/rt_utils.hpp"
#include "sandbox/sandbox_shm.hpp"

namespace {

using namespace olms::plugins;
using namespace olms::sandbox;

struct WorkerCtx {
    SandboxShm* shm{nullptr};
    PluginFormat format{PluginFormat::None};
    ClapHost clap{};
    Lv2Host lv2{};
    int rt_core{-1};
    int rt_prio{0};
    std::atomic<bool> stop_audio{false};
};

void drain_shm_params(WorkerCtx& ctx) noexcept {
    SandboxShm* shm = ctx.shm;
    uint32_t tail = shm->param_tail.load(std::memory_order_relaxed);
    const uint32_t head = shm->param_head.load(std::memory_order_acquire);
    while (tail != head) {
        const ParamChange pc = shm->params[tail % kSandboxMaxParams];
        if (ctx.format == PluginFormat::CLAP) {
            ctx.clap.set_param(pc.param_id, pc.value);
        } else if (ctx.format == PluginFormat::LV2) {
            ctx.lv2.set_param(pc.param_id, pc.value);
        }
        ++tail;
    }
    shm->param_tail.store(tail, std::memory_order_release);
}

void* audio_thread_entry(void* arg) noexcept {
    auto* ctx = static_cast<WorkerCtx*>(arg);
    SandboxShm* shm = ctx->shm;

    olms::rt::enable_ftz_daz();
    olms::rt::prefault_stack_64kb();
    if (ctx->rt_core >= 0) {
        olms::rt::pin_thread_to_core(ctx->rt_core);
    }
    if (ctx->rt_prio > 0) {
        olms::rt::set_thread_fifo(ctx->rt_prio);
    }

    uint32_t last_seq = shm->done_seq.load(std::memory_order_relaxed);
    shm->worker_ready.store(1, std::memory_order_release);

    alignas(64) float work_l[kSandboxMaxBlock]{};
    alignas(64) float work_r[kSandboxMaxBlock]{};

    while (!ctx->stop_audio.load(std::memory_order_acquire) &&
           shm->stop_flag.load(std::memory_order_acquire) == 0) {
        const uint32_t req = shm->req_seq.load(std::memory_order_acquire);
        if (req == last_seq) {
            futex_wait_shared(&shm->req_seq, req);
            continue;
        }

        const uint32_t next_seq = req;
        const uint32_t slot = (shm->mode == static_cast<uint32_t>(SandboxMode::OneBlockDoubleBuf))
                                  ? (next_seq & 1u)
                                  : 0u;
        uint32_t nframes = shm->slot_nframes[slot];
        if (nframes == 0 || nframes > kSandboxMaxBlock) {
            nframes = (shm->max_block > 0 && shm->max_block <= kSandboxMaxBlock)
                          ? shm->max_block
                          : 64;
        }

        const uint64_t t0 = olms::rt::monotonic_ns();
        drain_shm_params(*ctx);

        uint32_t bad = 0;
        if (shm->channels == 1) {
            std::memcpy(work_l, shm->in_buf[slot][0], nframes * sizeof(float));
            if (ctx->format == PluginFormat::CLAP) {
                bad = ctx->clap.process_mono(work_l, nframes);
            } else if (ctx->format == PluginFormat::LV2) {
                bad = ctx->lv2.process_mono(work_l, nframes);
            }
            std::memcpy(shm->out_buf[slot][0], work_l, nframes * sizeof(float));
        } else {
            std::memcpy(work_l, shm->in_buf[slot][0], nframes * sizeof(float));
            std::memcpy(work_r, shm->in_buf[slot][1], nframes * sizeof(float));
            if (ctx->format == PluginFormat::CLAP) {
                bad = ctx->clap.process_stereo(work_l, work_r, nframes);
            } else if (ctx->format == PluginFormat::LV2) {
                bad = ctx->lv2.process_stereo(work_l, work_r, nframes);
            }
            std::memcpy(shm->out_buf[slot][0], work_l, nframes * sizeof(float));
            std::memcpy(shm->out_buf[slot][1], work_r, nframes * sizeof(float));
        }

        olms::rt::enable_ftz_daz();
        if (bad > 0) {
            shm->worker_fault.fetch_add(bad, std::memory_order_relaxed);
        }
        shm->last_proc_ns.store(olms::rt::monotonic_ns() - t0, std::memory_order_relaxed);
        last_seq = next_seq;
        shm->done_seq.store(next_seq, std::memory_order_release);
        futex_wake_shared(&shm->done_seq, 1);
    }

    shm->worker_ready.store(0, std::memory_order_release);
    return nullptr;
}

} // namespace

int main(int argc, char** argv) {
    olms::rt::install_crash_handler("olms-plugin-sandbox");
    int ctrl_fd = -1;
    int rt_core = -1;
    int rt_prio = 0;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--ctrl-fd") == 0 && i + 1 < argc) {
            ctrl_fd = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--rt-core") == 0 && i + 1 < argc) {
            rt_core = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--rt-prio") == 0 && i + 1 < argc) {
            rt_prio = std::atoi(argv[++i]);
        }
    }

    if (ctrl_fd < 0) {
        std::fprintf(stderr, "olms-plugin-sandbox: missing --ctrl-fd\n");
        return 2;
    }

    WorkerCtx ctx{};
    ctx.rt_core = rt_core;
    ctx.rt_prio = rt_prio;

    int shm_fd = -1;
    pthread_t audio_thread{};
    bool audio_running = false;
    std::vector<uint8_t> payload_buf(65536);

    auto stop_audio = [&]() noexcept {
        if (!audio_running) return;
        ctx.stop_audio.store(true, std::memory_order_release);
        if (ctx.shm) {
            ctx.shm->stop_flag.store(1, std::memory_order_release);
            futex_wake_shared(&ctx.shm->req_seq, 1);
        }
        pthread_join(audio_thread, nullptr);
        audio_running = false;
    };

    auto reply = [&](SandboxCmdType type, uint32_t u32, const void* data, size_t len) {
        SandboxMsgHeader rh{};
        rh.type = static_cast<uint32_t>(type);
        rh.u32_arg = u32;
        rh.payload_len = static_cast<uint32_t>(len);
        send_msg_with_fd(ctrl_fd, rh, data, len, -1);
    };

    bool running = true;
    while (running) {
        SandboxMsgHeader hdr{};
        int recvd_fd = -1;
        if (!recv_msg_with_fd(ctrl_fd, hdr, payload_buf.data(), payload_buf.size(), &recvd_fd)) {
            break;
        }

        const auto cmd = static_cast<SandboxCmdType>(hdr.type);
        switch (cmd) {
            case SandboxCmdType::AttachShm: {
                if (recvd_fd < 0) {
                    reply(SandboxCmdType::ReplyErr, 1, nullptr, 0);
                    break;
                }
                if (ctx.shm) {
                    stop_audio();
                    munmap(ctx.shm, sizeof(SandboxShm));
                    ctx.shm = nullptr;
                }
                if (shm_fd >= 0) close(shm_fd);
                shm_fd = recvd_fd;
                void* p = mmap(nullptr, sizeof(SandboxShm), PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
                if (p == MAP_FAILED) {
                    reply(SandboxCmdType::ReplyErr, 2, nullptr, 0);
                    break;
                }
                ctx.shm = static_cast<SandboxShm*>(p);
                if (ctx.shm->magic != kSandboxShmMagic || ctx.shm->version != kSandboxShmVersion) {
                    munmap(ctx.shm, sizeof(SandboxShm));
                    ctx.shm = nullptr;
                    reply(SandboxCmdType::ReplyErr, 3, nullptr, 0);
                    break;
                }
                // Best-effort lock & pre-fault
                mlock(ctx.shm, sizeof(SandboxShm));
                volatile uint8_t* vb = reinterpret_cast<volatile uint8_t*>(ctx.shm);
                for (size_t off = 0; off < sizeof(SandboxShm); off += 4096) {
                    (void)vb[off];
                }
                reply(SandboxCmdType::ReplyOk, 0, nullptr, 0);
                break;
            }
            case SandboxCmdType::LoadClap:
            case SandboxCmdType::LoadLv2: {
                if (!ctx.shm || hdr.payload_len < sizeof(SandboxLoadPayload)) {
                    reply(SandboxCmdType::ReplyErr, 10, nullptr, 0);
                    break;
                }
                stop_audio();
                ctx.clap.unload();
                ctx.lv2.unload();

                SandboxLoadPayload lp{};
                std::memcpy(&lp, payload_buf.data(), sizeof(lp));
                lp.path_or_uri[sizeof(lp.path_or_uri) - 1] = 0;
                const auto width = (lp.channels == 1) ? ChannelWidth::Mono : ChannelWidth::Stereo;

                bool ok = false;
                uint32_t lat = 0;
                if (cmd == SandboxCmdType::LoadClap) {
                    ok = ctx.clap.load(lp.path_or_uri, lp.plugin_index, lp.sample_rate, lp.max_block, width);
                    if (ok) {
                        ctx.format = PluginFormat::CLAP;
                        lat = ctx.clap.latency_samples();
                    }
                } else {
                    ok = ctx.lv2.load(lp.path_or_uri, lp.sample_rate, lp.max_block, width);
                    if (ok) {
                        ctx.format = PluginFormat::LV2;
                        lat = ctx.lv2.latency_samples();
                    }
                }
                if (!ok) {
                    ctx.format = PluginFormat::None;
                    reply(SandboxCmdType::ReplyErr, 11, nullptr, 0);
                    break;
                }

                ctx.stop_audio.store(false, std::memory_order_release);
                ctx.shm->stop_flag.store(0, std::memory_order_release);
                ctx.shm->worker_ready.store(0, std::memory_order_release);
                if (pthread_create(&audio_thread, nullptr, &audio_thread_entry, &ctx) != 0) {
                    reply(SandboxCmdType::ReplyErr, 12, nullptr, 0);
                    break;
                }
                audio_running = true;

                // Wait briefly for worker thread to report ready.
                for (int i = 0; i < 200; ++i) {
                    if (ctx.shm->worker_ready.load(std::memory_order_acquire) != 0) break;
                    usleep(1000);
                }
                reply(SandboxCmdType::ReplyOk, lat, nullptr, 0);
                break;
            }
            case SandboxCmdType::GetState: {
                std::vector<uint8_t> state;
                bool ok = false;
                if (ctx.format == PluginFormat::CLAP) {
                    ok = ctx.clap.save_state(state);
                }
                if (ok && state.size() <= 60000) {
                    reply(SandboxCmdType::ReplyOk, static_cast<uint32_t>(state.size()), state.data(), state.size());
                } else {
                    reply(SandboxCmdType::ReplyErr, 20, nullptr, 0);
                }
                break;
            }
            case SandboxCmdType::SetState: {
                bool ok = false;
                if (ctx.format == PluginFormat::CLAP && hdr.payload_len > 0) {
                    ok = ctx.clap.load_state(payload_buf.data(), hdr.payload_len);
                }
                reply(ok ? SandboxCmdType::ReplyOk : SandboxCmdType::ReplyErr, 0, nullptr, 0);
                break;
            }
            case SandboxCmdType::Ping:
                reply(SandboxCmdType::ReplyOk, ctx.shm ? ctx.shm->worker_ready.load(std::memory_order_acquire) : 0, nullptr, 0);
                break;
            case SandboxCmdType::Shutdown:
                reply(SandboxCmdType::ReplyOk, 0, nullptr, 0);
                running = false;
                break;
            default:
                reply(SandboxCmdType::ReplyErr, 99, nullptr, 0);
                break;
        }
    }

    stop_audio();
    ctx.clap.unload();
    ctx.lv2.unload();
    if (ctx.shm) munmap(ctx.shm, sizeof(SandboxShm));
    if (shm_fd >= 0) close(shm_fd);
    close(ctrl_fd);
    return 0;
}

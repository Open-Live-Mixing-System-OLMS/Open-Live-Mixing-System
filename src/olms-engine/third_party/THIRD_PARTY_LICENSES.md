# Third-Party Offline Sources — `olms-engine` (`third_party/`)

- **Audit Date:** `2027-01-01` (Step 0 — Gate 1 Preparation)
- **Target License:** `GPL-3.0-or-later` (`OLMS-Core`)
- **Policy:** All vendored libraries below passed the `ADR-013` / `olms-engine-execution-plan.md` License Audit Gate (`MIT`, `BSD-2-Clause`, `BSL-1.0`, `Zlib`, `LGPL-3.0-or-later`, `GPL-2.0-or-later`, `GPL-3.0-or-later`). Zero OpenMixer, Ardour, `GPL-2.0-only`, `AGPL`, `JUCE`, `VST3`, `Signalsmith Compose`, or GUI/X11/DPF code is included.
- **System Library (not vendored):** `Google Highway` (`highway 1.4.0-1`, `Apache-2.0 OR BSD-3-Clause`) is already installed as an Arch system package on `arch-pc`.

## Vendored Libraries Inventory

| Directory | Upstream Repository | Tag / Ref | Commit SHA | Verified SPDX License | Files | Size | Notes |
|---|---|---|---|---|---:|---:|---|
| `lsp-common-lib/` | https://github.com/lsp-plugins/lsp-common-lib.git | `1.0.51` | `ceb936a4a616` | `LGPL-3.0-or-later` | 112 | 637.3 KiB | Build dependency for lsp-dsp-lib and lsp-dsp-units (headless core types/CPU detection) |
| `lsp-lltl-lib/` | https://github.com/lsp-plugins/lsp-lltl-lib.git | `1.0.35` | `131306b0ed59` | `LGPL-3.0-or-later` | 52 | 614.0 KiB | Build dependency for lsp-dsp-units (headless low-level template library) |
| `lsp-runtime-lib/` | https://github.com/lsp-plugins/lsp-runtime-lib.git | `1.0.38` | `e7e05ca9c61b` | `LGPL-3.0-or-later` | 396 | 4.25 MiB | Build dependency for lsp-dsp-units (headless I/O, libsndfile wrappers, zero GUI) |
| `lsp-dsp-lib/` | https://github.com/lsp-plugins/lsp-dsp-lib.git | `1.1.3` | `8a26f7c3fb68` | `LGPL-3.0-or-later` | 903 | 13.68 MiB | Runtime-dispatched SIMD kernels (SSE/AVX/AVX2/FMA3) |
| `lsp-dsp-units/` | https://github.com/lsp-plugins/lsp-dsp-units.git | `1.0.40` | `bb4648b8ceb5` | `LGPL-3.0-or-later` | 227 | 2.58 MiB | Channel strip DSP units (Gate, 8-band PEQ, Compressor, 0-latency Limiter) |
| `dragonfly-dsp/` | https://github.com/michaelwillis/dragonfly-reverb.git | `3.2.10` | `772cb2a7e624` | `GPL-3.0-or-later AND GPL-2.0-or-later` | 142 | 586.0 KiB | Pure headless DSP extracted (common/AbstractDSP.hpp, Param.hpp, fv3_config.h, DragonflyVersion.h, common/freeverb/, plugins/*/DSP.{hpp,cpp}); zero DPF/UI/fonts/artwork/kiss_fft |
| `signalsmith-dsp/` | https://github.com/Signalsmith-Audio/dsp.git | `v1.7.3` | `ca390d28c41e` | `MIT` | 24 | 128.0 KiB | Header-only DSP helpers (root `*.h` + `include/signalsmith-dsp/` forwarding headers; proprietary Compose not included) |
| `readerwriterqueue/` | https://github.com/cameron314/readerwriterqueue.git | `v1.0.7` | `8b2176698e9b` | `BSD-2-Clause (atomicops.h semaphore: Zlib)` | 4 | 62.0 KiB | Header-only wait-free SPSC queue (readerwriterqueue.h, atomicops.h) |
| `crill/` | https://github.com/crill-dev/crill.git | `895eaf2` | `895eaf2f6915` | `BSL-1.0` | 5 | 11.8 KiB | Header-only SeqLock subset (seqlock_object.h, bytewise_atomic_memcpy.h, contracts.h, platform.h) |
| `clap/` | https://github.com/free-audio/clap.git | `1.2.6` | `69a69252fdd6` | `MIT` | 62 | 368 KiB | Header-only C ABI (`include/clap/`, `LICENSE`, `README.md`); zero `clap-helpers`, zero exceptions/RTTI |

## Headless & License Verification Notes

- **`lsp-*` family (`1.1.3` / `1.0.40` pinned set):** Verified `dependencies.mk` and `modules.mk`. `lsp-dsp-units 1.0.40` pins `lsp-common-lib 1.0.51`, `lsp-dsp-lib 1.1.3`, `lsp-lltl-lib 1.0.35`, and `lsp-runtime-lib 1.0.38`. Verified zero `<X11/`, `<cairo`, `<gtk`, `<wayland`, or `<GL/` includes across all 5 libraries.
- **`dragonfly-dsp/`:** Extracted pure DSP files only from `dragonfly-reverb 3.2.10` (`common/AbstractDSP.hpp`, `common/Param.hpp`, `common/fv3_config.h`, `common/DragonflyVersion.h`, `common/freeverb/`, and `plugins/dragonfly-{hall,room,plate,early-reflections}/DSP.{hpp,cpp}`). All 124 `common/freeverb/` source/header files carry `GPL-2.0-or-later` headers (2 trivial 1-line namespace wrapper files have no header); all 11 Dragonfly files carry `GPL-3.0-or-later` headers (1 trivial 2-line `fv3_config.h` has no header). `common/kiss_fft/` is not referenced by `common/freeverb/` and was excluded. `plugins/*/DSP.cpp` remain as clean reference implementations (they include `DistrhoPlugin.hpp` / `ScopedDenormalDisable.hpp` which will be replaced by clean-room wrappers or direct `fv3::*` instantiation in Step 1).
- **`signalsmith-dsp/`:** Root `*.h` DSP headers, `include/signalsmith-dsp/` forwarding headers, `LICENSE.txt`, `README.md`, and `CMakeLists.txt` were staged. Zero references to proprietary `Signalsmith Compose`.
- **`readerwriterqueue/`:** Only `readerwriterqueue.h`, `atomicops.h`, `LICENSE.md`, and `README.md` were staged. Note: `benchmarks/ext` (excluded) contains third-party licenses; Jeff Preshing's embedded semaphore in `atomicops.h` is `Zlib`-licensed (`GPLv3`-compatible).
- **`crill/`:** Only `seqlock_object.h` and its direct header dependencies (`bytewise_atomic_memcpy.h`, `contracts.h`, `platform.h`) plus `LICENSE.txt` were staged.
- **Automated Marker Audit:** `0` actual forbidden licenses or markers across all staged files (`vst3.32` in `lsp-dsp-lib/include/private/dsp/arch/arm/neon-d32/correlation.h` is an ARM NEON vector-store instruction, not Steinberg VST3).
- **OLMS RT-Safety Patch (`2027-01-01`, `GPL-2.0-or-later` compliant):** Modified `dragonfly-dsp/common/freeverb/efilter_t.hpp` to replace blocking/mutexed `std::rand()` and periodic 32,768-sample fractal table regeneration inside `noisegen_pink_frac` and `noisegen_gaussian_white_noise_{1,2,3}` with a per-instance lock-free `xorshift64*` PRNG and `O(1)` Paul Kellet 7-pole pink noise filter (eliminating the `512`-block / `8–9.9 ms` RT stall under `PREEMPT_RT`).

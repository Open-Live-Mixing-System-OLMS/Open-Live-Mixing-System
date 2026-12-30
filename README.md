# Open Live Mixing System — OLMS Core v2.0

Deterministic, zero-X11 headless live audio mixer engine (`GPLv3`) powered by `systemd`, `JACK2`, and `Ardour 9.x` (`hardour-9.*`).

> **Versioning Note:** The legacy PoC (`POC1.2`) is frozen at Git tag **`v1.0`**. OLMS Core **`v2.0`** introduces the clean, username-agnostic `systemd` architecture, dynamic `hardour-9.*` resolution, and modular profile interfaces.

## Key Features
- **Username-agnostic privilege split:** `root` executes kernel/RT/IRQ/ALSA oneshot prep; dedicated system user `olms` (`audio`, `realtime`) runs JACK2 and headless Ardour 9. Cross-user clients use official `JACK_PROMISCUOUS_SERVER=audio` (zero `chmod 777`).
- **Deterministic `systemd` DAG (`olms-prod.target`):**
  `olms-rt-tuning` → `olms-dma-latency` / `olms-irq-pinning` / `olms-health-guard` / `olms-audio-prep` → `olms-jack@%i` (`SCHED_FIFO 80`) → `olms-ardour` (`SCHED_FIFO 70`, OSC UDP `3819`).
- **Four-mode execution + modular JACK:**
  - `olms prod` — 100% zero-X11 headless mixer on RT cores (`Core 2..N-1`).
  - `olms local` — Same headless engine + local browser pinned to `Core 0`.
  - `olms test` — `Ardour 9` GUI running natively as the desktop user.
  - `olms virtual` — `snd-aloop` virtual audio backend (+ optional `--gui`).
- **Safe stage hygiene:** Converter-nearest ALSA playback mute + `100%` unity gain before engine start, Ardour Master mute fallback until `06 READY`, `SHOW`/`CONFIG` mode helpers, and `olms-health-guard` (`/run/olms/health.json`).
- **Hardware-adaptive session generator (`8..48 ch`):** `tools/build-session-template.sh` and `olms set-profile` / `olms probe-usb`. *(The full automated `32:2..128:3` stress-test auto-calibrator and `60%–80%` CPU safety ceiling slider live in the separate `X-OLMS` turnkey distribution.)*

## Quick Start
See [INSTALL_GUIDE.md](INSTALL_GUIDE.md).

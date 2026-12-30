# Open Live Mixing System — OLMS Core v2.0

Deterministic, zero-X11 headless live audio mixer engine (`GPLv3`) powered by `systemd`, `JACK2`, and `Ardour 9.x` (`hardour-9.*`).

> **Distribution Note:** OLMS Core is distributed as a lean `GPLv3` source/CLI repository for RT Linux systems. Distro packaging, desktop launchers, automated hardware calibration, and the turnkey bootable USB OS live in the separate `X-OLMS` distribution.

> **Versioning Note:** The legacy PoC (`POC1.2`) is frozen at Git tag **`v1.0`**. OLMS Core **`v2.0`** introduces the clean, username-agnostic `systemd` architecture, dynamic `hardour-9.*` resolution, modular profile interfaces, headless Web UI control plumbing, and external controller support.

## Key Features
- **Username-agnostic privilege split:** `root` executes kernel/RT/IRQ/ALSA oneshot prep; dedicated system user `olms` (`audio`, `realtime`) runs JACK2, headless Ardour 9, Web UI, and controller bridge. Cross-user clients use official `JACK_PROMISCUOUS_SERVER=audio` (zero `chmod 777`).
- **Deterministic `systemd` DAG (`olms-prod.target`, 11 units):**
  `olms-rt-tuning` → `olms-dma-latency` / `olms-irq-pinning` / `olms-health-guard` / `olms-audio-prep` → `olms-jack@%i` (`SCHED_FIFO 80`) → `olms-ardour` (OSC UDP `3819`), plus `Core 0` `olms-webui` and `olms-controllers`.
- **Multi-mode CLI (`bin/olms`):**
  - `olms prod` — 100% zero-X11 headless mixer on RT cores (`Core 2..N-1`) with remote Web UI (`0.0.0.0:8080`).
  - `olms local` — Same headless engine + local Web UI (`127.0.0.1:8080`) and browser pinned to `Core 0`.
  - `olms test` — `Ardour 9` GUI running natively as the desktop user.
  - `olms virtual` — `snd-aloop` virtual audio backend (+ optional `--gui`).
  - `olms idle` / `olms stop` — Engine-stopped idle state.
- **Stage hygiene & control plane:** Converter-nearest ALSA playback mute + `100%` unity gain before engine start, Ardour Master mute fallback until `06 READY`, `SHOW`/`CONFIG` mode helpers, `olms-health-guard` (`/run/olms/health.json`), headless `Open Stage Control` Web UI runtime (`custom-module.js`), `/etc/olms/auth.json` dual role enforcement (`master`/`musician`), and hot-plug safe MIDI/MCU/OSC controller bridges.
- **Hardware-adaptive session generator (`8..48 ch`):** `tools/build-session-template.sh` and `olms set-profile` / `olms probe-usb`.

## Technical Setup & CLI Reference
See [INSTALL_GUIDE.md](INSTALL_GUIDE.md).

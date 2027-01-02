```text
 0   |   1   :   0       .    _______    .       0   :   1   |   0
 |   :   0   .   |           /01#@#10\           |   .   0   :   |
 1   .   |       0          /1$%010%$1\          0       |   .   1
 :       0   1   :         |0&*[:::]*&0|         :   1   0       :
 .   0   :   |   .         |1;:|...|:;1|         .   |   :   0   .
     |   .   0             |0#:|:::|:#0|             0   .   |    
 1   0       :   1         |1@\_____/@1|         1   :       0   1
 |   :   0   .   |         |0$%01010%$0|         |   .   0   :   |
 0   .   |       0         |1&*+===+*&1|         0       |   .   0
 :       1   0   :         |0;:<{0}>:;0|         :   0   1       :
 .   1   :   |   .         |1#%01010%#1|         .   |   :   1   .
     |   .   1             |0@$%&&&%$@0|             1   .   |    
 0   1       :   0         |1&*+[0]+*&1|         0   :       1   0
 |   :   1   .   |         |0;:=---=:;0|         |   .   1   :   |
 1   .   |       1         |1#%01010%#1|         1       |   .   1
 :       0   1       ______|0@$%101%$@0|______       1   0       :
 .   0   :   |      /01#@#0\1&*+{0}+*&1/0#@#10\      |   :   0   .
     |   .   0     |1#$%0%#1|0;:=---=:;0|1#%0%$#1|___    .   |    
 1   0       :     |0&*+=*&0|1#%01010%#1|0&*=+*&0/01#\   :   0   1
 |   :   0   .     |1;:<>;:1|0@$%101%$@0|1:;><:;1|1#$%\  .   :   |
 0   .   |    _____|0#%01%#0|1&*+{0}+*&1|0#%10%#0|0&*+0|     .   0
 :       1   /01#10\1@$10$@1|0;:=---=:;0|1@$01$@1|1;:=1|     1   :
 .   1   :  /1#$%$#1\0&*+*&0|1#%01010%#1|0&*+*&0/|0#%00| :   1   .
     |   . |0&*+=+*&0\______|0@$%101%$@0|______/ |1@$11| .   |    
 0   1     |1;:<>;:;1/01#@$%\1&*+{0}+*&1/%$@#10\ |0&*+0|     1   0
 |   :     |0#%010%#1@$%&&&%@\_________/0%&&&%$@\|1;:=1|     :   |
 1   .     |1@$101$@0&*+====+*&01010101&*+====+*&|0#%00|     .   1
 :          \0&*{}*&1;:<[{0}]>:;1010101;:<[{0}]>:|1@$11|         :
 .   0       \1+-[]-+0#%010101%#0101010#%010101%#/0&*+0|     0   .
     |        \0#@$%@#1@$101010$@10101$@101010$@1/1;:=1/     |    
 1   0         \1$%01%$0&*+{0}+*&01010&*+{0}+*&0/0#%00/      0   1
 |   :   0      \0&*10*&1+-[0]-+101010+-[0]-+10/1@$11/   0   :   |
 0   .   |       \1;:=:;1#@$%$@#010101#@$%$@#010&*+*0/   |   .   0
 :       1   0    |0#010#0$%010%$10101$%010%$010;:=:;|   1       :
 .   1   :   |    |1@$10$@1&*101*&0101&*101*&101#%01%#|  :   1   .
     |   .   1    |0&*{}*&0+-[0]-+1010+-[0]-+010@$10$@|  .   |    
 0   1       :    |1+-[]-+1#@$%$@#0101#@$%$@#101&*{}*&|      1   0
 |   :   0   .    |0#@$%@#0$%010%$1010$%010%$010+-[]-+|  0   :   |
 1   .   |        |1$%01%$1&*101*&0101&*101*&101#@$%@#|  |   .   1
```

# Open Live Mixing System — OLMS Core

Source-only real-time Linux live audio mixing core (`GPLv3`). This document covers the manual build, file deployment, and startup procedures for both single-host mixer operation and multi-node AoIP / DSP Farm / Live Rack / Stagebox Slave deployments.

## 1. System Prerequisites

Provision the target Linux host manually before building (reference tested versions are listed in `config/certified-versions.env`):

- **OS & real-time audio base:** Real-time Linux kernel (`PREEMPT_RT` / `linux-rt`), `systemd`, `JACK2`, `ALSA` utilities, `Python 3`, `Node.js`, `OpenSSL`, `usbutils`, and `pciutils`.
- **Native engine, plugin sandbox & DSP node build dependencies:** `Clang` 20+, `CMake` 3.22+, `pkg-config`, `jack`, `libhwy` (Google Highway), `libsndfile`, `lilv-0`, `lv2`, and `liblo`. Bundled third-party DSP libraries live under `src/olms-engine/third_party/`.
- **Control hub build dependencies:** `Rust` toolchain (`rustc`/`cargo`) and the crates declared in `src/olms-control-hub/Cargo.toml` (supports offline builds against a local vendor directory via `OLMS_CARGO_VENDOR`).
- **Media gateway & player build dependencies:** C++20 compiler (`g++` or `clang++`), `make`, `pkg-config`, `opus`, `libdatachannel`, and FFmpeg development libraries (`libavformat`, `libavcodec`, `libswresample`, `libavutil`).
- **Web UI runtime:** External headless `open-stage-control` Node.js runtime (not vendored in this repository; reference version in `config/certified-versions.env`).
- **Optional for local display modes:** X11 server and web browser.
- **Optional for multi-node AoIP / DSP Farm / Live Rack / Stagebox Slave:** Dedicated Gigabit Ethernet NIC (wired only, never bridged to Wi-Fi), `avahi` / `nss-mdns`, `zita-njbridge`, `zita-ajbridge`, `dnsmasq` (unmanaged-switch DHCP topologies), and `linuxptp` (PTPv2 topologies).

## 2. Building Native Components

This repository contains source code only; no pre-built binaries are shipped. Compile all four native components locally before deployment so `setup-env.sh` finds and installs them into `/usr/lib/olms/`:

1. **Audio engine, plugin sandbox & DSP node (`src/olms-engine/CMakeLists.txt`):** Configure a release build with `Clang` 20+ into `src/olms-engine/build-release/` and build targets `olms-engine`, `olms-plugin-sandbox`, and `olms-dsp-node`. Expected outputs:
   - `src/olms-engine/build-release/olms-engine`
   - `src/olms-engine/build-release/olms-plugin-sandbox`
   - `src/olms-engine/build-release/olms-dsp-node`
2. **Control hub (`src/olms-control-hub/Cargo.toml` / `src/olms-control-hub/Makefile`):** Build the release target (standard online Cargo build or offline vendored build via the `Makefile`). Expected output:
   - `src/olms-control-hub/target/release/olms-control-hub`
3. **WebRTC media gateway (`src/media-gateway/Makefile`):** Build the default target. Expected output:
   - `src/media-gateway/olms-media-gateway`
4. **Dual-deck stereo media player (`src/media-player/Makefile`):** Build the default target. Expected output:
   - `src/media-player/olms-player`

## 3. File & Systemd Deployment

Run `setup-env.sh` from the repository root with root privileges. Internally it invokes `config/scripts/install-symlinks.sh` in copy mode and performs the following host setup:

- Copies the unified CLI to `/usr/bin/olms`, runtime modules and all compiled binaries found under `src/` to `/usr/lib/olms/`, tools and assets to `/usr/share/olms/`, and `systemd` targets, services, and slices to `/etc/systemd/system/`.
- Installs PAM real-time limits, `sysctl` RT tuning, `udev` rules, `journald`/`coredump` caps, and default configuration templates into `/etc/olms/` (`engine.conf`, `webui.conf`, `control-hub.conf`, `auth.json`, `media-gateway.conf`, `player.conf`, `storage.conf`, `network.conf`, `rack-io.json`, `plugin-gui.conf`, and controller maps) without overwriting existing files.
- Creates and reconciles the dedicated `olms` system user (`/var/lib/olms`, groups `audio`, `realtime`, `input`, and `systemd-journal` when present), runtime directories under `/var/lib/olms/` and `/mnt/olms-rec/media`, and the restricted `/etc/sudoers.d/olms-webui` policy (`0440`).
- Seeds the local sponsor pack, reloads `udev`, `sysctl`, and `systemd`, and adds the invoking desktop user to `audio` and `realtime` (a re-login is required if newly added).

`setup-env.sh` does not install OS packages, alter kernel/bootloader settings, or enable boot auto-start.

## 4. Initial Configuration & Verification

Before the first start:

1. **Engine selection:** Verify `/etc/olms/engine.conf` sets `OLMS_ENGINE="native"` (default).
2. **Audio hardware & profile:** Inspect attached audio interfaces with `olms probe-audio` (or `olms probe-usb`) and generate the active channel tier (`8..48 ch`) and buffer profile with `olms set-profile`.
3. **Access control:** Review role passcodes in `/etc/olms/auth.json` and validate the schema with `olms auth-validate`.
4. **Local TLS (optional):** If remote browser WebRTC Talkback/Monitor over HTTPS (`:8443`) is required, initialize a local certificate in `/etc/olms/tls/` with `olms tls-init`.
5. **System check (optional):** Verify host limits, permissions, and installed units with `config/scripts/test_complete_system.sh`.

## 5. Main Mixer Startup

All operating modes are controlled via the `olms` CLI:

- **Headless production (`olms prod`):** Starts `olms-prod.target` on isolated RT cores with zero X11, bringing up RT prep, `JACK2`, `olms-engine`, `olms-control-hub`, and the LAN Web UI.
- **Single-PC local mode (`olms local`):** Starts the same headless audio engine with a locally bound Web UI and browser pinned to `Core 0`.
- **Dummy engine test (`olms test`):** Starts the native engine on a dummy JACK backend without physical audio hardware.
- **Virtual loopback (`olms virtual`):** Starts the engine against ALSA `snd-aloop` virtual audio devices.
- **Optional `Core 0` media services:** Start or stop the WebRTC gateway (`olms media-gateway`) and dual-deck stereo media player (`olms player`) independently when needed.
- **Live safety & shutdown:** Toggle locked live operation (`olms show-mode`) and muted configuration mode (`olms config-mode`). Use `olms idle` to stop the audio engine while keeping the Web UI reachable, or `olms stop` to stop all OLMS services. Check unit and engine state with `olms status` and `olms health`.
- **Optional boot auto-start:** Disabled by default; for dedicated headless hosts, enable `olms-prod.target` manually through `systemd`.

## 6. Multi-Node, DSP Farm, Live Rack & Stagebox Slave Startup

### 6.1 Network Preparation
Before starting any networked node, enter `CONFIG MODE` and configure `/etc/olms/network.conf` via `olms net-setup` (topology `B`/`C`/`D`, node role `master` | `dsp-node` | `slave-stagebox` | `plugin-rack`, dedicated Gigabit audio NIC, optional control NIC, transport profile `auto` | `netjack2` | `zita-njbridge`, and local channel ranges where applicable). Run `olms net-check` to verify link speed, duplex, EEE/flow-control state, and clocking readiness.

### 6.2 Master Node with AoIP
With `OLMS_NET_AOIP_ACTIVE="1"` and role `master` in `/etc/olms/network.conf`, start the main mixer (`olms prod` or `olms local`) and control the `Core 0` AoIP auto-patcher with `olms aoip`.

### 6.3 Headless DSP Farm Node (`olms dsp-node`)
Requires AoIP enabled with role `dsp-node` in `/etc/olms/network.conf`. Running `olms dsp-node` stops any local mixer units and starts `olms-dsp-node.target` (USB-less NetJACK2 DSP node running `olms-dsp-node`). If the AoIP link is uncabled and local card resolution is configured, the host falls back to `local_only` mode via `rack-io`.

### 6.4 Standalone Live Rack (`olms plugin-rack`)
Running `olms plugin-rack` stops local mixer and DSP-node targets, starts `olms-jack@<backend>.service` (`alsa`, `dummy`, or `net`), and starts `olms-plugin-rack.target` with the configured sample rate (`44100`–`96000` Hz) and slot count (`1..32`). Hybrid local/AoIP I/O mapping and analog insert routing are configured in `/etc/olms/rack-io.json` and managed through `olms rack-io`.

### 6.5 Local-Audio Stagebox Slave (`olms slave`)
Requires AoIP enabled with role `slave-stagebox` and local channel assignments in `/etc/olms/network.conf`. Running `olms slave` stops any DSP-node target, starts local production audio on its own hardware clock, and starts `olms-aoip-bridge.service` (`zita-njbridge` transport with Mix-Minus return).

### 6.6 Telemetry, Clocking & Mirroring
- Inspect live AoIP node telemetry via `olms nodes`.
- Inspect or change Master Clock synchronization (`CONFIG MODE` only) via `olms clock` and `olms set-clock`.
- Start or stop optional `Core 0` state/AoIP mirroring (configured in `/etc/olms/network.conf`) via `olms mirror`.

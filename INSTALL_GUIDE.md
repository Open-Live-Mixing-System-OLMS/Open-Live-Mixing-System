# OLMS Core v2.0 — Technical Setup & CLI Reference (RT Linux)

This guide covers manual deployment of OLMS Core on an existing real-time Linux system (reference platform: Arch Linux with `linux-rt`). **OLMS Core does not install OS packages or configure kernel, boot, or network settings.**

## 1. Manual System Prerequisites
Ensure your system provides a real-time kernel (`linux-rt`) and install the required upstream packages manually (see `config/certified-versions.env` for lab-verified versions):

```bash
sudo pacman -S alsa-utils ardour jack2 jack-example-tools lsp-plugins-lv2 dragonfly-reverb-lv2 systemd python usbutils pciutils nodejs opus libdatachannel openssl gcc make pkgconf
```

Also install the external `open-stage-control` headless Node.js runtime (pinned reference version in `config/certified-versions.env`; not vendored in this repository).

Optional for `olms local` / `olms test`:
```bash
sudo pacman -S xorg-server firefox
```

## 2. Build & Deploy Files / Systemd Units (`setup-env.sh`)
```bash
make -C src/media-gateway
sudo ./setup-env.sh
```

`setup-env.sh` is a minimal technical deployment script. It:
- Removes legacy PoC OS leftovers (`audio.conf`, `jack.service`, `olms-runtime-permissions.service`, hardcoded user udev rules).
- Copies OLMS binaries, configs, Web UI modules, tools, and `systemd` units into standard FHS paths (`/usr/bin/olms`, `/usr/lib/olms/`, `/usr/share/olms/`, `/etc/olms/`, `/etc/systemd/system/`, `/etc/security/limits.d/`, `/etc/sysctl.d/`, `/etc/udev/rules.d/`).
- Creates/reconciles the dedicated `olms` system user (`sysusers.d`, writable home `/var/lib/olms`) and runtime directories (`tmpfiles.d`).
- Adds the invoking desktop user to `audio` and `realtime` (re-login if newly added).
- Installs `/etc/sudoers.d/olms-webui` (regular `0440` `root:root` file), a least-privilege allowlist permitting user `olms` to run only fixed `/usr/bin/olms` subcommands (`show-mode`, `config-mode`, `latency-test`, `probe-usb`, `set-profile`).
- **Never** installs OS packages, **never** installs desktop `.desktop` launchers, **never** edits `/etc/default/grub`, and **never** force-enables boot auto-start.

## 3. Hardware Profile, Auth & Verification
```bash
# Inspect attached USB audio interface and run a quick 3 s JACK sanity check
olms probe-usb --test-jack

# Generate and cache a mixer session (8, 16, 24, 32, 40, or 48 channels)
olms set-profile --tier 16 --buffer 64:3

# Validate /etc/olms/auth.json
olms auth-validate

# Run system verification
./config/scripts/test_complete_system.sh
```

## 4. CLI Operations
```bash
olms prod          # Headless production mode (zero X11, remote Web UI)
olms local         # Headless engine + local Web UI & browser on Core 0
olms test          # Ardour 9 GUI test mode (as desktop user)
olms virtual       # Virtual snd-aloop mode
olms idle          # Keep system in engine-stopped idle state
olms status        # View status.json + systemd unit states
olms health        # View thermal/disk health report
olms latency-test  # Run jack_delay RTL measurement -> /run/olms/latency-test.json
olms usb-topology  # Inspect PCI USB host controller topology
olms tls-init      # Generate local self-signed TLS cert for HTTPS :8443 remote Talkback
olms media-gateway # Start/stop/status for Core 0 WebRTC gateway (standby by default in --local)
olms stop          # Stop engine cleanly (idle)
```

Optional boot auto-start for dedicated headless boxes:
```bash
sudo systemctl enable olms-prod.target
```

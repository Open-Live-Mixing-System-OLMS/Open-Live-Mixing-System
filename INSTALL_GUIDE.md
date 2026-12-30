# OLMS Core v2.0 — Installation & Usage Guide (Arch Linux DIY)

## 1. Prerequisites
Install required packages:
```bash
sudo pacman -S alsa-utils ardour jack2 jack-example-tools lsp-plugins-lv2 dragonfly-reverb-lv2 systemd python usbutils pciutils
```
Optional for `olms local` / `olms test`:
```bash
sudo pacman -S xorg-server firefox
```

## 2. Bootstrap Environment (Idempotent)
```bash
sudo ./setup-env.sh
```
This script:
- Removes legacy PoC OS leftovers (`audio.conf`, `jack.service`, `olms-runtime-permissions.service`, hardcoded user udev rules).
- Installs symlinks into `/usr/bin/olms`, `/usr/lib/olms/`, `/usr/share/olms/tools/`, `/etc/systemd/system/`, `/etc/security/limits.d/`, `/etc/sysctl.d/`, `/etc/udev/rules.d/`.
- Creates the dedicated `olms` system user (`sysusers.d`) and runtime directories (`tmpfiles.d`).
- Adds your invoking desktop user to `audio` and `realtime` (log out and back in if newly added).
- **Never** edits `/etc/default/grub` and **never** force-enables boot auto-start.

## 3. Configure Profile & Verify Hardware
```bash
# Inspect attached USB audio interface and run a quick 3 s JACK sanity check
olms probe-usb --test-jack

# Generate and cache your mixer session (8, 16, 24, 32, 40, or 48 channels)
olms set-profile --tier 16 --buffer 64:3

# Run system verification
./config/scripts/test_complete_system.sh
```

## 4. Run OLMS
```bash
olms prod          # Headless production mode (zero X11)
olms local         # Headless engine + local browser on Core 0
olms test          # Ardour 9 GUI test mode (as desktop user)
olms virtual       # Virtual snd-aloop mode
olms status        # View status.json + systemd unit states
olms health        # View thermal/disk health report
olms latency-test  # Run jack_delay RTL measurement -> /run/olms/latency-test.json
olms usb-topology  # Inspect PCI USB host controller collisions
olms stop          # Stop engine cleanly (idle)
```

Optional boot auto-start for dedicated stage boxes:
```bash
sudo systemctl enable olms-prod.target
```

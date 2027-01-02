# OLMS Open External Control Surfaces (`/etc/olms/controllers/`)

Modular JSON controller profiles loaded at runtime by `olms-webui.service` (`webui/olms-controllers.js`) and `olms-controllers.service` (`lib/olms/controller-bridge.py`) on **`Core 0` (`system.slice`)**, outside `olms-audio.slice`.

## Supported Classes (`osc-lua-api.md` §5)
1. **Commercial Hardware Wings (`mcu-8ch.json`):** Mackie Control (`MCU`) 14-bit pitch-bend faders, Mute/Solo LEDs, Bank switching (Behringer X-Touch, Icon Platform, FaderPort, etc.).
2. **External Mixers & DIY USB-MIDI (`generic-midi-8ch.json`):** Generic CC/Note mapping for digital/hybrid mixers, Arduino, Teensy, ESP32, or Raspberry Pi fader boxes.
3. **Open OSC Surfaces & Apps (`diy-osc-monitor.json`):** Direct UDP OSC on port `8001` (`OLMS_CTRL_OSC_PORT`), scoped to `master` or `musician` (`aux_sends` + optional `visible_channels`).
4. **USB HID `"More Me"` Personal Monitor Controllers (`hid-more-me-example.json`):** Strictly opt-in (`"enabled": false` by default) Linux `/dev/input/by-path/*` reader using exclusive `EVIOCGRAB` so maintenance mice are never hijacked.
   - Discover physical port & USB host controller collisions with `olms probe-hid` (or `olms probe-hid --listen 8`).
   - Attach HID controllers to a **separate USB host controller/hub** from the USB audio interface to preserve `0` X-runs on hot-plug.
   - Constant-loudness crossfade raises `me_channels` up to `me_max_fader` while proportionally attenuating `band_channels` (preserving relative band balance).
   - **Dark-stage safety:** middle click resets balance to soundcheck (`0.0`); left/right mouse buttons are disabled by default.
   - **`osc_target`:** `"webui"` (default, UDP `127.0.0.1:8001`, RBAC-enforced via `auth.json` rules) or `"engine"` (direct UDP `127.0.0.1:3819` `/strip/send/fader` for headless Slave nodes without `olms-webui`).

## Canonical External OSC Endpoints (UDP `8001`)
- `/olms/ext/bank` `[int bank]` | `/olms/ext/bank/prev` | `/olms/ext/bank/next`
- `/olms/ext/ch/<slot 1..8>/(fader|mute|solo)` `[float|int]` (bank-relative)
- `/olms/ext/master/(fader|mute)` `[float|int]`
- `/olms/ext/aux/<auxId>/(fader|mute)` `[float|int]`
- `/olms/ext/aux/<auxId>/ch/<chId>/(fader|enable)` `[float|int]`
- `/olms/ext/routing/*` & `/olms/ext/plugin/<ch>/active` (structural — blocked in `SHOW MODE`)
- `/olms/ext/register` `[string profile_id]` (registers peer for bidirectional feedback)

Hot-plugging, disconnecting, or power-cycling any external controller runs entirely off the RT audio path (`0` JACK X-runs).

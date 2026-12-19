<h1 align="center">Gremlin</h1>

<p align="center"><b>A WiFi-enabled USB keyboard &amp; mouse on an ESP32-S3, driven from a web page</b></p>

Gremlin makes an ESP32-S3 enumerate on any computer as a standard **USB HID
keyboard + mouse + media keys**, while joining your WiFi and serving a
phone/desktop-friendly web UI at **http://gremlin.local/**. Sibling of Talon and
built on the same skeleton (ESP-IDF + esp_tinyusb, WiFi manager with
captive-portal setup, WPS, OTA, status LED).

Because the keyboard and mouse use the HID **boot protocol**, they work in a
BIOS/UEFI too — handy for remote control of a headless box.

<p align="center">
  <img src="docs/controller.png" alt="Controller web UI" width="32%">
  <img src="docs/setup.png" alt="WiFi setup" width="32%">
  <img src="docs/ota.png" alt="OTA firmware update" width="32%">
</p>
<p align="center"><sub>The browser keyboard &amp; mouse (gremlin.local) · WiFi setup portal · OTA firmware update</sub></p>

## Hardware

Any **ESP32-S3** board with native USB (developed against the Lonely Binary
ESP32-S3 N16R8, dual USB-C):

- **Native USB-C → the computer you want to control** (also powers Gremlin).
- **UART USB-C → your PC** for flashing + serial console.

LED pin: `GREMLIN_LED_GPIO` in `main/led_status.h` (GPIO48 on that board).

## Web UI

- **Trackpad** — drag to move, tap = left click, two-finger tap = right click,
  two-finger drag (or the right-hand strip) = scroll, double-tap-and-drag =
  click-drag. L/M/R buttons can be held. Speed slider.
- **Keyboard** — phone soft keyboard, sticky Ctrl/Alt/Shift/Win, nav keys,
  F1–F12, Ctrl+Alt+Del, media/volume keys, and a *Send text* box for pasting.
- **Capture (desktop browsers)** — click the pad: pointer-lock captures the
  mouse and forwards every key (physical-key accurate). Esc releases.

- **Debug log** — collapsible panel at the bottom of the page showing the live
  firmware log (USB mount/unmount, WiFi, errors), so you can debug over WiFi
  without a serial cable. Clear and Copy buttons.

Live input travels over a WebSocket (`/ws`). If the socket drops, Gremlin
releases every key/button so nothing gets stuck on the target.

## REST API (curl-friendly)

| Request | Effect |
|---|---|
| `/api/type?s=hello%20world` | type text |
| `/api/key?k=ctrl+alt+delete` | tap a key or combo (`f5`, `shift+a`, `win+r` …) |
| `/api/media?k=volup` | `playpause next prev stop mute volup voldown` |
| `/api/move?dx=50&dy=-20` | relative mouse move |
| `/api/click?b=left&n=2` | click (`left`/`right`/`middle`, 1–3 times) |
| `/api/scroll?v=-3` | wheel (`h=` for horizontal) |
| `/api/release` | release all keys + buttons |
| `/api/status` | JSON diagnostics |
| `/api/log?from=N` | firmware log since byte offset N (`X-Next` header = next offset) |

WebSocket text frames: `m dx dy`, `w v h`, `b mask`, `k usage 0|1`, `t text`,
`c usage`, `r`, `p`.

## WiFi setup, OTA

As on Talon: with no stored credentials Gremlin starts an open AP
**`Gremlin-Setup`** with a captive portal (or browse to `192.168.4.1`). BOOT
button short press = setup portal, hold 3 s = WPS. OTA at `/ota` (POST
`gremlin.bin`).

## Troubleshooting

- **`USB: no host` in the page** — plug the *native* USB-C port (not the UART
  one) into the target, using a data cable. If Windows shows `303A:1001`
  (USB-Serial-JTAG) instead of Gremlin, unplug and replug the native cable once
  the app is running so it re-enumerates as `303A:4F50`.
- Check the **Debug log** panel for `USB mounted` / `USB unmounted` events.

## Build

ESP-IDF 5.5, target `esp32s3`:

```
idf.py set-target esp32s3
idf.py build flash monitor
```

## Security note

The web UI and API are **unauthenticated by design**: anyone on the same network
can type on the controlled computer. Keep it on a trusted network. USB IDs default to Espressif's VID `0x303A` with a placeholder PID — use
your own for anything you distribute.

License: GPLv3 (see `LICENSE.md`).

// Gremlin — USB HID keyboard + mouse + consumer-control device.
//
// Three HID interfaces (keyboard and mouse use the boot protocol, so they work
// in a BIOS/UEFI too; consumer control carries media/volume keys). Everything
// here is thread-safe: callers (httpd, WebSocket) enqueue; one task owns the
// USB endpoints and paces reports.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "tusb.h"

#ifdef __cplusplus
extern "C" {
#endif

// Fill in the descriptors for tinyusb_driver_install().
void hid_get_descriptors(const tusb_desc_device_t **dev, const uint8_t **cfg,
                         const char ***strs, int *nstr);

// Start the HID sender task (call after tinyusb_driver_install()).
void hid_dev_start(void);

// Keyboard. usage is a HID keyboard usage (0x04 = A ...); 0xE0..0xE7 are the
// modifiers (LCtrl LShift LAlt LGui RCtrl RShift RAlt RGui).
void hid_key(uint8_t usage, bool down);
// Press+release `usage` with extra modifier bitmask `mods` (HID modifier bits).
void hid_tap(uint8_t usage, uint8_t mods);
// Type UTF-8 text (printable ASCII, \n, \t, \b; other bytes are skipped).
void hid_type_text(const char *s);
// Parse "ctrl+alt+delete" / "shift+a" / "f5" and tap it. false if unparseable.
bool hid_tap_named(const char *combo);

// Mouse (relative). Motion is accumulated and sent at the USB poll rate.
void hid_move(int dx, int dy);
void hid_scroll(int vertical, int horizontal);
void hid_buttons(uint8_t mask);          // bit0 left, bit1 right, bit2 middle

// Consumer control: tap a usage (0xCD play/pause, 0xE9 vol+, ...).
void hid_consumer(uint16_t usage);
bool hid_consumer_named(const char *name);

// Release every key, modifier and mouse button.
void hid_release_all(void);

// Stop all USB endpoint activity ahead of an OTA flash write.
void hid_ota_quiesce(void);

// Host keyboard LED state (bit0 num, bit1 caps, bit2 scroll) and counters.
extern volatile uint8_t  g_hid_leds;
extern volatile uint32_t g_hid_reports;
extern volatile uint32_t g_hid_dropped;

#ifdef __cplusplus
}
#endif

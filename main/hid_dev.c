// Gremlin — USB HID keyboard + mouse + consumer control.
//
// Interfaces: 0 keyboard (boot), 1 mouse (boot), 2 consumer control. One task
// owns all endpoint writes; producers push small events onto a queue (ordered:
// key/button/tap), while mouse motion is accumulated and coalesced so a flood of
// WebSocket move frames never backs up the queue.
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "hid_dev.h"

static const char *TAG = "gremlin.hid";

#define ITF_KBD  0
#define ITF_MOUSE 1
#define ITF_CONS 2

#define GREMLIN_USB_VID 0x303A    // Espressif's VID — replace for a product
#define GREMLIN_USB_PID 0x4752    // placeholder PID for development

volatile uint8_t  g_hid_leds;
volatile uint32_t g_hid_reports, g_hid_dropped;

// ---- descriptors ----------------------------------------------------------

static const uint8_t s_rd_kbd[]   = { TUD_HID_REPORT_DESC_KEYBOARD() };
static const uint8_t s_rd_mouse[] = { TUD_HID_REPORT_DESC_MOUSE() };
static const uint8_t s_rd_cons[]  = { TUD_HID_REPORT_DESC_CONSUMER() };

#define CFG_LEN (TUD_CONFIG_DESC_LEN + 3 * TUD_HID_DESC_LEN)

static const uint8_t s_config_desc[CFG_LEN] = {
    TUD_CONFIG_DESCRIPTOR(1, 3, 0, CFG_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_HID_DESCRIPTOR(ITF_KBD,   4, HID_ITF_PROTOCOL_KEYBOARD, sizeof(s_rd_kbd),   0x81, 8, 2),
    TUD_HID_DESCRIPTOR(ITF_MOUSE, 5, HID_ITF_PROTOCOL_MOUSE,    sizeof(s_rd_mouse), 0x82, 8, 1),
    TUD_HID_DESCRIPTOR(ITF_CONS,  6, HID_ITF_PROTOCOL_NONE,     sizeof(s_rd_cons),  0x83, 8, 4),
};

static const tusb_desc_device_t s_device_desc = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = 0x00,
    .bDeviceSubClass    = 0x00,
    .bDeviceProtocol    = 0x00,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = GREMLIN_USB_VID,
    .idProduct          = GREMLIN_USB_PID,
    .bcdDevice          = 0x0100,
    .iManufacturer      = 1,
    .iProduct           = 2,
    .iSerialNumber      = 3,
    .bNumConfigurations = 1,
};

static char s_serial[13];
static const char *s_strings[7];

void hid_get_descriptors(const tusb_desc_device_t **dev, const uint8_t **cfg,
                         const char ***strs, int *nstr) {
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_serial, sizeof(s_serial), "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    s_strings[0] = (const char[]){ 0x09, 0x04 };   // LangID 0x0409
    s_strings[1] = "Gremlin";
    s_strings[2] = "Gremlin Web Keyboard & Mouse";
    s_strings[3] = s_serial;
    s_strings[4] = "Gremlin Keyboard";
    s_strings[5] = "Gremlin Mouse";
    s_strings[6] = "Gremlin Media Keys";
    *dev = &s_device_desc; *cfg = s_config_desc; *strs = s_strings; *nstr = 7;
}

// TinyUSB HID callbacks.
uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance) {
    switch (instance) {
        case ITF_KBD:   return s_rd_kbd;
        case ITF_MOUSE: return s_rd_mouse;
        default:        return s_rd_cons;
    }
}
uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id,
                               hid_report_type_t type, uint8_t *buffer, uint16_t reqlen) {
    (void)instance; (void)report_id; (void)type; (void)buffer; (void)reqlen;
    return 0;
}
void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t type,
                           uint8_t const *buffer, uint16_t bufsize) {
    (void)report_id;
    if (instance == ITF_KBD && type == HID_REPORT_TYPE_OUTPUT && bufsize >= 1)
        g_hid_leds = buffer[0];       // keyboard LEDs (caps/num/scroll)
}

// USB bus events — logged so a missing/flaky host connection is visible in the web UI.
void tud_mount_cb(void)   { ESP_LOGI(TAG, "USB mounted (host configured the device)"); }
void tud_umount_cb(void)  { ESP_LOGW(TAG, "USB unmounted"); }
void tud_suspend_cb(bool remote_wakeup_en) { ESP_LOGI(TAG, "USB suspended (wakeup=%d)", remote_wakeup_en); }
void tud_resume_cb(void)  { ESP_LOGI(TAG, "USB resumed"); }

// ---- state + event queue ----------------------------------------------------

enum { EV_KEY, EV_TAP, EV_MBTN, EV_CONS, EV_RELEASE };
typedef struct { uint8_t type; uint8_t a; uint16_t v; } ev_t;

static QueueHandle_t s_q;
static portMUX_TYPE  s_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_dx, s_dy, s_wheel, s_pan;          // pending mouse motion (under s_mux)
static volatile bool s_quiesce;

// Owned by the HID task only.
static uint8_t s_mods, s_keys[6], s_mbtn;

static bool post(ev_t e, TickType_t wait) {
    if (!s_q || s_quiesce) return false;
    if (xQueueSend(s_q, &e, wait) != pdTRUE) { g_hid_dropped++; return false; }
    return true;
}

void hid_key(uint8_t usage, bool down)  { post((ev_t){ EV_KEY, usage, down }, pdMS_TO_TICKS(200)); }
void hid_tap(uint8_t usage, uint8_t mods) { post((ev_t){ EV_TAP, usage, mods }, pdMS_TO_TICKS(500)); }
void hid_buttons(uint8_t mask)          { post((ev_t){ EV_MBTN, mask, 0 }, pdMS_TO_TICKS(200)); }
void hid_consumer(uint16_t usage)       { post((ev_t){ EV_CONS, 0, usage }, pdMS_TO_TICKS(200)); }
void hid_release_all(void) {
    portENTER_CRITICAL(&s_mux); s_dx = s_dy = s_wheel = s_pan = 0; portEXIT_CRITICAL(&s_mux);
    post((ev_t){ EV_RELEASE, 0, 0 }, pdMS_TO_TICKS(200));
}

void hid_move(int dx, int dy) {
    portENTER_CRITICAL(&s_mux);
    s_dx += dx; s_dy += dy;
    s_dx = s_dx > 4000 ? 4000 : s_dx < -4000 ? -4000 : s_dx;
    s_dy = s_dy > 4000 ? 4000 : s_dy < -4000 ? -4000 : s_dy;
    portEXIT_CRITICAL(&s_mux);
}
void hid_scroll(int v, int h) {
    portENTER_CRITICAL(&s_mux); s_wheel += v; s_pan += h; portEXIT_CRITICAL(&s_mux);
}

void hid_ota_quiesce(void) { s_quiesce = true; }

// ---- ASCII / name tables ----------------------------------------------------

#define MOD_SHIFT 0x02

// Returns the HID usage for an ASCII char (0 if none) and whether Shift is needed.
static uint8_t ascii_to_usage(char c, bool *shift) {
    static const char unsh[] = "-=[]\\;'`,./";
    static const uint8_t unsh_u[] = { 0x2D,0x2E,0x2F,0x30,0x31,0x33,0x34,0x35,0x36,0x37,0x38 };
    static const char sh[]   = "_+{}|:\"~<>?";
    static const char numsh[] = ")!@#$%^&*(";   // shifted 0..9
    *shift = false;
    if (c >= 'a' && c <= 'z') return 0x04 + (c - 'a');
    if (c >= 'A' && c <= 'Z') { *shift = true; return 0x04 + (c - 'A'); }
    if (c >= '1' && c <= '9') return 0x1E + (c - '1');
    if (c == '0') return 0x27;
    if (c == ' ') return 0x2C;
    if (c == '\n' || c == '\r') return 0x28;
    if (c == '\t') return 0x2B;
    if (c == '\b') return 0x2A;
    for (int i = 0; unsh[i]; i++) if (c == unsh[i]) return unsh_u[i];
    for (int i = 0; sh[i]; i++)   if (c == sh[i])   { *shift = true; return unsh_u[i]; }
    for (int i = 0; numsh[i]; i++) if (c == numsh[i]) {
        *shift = true; return i == 0 ? 0x27 : 0x1E + (i - 1);
    }
    return 0;
}

void hid_type_text(const char *s) {
    for (; *s; s++) {
        bool shift;
        uint8_t u = ascii_to_usage(*s, &shift);
        if (u) hid_tap(u, shift ? MOD_SHIFT : 0);
    }
}

typedef struct { const char *name; uint8_t usage; } name_t;
static const name_t s_keys_by_name[] = {
    {"enter",0x28},{"return",0x28},{"esc",0x29},{"escape",0x29},{"backspace",0x2A},
    {"tab",0x2B},{"space",0x2C},{"capslock",0x39},{"printscreen",0x46},{"prtsc",0x46},
    {"scrolllock",0x47},{"pause",0x48},{"insert",0x49},{"home",0x4A},{"pageup",0x4B},
    {"pgup",0x4B},{"delete",0x4C},{"del",0x4C},{"end",0x4D},{"pagedown",0x4E},{"pgdn",0x4E},
    {"right",0x4F},{"left",0x50},{"down",0x51},{"up",0x52},{"numlock",0x53},{"menu",0x65},
};
static const name_t s_mods_by_name[] = {
    {"ctrl",0x01},{"control",0x01},{"shift",0x02},{"alt",0x04},{"gui",0x08},
    {"win",0x08},{"super",0x08},{"cmd",0x08},{"meta",0x08},
};
static const name_t s_cons_by_name[] = {
    {"playpause",0xCD},{"next",0xB5},{"prev",0xB6},{"stop",0xB7},{"mute",0xE2},
    {"volup",0xE9},{"voldown",0xEA},
};

static int name_lookup(const name_t *t, size_t n, const char *s) {
    for (size_t i = 0; i < n; i++) if (!strcasecmp(t[i].name, s)) return t[i].usage;
    return -1;
}

bool hid_tap_named(const char *combo) {
    char buf[64];
    strlcpy(buf, combo, sizeof(buf));
    uint8_t mods = 0, usage = 0;
    char *save = NULL;
    for (char *tok = strtok_r(buf, "+ ", &save); tok; tok = strtok_r(NULL, "+ ", &save)) {
        int m = name_lookup(s_mods_by_name, sizeof(s_mods_by_name) / sizeof(name_t), tok);
        if (m >= 0) { mods |= m; continue; }
        int u = name_lookup(s_keys_by_name, sizeof(s_keys_by_name) / sizeof(name_t), tok);
        if (u < 0 && (tok[0] == 'f' || tok[0] == 'F') && atoi(tok + 1) >= 1 && atoi(tok + 1) <= 12)
            u = 0x3A + atoi(tok + 1) - 1;
        if (u < 0 && tok[1] == '\0') {
            bool sh; u = ascii_to_usage(tok[0], &sh);
            if (u) { if (sh) mods |= MOD_SHIFT; } else u = -1;
        }
        if (u <= 0) return false;
        usage = (uint8_t)u;
    }
    if (!usage && !mods) return false;
    hid_tap(usage, mods);
    return true;
}

bool hid_consumer_named(const char *name) {
    int u = name_lookup(s_cons_by_name, sizeof(s_cons_by_name) / sizeof(name_t), name);
    if (u < 0) return false;
    hid_consumer((uint16_t)u);
    return true;
}

// ---- sender task ------------------------------------------------------------

static bool wait_ready(uint8_t itf) {
    for (int i = 0; i < 40; i++) {                 // up to ~40 ms
        if (!tud_mounted() || s_quiesce) return false;
        if (tud_hid_n_ready(itf)) return true;
        vTaskDelay(1);
    }
    return false;
}

static void send_kbd(uint8_t extra_mods, uint8_t extra_key) {
    hid_keyboard_report_t r = { .modifier = (uint8_t)(s_mods | extra_mods) };
    memcpy(r.keycode, s_keys, 6);
    if (extra_key) {
        bool have = false;
        for (int i = 0; i < 6; i++) if (r.keycode[i] == extra_key) have = true;
        for (int i = 0; i < 6 && !have; i++) if (!r.keycode[i]) { r.keycode[i] = extra_key; have = true; }
    }
    if (wait_ready(ITF_KBD) && tud_hid_n_report(ITF_KBD, 0, &r, sizeof(r))) g_hid_reports++;
}

static void send_mouse(int8_t x, int8_t y, int8_t wheel, int8_t pan) {
    hid_mouse_report_t r = { .buttons = s_mbtn, .x = x, .y = y, .wheel = wheel, .pan = pan };
    if (wait_ready(ITF_MOUSE) && tud_hid_n_report(ITF_MOUSE, 0, &r, sizeof(r))) g_hid_reports++;
}

static inline int8_t clamp8(int v) { return v > 127 ? 127 : v < -127 ? -127 : (int8_t)v; }

// Send one report of pending motion. Returns true if anything was pending.
static bool flush_motion(void) {
    int dx, dy, wh, pn;
    portENTER_CRITICAL(&s_mux);
    dx = clamp8(s_dx); dy = clamp8(s_dy); wh = clamp8(s_wheel); pn = clamp8(s_pan);
    s_dx -= dx; s_dy -= dy; s_wheel -= wh; s_pan -= pn;
    portEXIT_CRITICAL(&s_mux);
    if (!dx && !dy && !wh && !pn) return false;
    send_mouse((int8_t)dx, (int8_t)dy, (int8_t)wh, (int8_t)pn);
    return true;
}

static void handle(const ev_t *e) {
    switch (e->type) {
    case EV_KEY:
        if (e->a >= 0xE0 && e->a <= 0xE7) {
            uint8_t bit = 1u << (e->a - 0xE0);
            if (e->v) s_mods |= bit; else s_mods &= ~bit;
        } else if (e->v) {
            bool have = false;
            for (int i = 0; i < 6; i++) if (s_keys[i] == e->a) have = true;
            for (int i = 0; i < 6 && !have; i++) if (!s_keys[i]) { s_keys[i] = e->a; have = true; }
        } else {
            for (int i = 0; i < 6; i++) if (s_keys[i] == e->a) s_keys[i] = 0;
        }
        send_kbd(0, 0);
        break;
    case EV_TAP:
        send_kbd((uint8_t)e->v, e->a);     // press (held keys/mods stay applied)
        send_kbd(0, 0);                    // release the tapped key
        break;
    case EV_MBTN:
        s_mbtn = e->a;
        send_mouse(0, 0, 0, 0);
        break;
    case EV_CONS: {
        uint16_t u = e->v;
        if (wait_ready(ITF_CONS) && tud_hid_n_report(ITF_CONS, 0, &u, 2)) g_hid_reports++;
        u = 0;
        if (wait_ready(ITF_CONS) && tud_hid_n_report(ITF_CONS, 0, &u, 2)) g_hid_reports++;
        break;
    }
    case EV_RELEASE:
        s_mods = 0; memset(s_keys, 0, sizeof(s_keys)); s_mbtn = 0;
        send_kbd(0, 0);
        send_mouse(0, 0, 0, 0);
        break;
    }
}

static void hid_task(void *arg) {
    (void)arg;
    ev_t e;
    for (;;) {
        if (s_quiesce) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        if (!tud_mounted()) {                       // nobody listening: drop everything
            while (xQueueReceive(s_q, &e, 0) == pdTRUE) {}
            portENTER_CRITICAL(&s_mux); s_dx = s_dy = s_wheel = s_pan = 0; portEXIT_CRITICAL(&s_mux);
            s_mods = 0; s_mbtn = 0; memset(s_keys, 0, sizeof(s_keys));
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (xQueueReceive(s_q, &e, 1) == pdTRUE) {   // 1 tick (1 ms at 1000 Hz); never 0 or the task spins
            // Keep order: motion queued before this key/click goes out first.
            for (int i = 0; i < 40 && flush_motion(); i++) {}
            handle(&e);
        } else {
            flush_motion();
        }
    }
}

void hid_dev_start(void) {
    s_q = xQueueCreate(128, sizeof(ev_t));
    xTaskCreate(hid_task, "hid", 3072, NULL, tskIDLE_PRIORITY + 5, NULL);
    ESP_LOGI(TAG, "HID sender started (keyboard + mouse + consumer)");
}

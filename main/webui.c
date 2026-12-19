// Gremlin — HTTP server: serves the web UI, a WebSocket (/ws) that carries live
// keyboard/mouse events, and a small REST API for scripts.
//
//   GET /                          the keyboard/trackpad page (setup page in AP mode)
//   GET /setup                     WiFi provisioning page (scan / join / WPS)
//   WS  /ws                        live input: "m dx dy", "w v h", "b mask",
//                                  "k usage 0|1", "t text", "c usage", "r", "p"
//   GET /api/type?s=TEXT           type text
//   GET /api/key?k=ctrl+alt+delete tap a key / combo   (&v=1|0 for hold/release usage=NUM)
//   GET /api/media?k=volup         media key (playpause next prev stop mute volup voldown)
//   GET /api/move?dx=&dy=          relative mouse move
//   GET /api/click?b=left|right|middle[&n=2]
//   GET /api/scroll?v=&h=          wheel / horizontal scroll
//   GET /api/release               release all keys and buttons
//   GET /api/status                JSON diagnostics
//   GET /api/log?from=N            firmware log since offset N (X-Next header = next offset)
//   GET /api/scan, /api/wifi/save, /api/wifi/forget, /api/wps/start   provisioning
//
// In setup (SoftAP) mode every unknown path 302s to the setup page — with the
// captive DNS in wifi_net.c that makes phones pop the portal open.
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include <sys/socket.h>
#include <unistd.h>
#include "tusb.h"
#include "hid_dev.h"
#include "wifi_net.h"
#include "log_buf.h"

static const char *TAG = "gremlin.web";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");
extern const char setup_html_start[] asm("_binary_setup_html_start");
extern const char setup_html_end[]   asm("_binary_setup_html_end");
extern const char ota_html_start[]   asm("_binary_ota_html_start");
extern const char ota_html_end[]     asm("_binary_ota_html_end");

void ota_register(httpd_handle_t srv);

static esp_err_t ota_page_get(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, ota_html_start, ota_html_end - ota_html_start - 1);
}

static esp_err_t setup_get(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, setup_html_start, setup_html_end - setup_html_start - 1);
}

static esp_err_t root_get(httpd_req_t *req) {
    // While provisioning, the root IS the setup page (captive portals land here).
    if (wifi_net_mode() == GREMLIN_NET_AP_SETUP) return setup_get(req);
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

// Captive portal: in setup mode, every unknown URL (Android /generate_204,
// iOS /hotspot-detect.html, Windows /connecttest.txt, ...) redirects to the
// setup page so the phone's sign-in sheet opens it.
static esp_err_t err_404(httpd_req_t *req, httpd_err_code_t err) {
    (void)err;
    if (wifi_net_mode() == GREMLIN_NET_AP_SETUP) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/setup");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_status(req, "404 Not Found");
    return httpd_resp_sendstr(req, "not found");
}

// httpd_query_key_value does not URL-decode; passwords need it.
static void url_decode(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') { *o++ = ' '; }
        else if (*s == '%' && s[1] && s[2]) {
            char hex[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(hex, NULL, 16);
            s += 2;
        } else *o++ = *s;
    }
    *o = '\0';
}

// Pull ?key= out of the query string; returns false if absent.
static bool qs_value(httpd_req_t *req, const char *key, char *out, size_t outlen) {
    char qs[256];
    if (httpd_req_get_url_query_str(req, qs, sizeof(qs)) != ESP_OK) return false;
    return httpd_query_key_value(qs, key, out, outlen) == ESP_OK;
}

static esp_err_t api_ok(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t api_bad(httpd_req_t *req, const char *why) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    char buf[96];
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", why);
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t type_get(httpd_req_t *req) {
    char qs[320], s[256];
    if (httpd_req_get_url_query_str(req, qs, sizeof(qs)) != ESP_OK ||
        httpd_query_key_value(qs, "s", s, sizeof(s)) != ESP_OK) return api_bad(req, "missing s");
    url_decode(s);
    hid_type_text(s);
    return api_ok(req);
}

static esp_err_t key_get(httpd_req_t *req) {
    char k[64], v[8];
    if (!qs_value(req, "k", k, sizeof(k))) return api_bad(req, "missing k");
    url_decode(k);
    if (qs_value(req, "v", v, sizeof(v))) {          // raw usage hold/release
        hid_key((uint8_t)atoi(k), atoi(v) != 0);
        return api_ok(req);
    }
    if (!hid_tap_named(k)) return api_bad(req, "unknown key");
    return api_ok(req);
}

static esp_err_t media_get(httpd_req_t *req) {
    char k[16];
    if (!qs_value(req, "k", k, sizeof(k))) return api_bad(req, "missing k");
    if (!hid_consumer_named(k)) return api_bad(req, "unknown media key");
    return api_ok(req);
}

static esp_err_t move_get(httpd_req_t *req) {
    char dx[12] = "0", dy[12] = "0";
    qs_value(req, "dx", dx, sizeof(dx));
    qs_value(req, "dy", dy, sizeof(dy));
    hid_move(atoi(dx), atoi(dy));
    return api_ok(req);
}

static esp_err_t click_get(httpd_req_t *req) {
    char b[12] = "left", n[8];
    qs_value(req, "b", b, sizeof(b));
    int count = qs_value(req, "n", n, sizeof(n)) ? atoi(n) : 1;
    if (count < 1) count = 1;
    if (count > 3) count = 3;
    uint8_t mask = !strcmp(b, "left") ? 1 : !strcmp(b, "right") ? 2 : !strcmp(b, "middle") ? 4 : 0;
    if (!mask) return api_bad(req, "b must be left|right|middle");
    for (int i = 0; i < count; i++) { hid_buttons(mask); hid_buttons(0); }
    return api_ok(req);
}

static esp_err_t scroll_get(httpd_req_t *req) {
    char v[12] = "0", h[12] = "0";
    qs_value(req, "v", v, sizeof(v));
    qs_value(req, "h", h, sizeof(h));
    hid_scroll(atoi(v), atoi(h));
    return api_ok(req);
}

static esp_err_t release_get(httpd_req_t *req) {
    hid_release_all();
    return api_ok(req);
}

// ---- WebSocket: live input --------------------------------------------------

static volatile int s_ws_fd = -1;

static esp_err_t ws_handler(httpd_req_t *req) {
    if (req->method == HTTP_GET) {                    // upgrade handshake done
        s_ws_fd = httpd_req_to_sockfd(req);
        return ESP_OK;
    }
    httpd_ws_frame_t f = { .type = HTTPD_WS_TYPE_TEXT };
    esp_err_t r = httpd_ws_recv_frame(req, &f, 0);
    if (r != ESP_OK) return r;
    if (f.len == 0 || f.len > 240) {
        // Drain/skip oversize frames by failing the socket (client reconnects).
        return f.len == 0 ? ESP_OK : ESP_FAIL;
    }
    uint8_t buf[256];
    f.payload = buf;
    r = httpd_ws_recv_frame(req, &f, f.len);
    if (r != ESP_OK) return r;
    buf[f.len] = 0;
    if (f.type != HTTPD_WS_TYPE_TEXT) return ESP_OK;

    const char *a = (const char *)buf + 2;
    int x = 0, y = 0;
    switch (buf[0]) {
    case 'm': if (sscanf(a, "%d %d", &x, &y) == 2) hid_move(x, y); break;
    case 'w': if (sscanf(a, "%d %d", &x, &y) == 2) hid_scroll(x, y); break;
    case 'b': hid_buttons((uint8_t)atoi(a)); break;
    case 'k': if (sscanf(a, "%d %d", &x, &y) == 2) hid_key((uint8_t)x, y != 0); break;
    case 't': if (f.len > 2) hid_type_text(a); break;
    case 'c': hid_consumer((uint16_t)atoi(a)); break;
    case 'r': hid_release_all(); break;
    default:  break;                                  // 'p' ping and unknown: ignore
    }
    return ESP_OK;
}

// A dropped WebSocket must never leave a key or button stuck down on the host.
static void sock_closed(httpd_handle_t hd, int fd) {
    (void)hd;
    if (fd == s_ws_fd) { s_ws_fd = -1; hid_release_all(); }
    close(fd);
}

// ---- WiFi provisioning endpoints ------------------------------------------

static esp_err_t scan_get(httpd_req_t *req) {
    static char json[2048];          // one at a time; httpd workers serialize on this
    wifi_net_scan_json(json, sizeof(json));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t wifi_save_get(httpd_req_t *req) {
    char ssid[64] = "", pass[96] = "";
    if (!qs_value(req, "ssid", ssid, sizeof(ssid))) return api_bad(req, "missing ssid");
    qs_value(req, "pass", pass, sizeof(pass));
    url_decode(ssid);
    url_decode(pass);
    if (!ssid[0]) return api_bad(req, "empty ssid");
    wifi_net_save_creds(ssid, pass);
    return api_ok(req);              // reply goes out before the AP drops (1.5 s)
}

static esp_err_t wifi_forget_get(httpd_req_t *req) {
    esp_err_t r = api_ok(req);       // answer first: the STA link is about to drop
    wifi_net_forget();
    return r;
}

static esp_err_t wps_start_get(httpd_req_t *req) {
    esp_err_t r = api_ok(req);       // answer first: the setup AP drops for WPS
    wifi_net_start_wps();
    return r;
}

// GET /api/log?from=N -> plain-text log bytes since offset N; X-Next = next offset.
static esp_err_t log_get(httpd_req_t *req) {
    char v[16];
    uint32_t from = qs_value(req, "from", v, sizeof(v)) ? (uint32_t)strtoul(v, NULL, 10) : 0;
    static char buf[3072];                       // httpd workers serialize on this
    uint32_t next;
    size_t n = log_buf_read(from, buf, sizeof(buf), &next);
    char hdr[16];
    snprintf(hdr, sizeof(hdr), "%lu", (unsigned long)next);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "X-Next", hdr);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, buf, n);
}

static esp_err_t status_get(httpd_req_t *req) {
    char ip[16] = "";
    int rssi = 0;
    wifi_net_up(ip, &rssi);
    static const char *mode_names[] = { "sta", "setup", "wps" };
    static const char *wps_names[]  = { "idle", "connecting", "connected", "failed" };
    char body[400];
    snprintf(body, sizeof(body),
        "{\"mounted\":%d,\"ip\":\"%s\",\"rssi\":%d,"
        "\"mode\":\"%s\",\"ssid\":\"%s\",\"hostname\":\"" GREMLIN_HOSTNAME "\","
        "\"wps\":\"%s\",\"wps_remaining\":%d,"
        "\"reports\":%lu,\"dropped\":%lu,\"leds\":%u,\"free_heap\":%u}",
        tud_mounted() ? 1 : 0, ip, rssi,
        mode_names[wifi_net_mode()], wifi_net_ssid(),
        wps_names[wifi_net_wps_state()], wifi_net_wps_remaining(),
        (unsigned long)g_hid_reports, (unsigned long)g_hid_dropped,
        (unsigned)g_hid_leds, (unsigned)esp_get_free_heap_size());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

void webui_start(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.lru_purge_enable = true;
    cfg.max_uri_handlers = 24;   // the default (8) silently drops registrations
    cfg.close_fn = sock_closed;  // release stuck keys when the WebSocket drops
    cfg.stack_size = 8192;       // OTA + JSON handlers need more than the 4 KB default
    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        return;
    }
    static const httpd_uri_t uris[] = {
        { .uri = "/",                .method = HTTP_GET, .handler = root_get },
        { .uri = "/setup",           .method = HTTP_GET, .handler = setup_get },
        { .uri = "/ota",             .method = HTTP_GET, .handler = ota_page_get },
        { .uri = "/ws",              .method = HTTP_GET, .handler = ws_handler, .is_websocket = true },
        { .uri = "/api/type",        .method = HTTP_GET, .handler = type_get },
        { .uri = "/api/key",         .method = HTTP_GET, .handler = key_get },
        { .uri = "/api/media",       .method = HTTP_GET, .handler = media_get },
        { .uri = "/api/move",        .method = HTTP_GET, .handler = move_get },
        { .uri = "/api/click",       .method = HTTP_GET, .handler = click_get },
        { .uri = "/api/scroll",      .method = HTTP_GET, .handler = scroll_get },
        { .uri = "/api/release",     .method = HTTP_GET, .handler = release_get },
        { .uri = "/api/status",      .method = HTTP_GET, .handler = status_get },
        { .uri = "/api/log",         .method = HTTP_GET, .handler = log_get },
        { .uri = "/api/scan",        .method = HTTP_GET, .handler = scan_get },
        { .uri = "/api/wifi/save",   .method = HTTP_GET, .handler = wifi_save_get },
        { .uri = "/api/wifi/forget", .method = HTTP_GET, .handler = wifi_forget_get },
        { .uri = "/api/wps/start",   .method = HTTP_GET, .handler = wps_start_get },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++)
        httpd_register_uri_handler(srv, &uris[i]);
    ota_register(srv);
    httpd_register_err_handler(srv, HTTPD_404_NOT_FOUND, err_404);
    ESP_LOGI(TAG, "web UI up on port %d", cfg.server_port);
}

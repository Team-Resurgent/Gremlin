// Gremlin — ESP_LOG ring buffer (see log_buf.h).
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "log_buf.h"

#define RING_SIZE 8192

static char s_ring[RING_SIZE];
static uint32_t s_total;                       // absolute bytes ever written
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_prev;

// Runs inside whatever task logged (often a small-stack one such as the event
// loop), so keep the stack footprint tiny: one buffer, ANSI stripped in place.
static int hook(const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    char line[128];
    int n = vsnprintf(line, sizeof(line), fmt, ap2);
    va_end(ap2);
    if (n < 0) n = 0;
    if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;
    int o = 0;
    for (int i = 0; i < n; i++) {
        if (line[i] == 0x1b) {                    // drop ESC [ ... m colour codes
            while (i < n && line[i] != 'm') i++;
            continue;
        }
        line[o++] = line[i];
    }
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < o; i++) s_ring[(s_total + i) % RING_SIZE] = line[i];
    s_total += o;
    portEXIT_CRITICAL(&s_mux);
    return s_prev ? s_prev(fmt, ap) : n;
}

void log_buf_init(void) { s_prev = esp_log_set_vprintf(hook); }

size_t log_buf_read(uint32_t from, char *out, size_t outlen, uint32_t *next) {
    portENTER_CRITICAL(&s_mux);
    uint32_t total = s_total;
    uint32_t oldest = total > RING_SIZE ? total - RING_SIZE : 0;
    if (from < oldest || from > total) from = oldest;
    size_t n = total - from;
    if (n > outlen) n = outlen;
    for (size_t i = 0; i < n; i++) out[i] = s_ring[(from + i) % RING_SIZE];
    *next = from + n;
    portEXIT_CRITICAL(&s_mux);
    return n;
}

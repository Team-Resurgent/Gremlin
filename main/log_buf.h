// Gremlin — captures ESP_LOG output into a ring buffer so the web UI can show it.
#pragma once
#include <stddef.h>
#include <stdint.h>

// Install the log hook (call first thing in app_main). UART output is kept.
void log_buf_init(void);

// Copy log bytes starting at absolute offset `from` into out (max outlen).
// If `from` is older than what's still buffered, starts at the oldest byte.
// Returns bytes copied; *next is the offset to pass next time.
size_t log_buf_read(uint32_t from, char *out, size_t outlen, uint32_t *next);

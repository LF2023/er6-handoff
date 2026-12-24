// er6_web.h — minimal READ-ONLY SoftAP diagnostics HTTP server (GET only).
#ifndef ER6_WEB_H
#define ER6_WEB_H

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ER6_DIAG_MAX 16384

// Start the read-only HTTP server on the ER6-Setup SoftAP (port 80).
// Only GET /, /api/status, /api/log, /api/diag are registered; no write handlers exist.
esp_err_t er6_web_start(void);

// Implemented in main.c. Render current installer flags as plain text (read-only snapshot).
void er6_live_status_text(char *out, size_t cap);

// Implemented in main.c. Copy the latest in-RAM diagnostic snapshot (raw probe responses).
// Returns bytes copied (0 if no snapshot yet); dst is always NUL-terminated when cap > 0.
size_t er6_diag_copy(char *dst, size_t cap);

#ifdef __cplusplus
}
#endif
#endif

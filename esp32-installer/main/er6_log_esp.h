// er6_log_esp.h — ESP32-S3 installer glue for the portable Flash run log core.
// Thin layer: esp_partition backend, mutex-protected lifecycle helpers, UART0 line console.
#ifndef ER6_LOG_ESP_H
#define ER6_LOG_ESP_H

#include <stdbool.h>
#include "er6_log.h"

#ifdef __cplusplus
extern "C" {
#endif

// Safe to call early: finds the 'er6log' data partition and initialises the store.
// Never aborts on failure; the run log is simply disabled and the installer continues.
void er6_log_esp_init(void);

// Optional known-secret literal (e.g. the configured Wi-Fi SSID/password). Bounded, ignored if full.
void er6_log_esp_add_known_secret(const char *secret);

// Begin the single boot/installer run record (seq = max retained history + 1).
void er6_log_esp_start_run(void);

// Append one sanitized log line (newline added). Thread-safe; no-op when disabled/sealed.
void er6_log_esp_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Seal the current run as NORMAL after a successful install / already-installed outcome.
// Returns true only if an active run was actually sealed NORMAL.
bool er6_log_esp_finish_normal(void);

// Flush + write a redacted ERROR summary + seal ERROR (immediate). Takes printf-style summary.
void er6_log_esp_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Start the UART0 line-command task (LIST/LATEST/GET/EXPORT/CLEAR/HELP/PING/VERSION).
void er6_log_esp_start_console(void);

bool er6_log_esp_ready(void);

// Read-only render for the local HTTP diagnostics endpoint (same redacted text as UART).
// op = "list" | "latest" | "export" | "get" (uses seq). Thread-safe via the console mutex;
// never writes or erases Flash. On ER6_LOG_OK, *out is malloc'ed NUL-terminated text (free()).
er6_log_err_t er6_log_esp_read_render(const char *op, uint32_t seq, char **out, size_t *out_len);

// Install-outcome recovery across boots. These helpers use the existing er6log
// partition as append-only evidence; they never repartition, erase NVS or remove
// old history. Markers are written into the active run as:
//   ER6_INSTALL_STATE=<NOT_EXECUTED|FAILED|SUCCESS|UNKNOWN> phase=...
// mark_install_state returns true only after append AND flush succeeded.
bool er6_log_esp_mark_install_state(const char *state, const char *detail);

typedef enum {
    ER6_PREV_INSTALL_NONE = 0,
    ER6_PREV_INSTALL_NOT_EXECUTED,
    ER6_PREV_INSTALL_FAILED,
    ER6_PREV_INSTALL_SUCCESS,
    ER6_PREV_INSTALL_UNKNOWN
} er6_prev_install_state_t;

// Call after er6_log_esp_init() and before er6_log_esp_start_run(): inspect the
// latest retained record and return its last install-state marker. Unsealed
// records that already reached a marker other than NOT_EXECUTED are UNKNOWN.
er6_prev_install_state_t er6_log_esp_previous_install_state(void);

#ifdef __cplusplus
}
#endif
#endif

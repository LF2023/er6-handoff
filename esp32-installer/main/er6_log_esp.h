// er6_log_esp.h — ESP32-S3 installer glue for the portable Flash run log core.
// Thin layer: esp_partition backend, mutex-protected lifecycle helpers, UART0 line console.
#ifndef ER6_LOG_ESP_H
#define ER6_LOG_ESP_H

#include <stdbool.h>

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
void er6_log_esp_finish_normal(void);

// Flush + write a redacted ERROR summary + seal ERROR (immediate). Takes printf-style summary.
void er6_log_esp_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Start the UART0 line-command task (LIST/LATEST/GET/EXPORT/CLEAR/HELP/PING/VERSION).
void er6_log_esp_start_console(void);

bool er6_log_esp_ready(void);

#ifdef __cplusplus
}
#endif
#endif

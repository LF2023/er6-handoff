// er6_log_esp.c — ESP32-S3 port glue for er6_log: esp_partition backend, boot/install lifecycle,
// UART0 line console. All public helpers are failure-tolerant: they never abort the installer.
#include "er6_log_esp.h"
#include "er6_log.h"

#include "esp_partition.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/uart.h"
#include "soc/uart_pins.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>

#define ER6_LOG_ESP_TAG "er6-log"
#define ER6_LOG_ESP_SUBTYPE 0x40
#define ER6_LOG_CONSOLE_STACK 8192

static const esp_partition_t *s_part = NULL;
static er6_log_store_t s_store;
static er6_log_session_t *s_session = NULL;
static SemaphoreHandle_t s_mutex = NULL;
static bool s_ready = false;
static bool s_uart_driver_installed = false;
static bool s_rx_first_logged = false;

static void log_lock(void) { if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY); }
static void log_unlock(void) { if (s_mutex) xSemaphoreGive(s_mutex); }

static int part_read(void *ctx, uint32_t addr, void *dst, size_t len) {
    const esp_partition_t *p = (const esp_partition_t *)ctx;
    return esp_partition_read(p, (size_t)addr, dst, len) == ESP_OK ? 0 : -1;
}
static int part_program(void *ctx, uint32_t addr, const void *src, size_t len) {
    const esp_partition_t *p = (const esp_partition_t *)ctx;
    return esp_partition_write(p, (size_t)addr, src, len) == ESP_OK ? 0 : -1;
}
static int part_erase(void *ctx, uint32_t slot) {
    const esp_partition_t *p = (const esp_partition_t *)ctx;
    return esp_partition_erase_range(p, (size_t)slot * 4096u, 4096u) == ESP_OK ? 0 : -1;
}

// No RTC/SNTP in this installer: until a wall clock is obviously set (time > 2001),
// start_ms is milliseconds since boot (displayed as 1970-01-01 + uptime UTC).
static int64_t esp_now_ms(void) {
    time_t t = time(NULL);
    int64_t us = (int64_t)esp_timer_get_time();
    if (t > 1000000000) return (int64_t)t * 1000 + (us / 1000) % 1000;
    return us / 1000;
}

void er6_log_esp_init(void) {
    if (s_mutex == NULL) s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) { ESP_LOGW(ER6_LOG_ESP_TAG, "mutex alloc failed; flash run log disabled"); return; }
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)ER6_LOG_ESP_SUBTYPE, "er6log");
    if (s_part == NULL) {
        ESP_LOGW(ER6_LOG_ESP_TAG, "partition 'er6log' not found; flash run log disabled");
        return;
    }
    if (s_part->size != ER6_LOG_TOTAL_SIZE) {
        ESP_LOGW(ER6_LOG_ESP_TAG, "partition 'er6log' size %u != %u; disabled",
                 (unsigned)s_part->size, (unsigned)ER6_LOG_TOTAL_SIZE);
        return;
    }
    er6_log_flash_ops_t ops;
    ops.ctx = (void *)s_part;
    ops.read = part_read; ops.program = part_program; ops.erase_sector = part_erase;
    er6_log_store_init(&s_store, &ops);
    s_ready = true;
}

bool er6_log_esp_ready(void) { return s_ready; }

// ---------------------------------------------------------------------------
// Install-outcome persistence (same er6log partition, append-only text marker).
// No new partition, no erase, no NVS access: only append to the active run.
// ---------------------------------------------------------------------------
static bool install_state_name_valid(const char *state) {
    return state != NULL && (strcmp(state, "NOT_EXECUTED") == 0 ||
                             strcmp(state, "FAILED") == 0 ||
                             strcmp(state, "SUCCESS") == 0 ||
                             strcmp(state, "UNKNOWN") == 0);
}

static er6_prev_install_state_t prev_state_from_name(const char *name) {
    if (name == NULL || name[0] == 0) return ER6_PREV_INSTALL_NONE;
    if (strcmp(name, "NOT_EXECUTED") == 0) return ER6_PREV_INSTALL_NOT_EXECUTED;
    if (strcmp(name, "FAILED") == 0) return ER6_PREV_INSTALL_FAILED;
    if (strcmp(name, "SUCCESS") == 0) return ER6_PREV_INSTALL_SUCCESS;
    if (strcmp(name, "UNKNOWN") == 0) return ER6_PREV_INSTALL_UNKNOWN;
    return ER6_PREV_INSTALL_UNKNOWN;   // malformed marker: fail closed
}

// Find the last complete line-prefixed marker in a sanitized text/summary buffer.
static bool last_install_state_marker(const char *text, char *out, size_t cap) {
    if (out == NULL || cap == 0) return false;
    out[0] = 0;
    if (text == NULL) return false;
    static const char needle[] = "ER6_INSTALL_STATE=";
    const size_t nl = sizeof(needle) - 1;
    bool found = false;
    const char *p = text;
    while ((p = strstr(p, needle)) != NULL) {
        if (p != text && p[-1] != '\n' && p[-1] != '\r') { p += nl; continue; }
        const char *q = p + nl;
        size_t n = 0;
        while (q[n] && q[n] != '\n' && q[n] != '\r' && q[n] != ' ' && q[n] != '\t' && q[n] != '=' && n < 31) n++;
        if (n > 0 && n < cap) { memcpy(out, q, n); out[n] = 0; found = true; }
        p = q + n;
    }
    return found;
}

bool er6_log_esp_mark_install_state(const char *state, const char *detail) {
    if (!s_ready || !install_state_name_valid(state)) return false;
    char buf[384];
    int n = snprintf(buf, sizeof(buf), "ER6_INSTALL_STATE=%s", state);
    if (n < 0 || n >= (int)sizeof(buf)) return false;
    if (detail != NULL && detail[0] != 0) {
        int m = snprintf(buf + n, sizeof(buf) - (size_t)n, " %s", detail);
        if (m < 0 || n + m >= (int)sizeof(buf) - 1) return false;
        n += m;
    }
    if (n > (int)sizeof(buf) - 2) return false;
    buf[n++] = '\n';
    buf[n] = 0;
    bool ok = false;
    log_lock();
    if (s_ready && s_session != NULL) {
        er6_log_err_t e = er6_log_session_append_n(s_session, buf, (size_t)n);
        if (e == ER6_LOG_OK) e = er6_log_session_flush(s_session);
        ok = (e == ER6_LOG_OK && !s_session->truncated);   // a dropped marker is not durable
    }
    log_unlock();
    return ok;
}

static er6_prev_install_state_t classify_record_view(const er6_log_view_t *v,
                                                        const char *body, const char *summary) {
    if (v == NULL) return ER6_PREV_INSTALL_UNKNOWN;
    if (v->state == ER6_LOG_ST_CORRUPT) return ER6_PREV_INSTALL_UNKNOWN;
    char name[32] = "";
    char summary_name[32] = "";
    (void)last_install_state_marker(body, name, sizeof(name));
    if (last_install_state_marker(summary, summary_name, sizeof(summary_name)))
        snprintf(name, sizeof(name), "%s", summary_name);   // summary is written later
    er6_prev_install_state_t p = prev_state_from_name(name);
    if (p == ER6_PREV_INSTALL_NONE) return ER6_PREV_INSTALL_NONE;
    if (v->state == ER6_LOG_ST_NORMAL)
        return p == ER6_PREV_INSTALL_SUCCESS ? ER6_PREV_INSTALL_SUCCESS : ER6_PREV_INSTALL_UNKNOWN;
    if (v->state == ER6_LOG_ST_ERROR)
        return p == ER6_PREV_INSTALL_SUCCESS ? ER6_PREV_INSTALL_UNKNOWN : p;
    if (v->state == ER6_LOG_ST_RUNNING || v->state == ER6_LOG_ST_POWER_LOSS) {
        if (p == ER6_PREV_INSTALL_NOT_EXECUTED) return ER6_PREV_INSTALL_NOT_EXECUTED;
        return ER6_PREV_INSTALL_UNKNOWN;
    }
    return ER6_PREV_INSTALL_UNKNOWN;
}

// Read a rooted record and classify it. Must be called with log_lock held.
static er6_prev_install_state_t classify_seq_locked(uint32_t seq) {
    er6_log_view_t v;
    char *body = NULL;
    char *summary = NULL;
    er6_log_err_t e = er6_log_store_read_seq(&s_store, seq, &v, &body, &summary);
    if (e != ER6_LOG_OK) { free(body); free(summary); return ER6_PREV_INSTALL_UNKNOWN; }
    er6_prev_install_state_t p = classify_record_view(&v, body, summary);
    free(body); free(summary);
    return p;
}

er6_prev_install_state_t er6_log_esp_previous_install_state(void) {
    if (!s_ready) return ER6_PREV_INSTALL_UNKNOWN;   // no durable store => fail closed, never allow write
    er6_log_view_t views[ER6_LOG_SLOT_COUNT];
    bool is_rec[ER6_LOG_SLOT_COUNT];
    int top = -1;
    log_lock();
    for (int i = 0; i < (int)ER6_LOG_SLOT_COUNT; i++) {
        is_rec[i] = false;
        er6_log_err_t e = er6_log_inspect(&s_store, i, &views[i]);
        if (e != ER6_LOG_OK) { log_unlock(); return ER6_PREV_INSTALL_UNKNOWN; }
        // A bad header leaves no trustworthy seq; fail closed instead of silently
        // falling back to an older valid record. Same for a latest corrupt payload.
        if (views[i].kind == ER6_LOG_KIND_INVALID || views[i].state == ER6_LOG_ST_CORRUPT) {
            log_unlock(); return ER6_PREV_INSTALL_UNKNOWN;
        }
        if (views[i].kind == ER6_LOG_KIND_RECORD) {
            is_rec[i] = true;
            if (top < 0 || views[i].seq > views[top].seq) top = i;
        }
    }
    if (top < 0) { log_unlock(); return ER6_PREV_INSTALL_NONE; }
    er6_prev_install_state_t p = classify_seq_locked(views[top].seq);
    if (p == ER6_PREV_INSTALL_NONE &&
        (views[top].state == ER6_LOG_ST_RUNNING || views[top].state == ER6_LOG_ST_POWER_LOSS)) {
        // A reset after start_run() but before the carry-forward UNKNOWN marker was
        // written leaves an unmarked unsealed top record. Look at the next-highest
        // retained records; if the last actual marker was UNKNOWN, keep the latch.
        uint32_t limit = views[top].seq;
        for (;;) {
            int cand = -1;
            for (int i = 0; i < (int)ER6_LOG_SLOT_COUNT; i++) {
                if (!is_rec[i] || views[i].seq >= limit) continue;
                if (cand < 0 || views[i].seq > views[cand].seq) cand = i;
            }
            if (cand < 0) break;
            er6_prev_install_state_t cp = classify_seq_locked(views[cand].seq);
            if (cp != ER6_PREV_INSTALL_NONE) { log_unlock(); return cp; }
            limit = views[cand].seq;
        }
    }
    log_unlock();
    return p;
}
void er6_log_esp_add_known_secret(const char *secret) {
    if (!s_ready || secret == NULL || secret[0] == '\0') return;
    log_lock();
    if (s_ready) (void)er6_log_store_add_known_secret(&s_store, secret);
    log_unlock();
}

void er6_log_esp_start_run(void) {
    if (!s_ready) return;
    log_lock();
    if (s_ready && s_session == NULL) {
        er6_log_session_t *s = NULL;
        er6_log_err_t e = er6_log_store_begin_run(&s_store, esp_now_ms(), &s);
        if (e == ER6_LOG_OK && s != NULL) s_session = s;
        else ESP_LOGW(ER6_LOG_ESP_TAG, "begin_run failed (%d); flash run log disabled for this boot", (int)e);
    }
    log_unlock();
}

void er6_log_esp_note(const char *fmt, ...) {
    if (!s_ready || fmt == NULL) return;
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = '\0';
    if (len + 1 >= sizeof(buf)) len = sizeof(buf) - 2;
    buf[len] = '\n'; buf[len + 1] = '\0';
    log_lock();
    if (s_ready && s_session != NULL) {
        er6_log_err_t e = er6_log_session_append_n(s_session, buf, len + 1);
        if (e == ER6_LOG_OK) {
            // Persist each note immediately: released complete-line bytes would otherwise sit in
            // the sanitized pending buffer (<512 B) until finish/FAIL, and a power loss would
            // lose the whole boot/install progress body (observed on real hardware: 0 B POWER_LOSS).
            e = er6_log_session_flush(s_session);
            if (e != ER6_LOG_OK) ESP_LOGW(ER6_LOG_ESP_TAG, "note flush failed (%d)", (int)e);
        }
    }
    log_unlock();
}

bool er6_log_esp_finish_normal(void) {
    if (!s_ready) return false;
    bool ok = false;
    log_lock();
    if (s_session != NULL) {
        er6_log_session_t *s = s_session; s_session = NULL;
        er6_log_err_t e = er6_log_session_finish(s);
        ok = (e == ER6_LOG_OK);
        if (e != ER6_LOG_OK) ESP_LOGW(ER6_LOG_ESP_TAG, "finish failed (%d)", (int)e);
        er6_log_session_free(s);
    }
    log_unlock();
    return ok;
}

void er6_log_esp_fail(const char *fmt, ...) {
    if (!s_ready || fmt == NULL) return;
    char sum[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(sum, sizeof(sum), fmt, ap);
    va_end(ap);
    log_lock();
    if (s_session != NULL) {
        er6_log_session_t *s = s_session; s_session = NULL;
        er6_log_err_t e = er6_log_session_fail(s, sum);
        if (e != ER6_LOG_OK) ESP_LOGW(ER6_LOG_ESP_TAG, "fail() failed (%d)", (int)e);
        er6_log_session_free(s);
    }
    log_unlock();
}

// ---------------------------------------------------------------------------
// UART0 line console (stdin is ESP-IDF console VFS -> /dev/uart/0, 115200)
// Reads never write flash; only CLEAR (explicit, refuses mid-run) erases.
// ---------------------------------------------------------------------------
static void con_write(const char *s, size_t n) {
    size_t off = 0;
    unsigned calls = 0;
    unsigned fails = 0;
    while (off < n) {
        size_t chunk = n - off;
        if (chunk > 256u) chunk = 256u;   // bounded write: let other tasks/logs run during long exports
        ssize_t w;
        if (s_uart_driver_installed) {
            // After uart_driver_install() the console VFS stdout write() path no longer emits
            // (ESP_LOG still does), so console replies go through the same driver as RX.
            // With tx_buffer_size == 0 uart_write_bytes() blocks per call until the chunk is
            // sent and returns the number of bytes queued (or -1 on error).
            int r = uart_write_bytes(UART_NUM_0, s + off, (uint32_t)chunk);
            if (r <= 0) { if (++fails >= 5u) break; vTaskDelay(pdMS_TO_TICKS(2)); continue; }
            w = (ssize_t)r; fails = 0;
        } else {
            w = write(STDOUT_FILENO, s + off, chunk);
            if (w < 0 && (errno == EINTR || errno == EAGAIN)) { vTaskDelay(pdMS_TO_TICKS(2)); continue; }
            if (w <= 0) break;
        }
        off += (size_t)w;
        calls++;
        if ((calls & 7u) == 0u) vTaskDelay(1);
    }
}
static void con_str(const char *s) { con_write(s, strlen(s)); }

// Map core error codes to distinct console replies (NOMEM is not reported as IO).
static void con_error(er6_log_err_t e, const char *what) {
    char m[128];
    const char *code = "ERR IO";
    const char *detail = "flash log I/O failed";
    switch (e) {
        case ER6_LOG_ERR_NOMEM: code = "ERR NOMEM"; detail = "out of memory"; break;
        case ER6_LOG_ERR_INTERNAL: code = "ERR INTERNAL"; detail = "internal error"; break;
        case ER6_LOG_ERR_EMIT: code = "ERR EMIT"; detail = "output failed"; break;
        case ER6_LOG_ERR_INVALID: code = "ERR INVALID"; detail = "invalid state"; break;
        default: break;
    }
    snprintf(m, sizeof(m), "%s %s (%s, err=%d)\n", code, what, detail, (int)e);
    con_str(m);
}

static const char ER6_LOG_HELP_TEXT[] =
    "可用命令（一行一条；可加 ER6LOG 前缀；大小写不敏感）：\n"
    "  ER6LOG LIST              列出最多 5 条保留历史（RUNNING 另列，最多 +1）\n"
    "  ER6LOG LATEST            读取保留集中序号最大的记录\n"
    "  ER6LOG GET <seq>         按序号读取指定记录\n"
    "  ER6LOG EXPORT            导出全部可见历史（含 RUNNING）\n"
    "  ER6LOG CLEAR             清除历史（UNKNOWN 未决时拒绝；运行中返回 ERR BUSY）\n"
    "  ER6LOG HELP / PING / VERSION\n"
    "读取命令不写 Flash；LIST/LATEST/GET/EXPORT 输出已脱敏文本。\n";

static int con_emit_buf(void *ctx, const char *d, size_t n) {
    er6_buf_t *b = (er6_buf_t *)ctx;
    return er6_buf_append(b, d, n) == 0 ? 0 : -1;
}
static int cisame_n(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x == '\0' || y == '\0') return 0;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return 1;
}

// Read-only rendering for the local HTTP diagnostics endpoint. Reuses the same core read
// calls and redacted renderers as the UART console, under the same mutex. Never writes,
// clears or erases Flash. On ER6_LOG_OK the caller owns *out (free after sending).
er6_log_err_t er6_log_esp_read_render(const char *op, uint32_t seq, char **out, size_t *out_len) {
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (out == NULL || op == NULL) return ER6_LOG_ERR_INVALID;
    if (!s_ready) return ER6_LOG_ERR_INVALID;
    er6_buf_t b; er6_buf_init(&b);
    er6_log_err_t e;
    log_lock();
    if (strcmp(op, "list") == 0) e = er6_log_store_list(&s_store, con_emit_buf, &b);
    else if (strcmp(op, "latest") == 0) e = er6_log_store_latest(&s_store, con_emit_buf, &b);
    else if (strcmp(op, "export") == 0) e = er6_log_store_export(&s_store, con_emit_buf, &b);
    else if (strcmp(op, "get") == 0) e = er6_log_store_get(&s_store, seq, con_emit_buf, &b);
    else e = ER6_LOG_ERR_INVALID;
    log_unlock();
    if (e != ER6_LOG_OK) { er6_buf_free(&b); return e; }
    size_t n = b.len;
    char *s = er6_buf_detach(&b);
    if (!s) return ER6_LOG_ERR_NOMEM;
    *out = s;
    if (out_len) *out_len = n;
    return ER6_LOG_OK;
}

static void er6_log_console_handle_line(char *line) {
    if (!s_ready) { con_str("ERR NOT_READY flash log partition unavailable\n"); return; }
    while (*line == ' ' || *line == '\t') line++;
    char *end = line + strlen(line);
    while (end > line && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) *--end = '\0';
    if (*line == '\0') return;
    if (cisame_n(line, "er6log", 6) && (line[6] == '\0' || line[6] == ' ' || line[6] == '\t')) {
        line += 6;
        while (*line == ' ' || *line == '\t') line++;
        if (*line == '\0') { con_str(ER6_LOG_HELP_TEXT); return; }
    }
    char *cmd = line;
    char *rest = line;
    while (*rest && *rest != ' ' && *rest != '\t') rest++;
    if (*rest) { *rest++ = '\0'; while (*rest == ' ' || *rest == '\t') rest++; }
    for (char *p = cmd; *p; p++) if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 32);

    if (strcmp(cmd, "HELP") == 0) { con_str(ER6_LOG_HELP_TEXT); return; }
    if (strcmp(cmd, "PING") == 0) { con_str("OK PONG er6-flashlog-c/1.2\n"); return; }
    if (strcmp(cmd, "VERSION") == 0) { con_str("OK VERSION er6-flashlog-c 1.2 slots=5+1 sector=4096 baud=115200\n"); return; }

    if (strcmp(cmd, "LIST") == 0 || strcmp(cmd, "LATEST") == 0 || strcmp(cmd, "EXPORT") == 0) {
        er6_buf_t out; er6_buf_init(&out);
        log_lock();
        er6_log_err_t e;
        if (cmd[0] == 'L' && cmd[1] == 'I') e = er6_log_store_list(&s_store, con_emit_buf, &out);
        else if (cmd[0] == 'L') e = er6_log_store_latest(&s_store, con_emit_buf, &out);
        else e = er6_log_store_export(&s_store, con_emit_buf, &out);
        log_unlock();
        if (e == ER6_LOG_OK) con_write(out.data ? out.data : "", out.len);
        else if (e == ER6_LOG_ERR_NOT_FOUND) con_str("ERR EMPTY no active log records\n");
        else con_error(e, (cmd[0] == 'L' && cmd[1] == 'I') ? "LIST" : (cmd[0] == 'L' ? "LATEST" : "EXPORT"));
        er6_buf_free(&out);
        return;
    }

    if (strcmp(cmd, "GET") == 0) {
        if (*rest == '\0') { con_str("ERR BAD_ARG usage: GET <seq>\n"); return; }
        char *ep = NULL; errno = 0;
        unsigned long v = strtoul(rest, &ep, 10);
        if (ep == rest || errno != 0 || v == 0 || v > 0xFFFFFFFFul) { con_str("ERR BAD_ARG seq must be a positive integer\n"); return; }
        while (ep && (*ep == ' ' || *ep == '\t')) ep++;
        if (ep && *ep != '\0') { con_str("ERR BAD_ARG seq must be a positive integer\n"); return; }
        er6_buf_t out; er6_buf_init(&out);
        log_lock(); er6_log_err_t e = er6_log_store_get(&s_store, (uint32_t)v, con_emit_buf, &out); log_unlock();
        if (e == ER6_LOG_OK) con_write(out.data ? out.data : "", out.len);
        else if (e == ER6_LOG_ERR_NOT_FOUND) { char m[96]; snprintf(m, sizeof(m), "ERR NOT_FOUND no active log with seq %lu\n", v); con_str(m); }
        else con_error(e, "GET");
        er6_buf_free(&out);
        return;
    }

    if (strcmp(cmd, "CLEAR") == 0) {
        if (*rest != '\0') { con_str("ERR BAD_ARG usage: CLEAR (no arguments)\n"); return; }
        // Never let log housekeeping erase the only durable UNKNOWN latch.
        if (er6_log_esp_previous_install_state() == ER6_PREV_INSTALL_UNKNOWN) {
            con_str("ERR LOCKED UNKNOWN install state; CLEAR refused\n");
            return;
        }
        uint32_t removed = 0;
        log_lock(); er6_log_err_t e = er6_log_store_clear(&s_store, &removed); log_unlock();
        if (e == ER6_LOG_OK) { char m[64]; snprintf(m, sizeof(m), "OK CLEARED %u records\n", (unsigned)removed); con_str(m); }
        else if (e == ER6_LOG_ERR_BUSY) con_str("ERR BUSY run is in progress; CLEAR refused\n");
        else con_error(e, "CLEAR");
        return;
    }

    con_str("ERR UNKNOWN_CMD type ER6LOG HELP\n");
}

static void er6_log_console_task(void *arg) {
    (void)arg;
    char line[256];
    size_t len = 0;
    int too_long = 0;
    for (;;) {
        char tmp[48];
        ssize_t n;
        if (s_uart_driver_installed) {
            n = (ssize_t)uart_read_bytes(UART_NUM_0, tmp, sizeof(tmp), pdMS_TO_TICKS(20));
        } else {
            n = read(STDIN_FILENO, tmp, sizeof(tmp));
        }
        if (n > 0) {
            if (!s_rx_first_logged) { s_rx_first_logged = true; ESP_LOGI(ER6_LOG_ESP_TAG, "UART0 RX active: received first chunk (%d bytes)", (int)n); }
            for (ssize_t i = 0; i < n; i++) {
                char ch = tmp[i];
                if (ch == '\r') continue;
                if (ch == '\n') {
                    if (too_long) con_str("ERR LINE_TOO_LONG max 255 bytes\n");
                    else if (len > 0) { line[len] = '\0'; ESP_LOGI(ER6_LOG_ESP_TAG, "UART0 RX line: %u bytes", (unsigned)len); er6_log_console_handle_line(line); }
                    len = 0; too_long = 0;
                    continue;
                }
                if (!too_long) {
                    if (len < sizeof(line) - 1) line[len++] = ch;
                    else too_long = 1;
                }
            }
        } else if (!s_uart_driver_installed) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

void er6_log_esp_start_console(void) {
    if (s_mutex == NULL) return;
    // Real-hardware fix (2nd iteration): the IDF console startup only sets UART0 TX baud via the
    // ROM helper; on this board the default RX route/receiver was not usable as-is (both the
    // stdin VFS read and driver-install-only RX got zero bytes). Explicitly configure 115200 8N1
    // and route TX=GPIO43 / RX=GPIO44, then install the RX driver. We do NOT switch the VFS TX
    // path to uart_vfs_dev_use_driver: stdout/ESP_LOG keeps using the console VFS (proven on COM7).
    if (!s_uart_driver_installed) {
        uart_config_t ucfg = {
            .baud_rate = 115200,
            .data_bits = UART_DATA_8_BITS,
            .parity = UART_PARITY_DISABLE,
            .stop_bits = UART_STOP_BITS_1,
            .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
            .source_clk = UART_SCLK_DEFAULT,
        };
        esp_err_t pe = uart_param_config(UART_NUM_0, &ucfg);
        esp_err_t se = uart_set_pin(UART_NUM_0, U0TXD_GPIO_NUM, U0RXD_GPIO_NUM,
                                    UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
        esp_err_t ue = uart_driver_install(UART_NUM_0, 2048, 0, 0, NULL, 0);
        if (pe == ESP_OK && se == ESP_OK && ue == ESP_OK) {
            s_uart_driver_installed = true;
            ESP_LOGI(ER6_LOG_ESP_TAG, "UART0 RX driver ready: 115200 8N1, TX GPIO%d, RX GPIO%d",
                     U0TXD_GPIO_NUM, U0RXD_GPIO_NUM);
        } else {
            ESP_LOGW(ER6_LOG_ESP_TAG, "UART0 RX init failed: param=%s pin=%s install=%s; falling back to stdin VFS",
                     esp_err_to_name(pe), esp_err_to_name(se), esp_err_to_name(ue));
        }
    }
    BaseType_t ok = xTaskCreate(er6_log_console_task, "er6log-con", ER6_LOG_CONSOLE_STACK, NULL, 2, NULL);
    if (ok != pdPASS) { ESP_LOGW(ER6_LOG_ESP_TAG, "console task create failed"); return; }
    ESP_LOGI(ER6_LOG_ESP_TAG, "UART0 line console ready: type ER6LOG HELP (115200, rx=%s)",
             s_uart_driver_installed ? "uart_driver" : "stdin-vfs");
}

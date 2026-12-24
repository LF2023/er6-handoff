// Host regression tests for the trimmed pure-AP installer (no voice; minimal READ-ONLY HTTP diagnostics).
// Compiles the REAL main_under_test.c against minimal ESP-IDF stubs.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_cdc_acm.h"
#include "led_strip.h"
#include "er6_log_esp.h"
#include "er6_web.h"

static atomic_int f_wifi_mode_calls;
static atomic_int f_wifi_config_calls;
static atomic_int f_wifi_connect_calls;
static atomic_int f_wifi_disconnect_calls;
static atomic_int f_wifi_start_calls;
static atomic_int f_sta_netif_calls;
static atomic_int f_ap_netif_calls;
static atomic_int f_event_register_calls;
static atomic_int f_task_create_calls;
static atomic_int f_console_start_calls;
static atomic_int f_finish_normal_calls;
static atomic_int f_led_new_calls;
static atomic_int f_led_set_pixel_calls;
static atomic_int f_led_refresh_calls;
static atomic_int f_led_clear_calls;
static atomic_int f_web_start_calls;
static int g_last_mode = -1;
static int g_last_cfg_iface = -1;
static int g_fake_ap_clients = 0;
static int g_fake_dhcp_zero = 0;
static int g_last_led_r = -1, g_last_led_g = -1, g_last_led_b = -1;
static int g_last_led_format = -1;
static esp_netif_t g_fake_netif = { 1 };
static int g_fake_led_obj = 1;
static int g_fake_led_val = 0;
static int g_fail_led_stage = 0; // 1=create, 2=clear, 3=set, 4=refresh
static int g_fail_task = 0;      // 1=LED, 2=installer
static er6_prev_install_state_t g_prev_install_state = ER6_PREV_INSTALL_NONE;
static int g_state_mark_fail = 0;
static int g_finish_normal_fail = 0;
static int g_state_mark_calls = 0;
static char g_last_state_name[32] = "";
static int g_prev_state_reads = 0;
static int g_fail_led_after_success_mark = 0;
static int g_fail_success_mark = 0;
static void (*g_success_mark_hook)(void) = NULL;
static int g_state_at_success_mark = -99;
static int g_finish_at_success_mark = -99;
static int g_log_success_at_success_mark = -99;

static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_log_buf[262144];
static size_t g_log_len = 0;
static void log_clear(void) { pthread_mutex_lock(&g_log_mu); g_log_len = 0; g_log_buf[0] = 0; pthread_mutex_unlock(&g_log_mu); }
static void log_appendv(const char *prefix, const char *fmt, va_list ap) {
    char tmp[2048]; vsnprintf(tmp, sizeof(tmp), fmt, ap);
    pthread_mutex_lock(&g_log_mu);
    if (g_log_len < sizeof(g_log_buf) - 1) {
        int n = snprintf(g_log_buf + g_log_len, sizeof(g_log_buf) - g_log_len, "%s%s\n", prefix, tmp);
        if (n > 0) { size_t add = (size_t)n; if (g_log_len + add >= sizeof(g_log_buf)) add = sizeof(g_log_buf) - 1 - g_log_len; g_log_len += add; }
    }
    pthread_mutex_unlock(&g_log_mu);
}
static void log_appendf(const char *prefix, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); log_appendv(prefix, fmt, ap); va_end(ap);
}
static int log_contains(const char *needle) { pthread_mutex_lock(&g_log_mu); int f = strstr(g_log_buf, needle) != NULL; pthread_mutex_unlock(&g_log_mu); return f; }
static int log_count(const char *needle) {
    int c = 0; pthread_mutex_lock(&g_log_mu); const char *p = g_log_buf; size_t nl = strlen(needle);
    while ((p = strstr(p, needle)) != NULL) { c++; p += nl; } pthread_mutex_unlock(&g_log_mu); return c;
}
void er6_test_esp_log(char level, const char *tag, const char *fmt, ...) {
    char f2[2304]; snprintf(f2, sizeof(f2), "%c %s: %s", level, tag ? tag : "?", fmt ? fmt : ""); va_list ap; va_start(ap, fmt); log_appendv("", f2, ap); va_end(ap);
}
void esp_log_set_vprintf(vprintf_like_t f) { (void)f; }

static void fake_env_reset(void) {
    atomic_store(&f_wifi_mode_calls, 0); atomic_store(&f_wifi_config_calls, 0); atomic_store(&f_wifi_connect_calls, 0);
    atomic_store(&f_wifi_disconnect_calls, 0); atomic_store(&f_wifi_start_calls, 0); atomic_store(&f_sta_netif_calls, 0);
    atomic_store(&f_ap_netif_calls, 0); atomic_store(&f_event_register_calls, 0); atomic_store(&f_task_create_calls, 0);
    atomic_store(&f_console_start_calls, 0); atomic_store(&f_finish_normal_calls, 0); atomic_store(&f_led_new_calls, 0);
    atomic_store(&f_led_set_pixel_calls, 0); atomic_store(&f_led_refresh_calls, 0); atomic_store(&f_led_clear_calls, 0);
    atomic_store(&f_web_start_calls, 0);
    g_last_mode = -1; g_last_cfg_iface = -1; g_fake_ap_clients = 0; g_fake_dhcp_zero = 0;
    g_last_led_r = g_last_led_g = g_last_led_b = -1; g_fail_led_stage = 0; g_fail_task = 0; log_clear();
    g_last_led_format = -1;
    g_prev_install_state = ER6_PREV_INSTALL_NONE; g_state_mark_fail = 0; g_finish_normal_fail = 0; g_state_mark_calls = 0;
    g_last_state_name[0] = 0; g_prev_state_reads = 0;
}

const char * const ER6_TEST_WIFI_EVENT = "WIFI_EVENT";
const char * const ER6_TEST_IP_EVENT = "IP_EVENT";

static pthread_mutex_t g_inst_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_inst_cv = PTHREAD_COND_INITIALIZER;
static int g_inst_in_delay = 0, g_inst_delay_epoch = 0, g_inst_continue = 0, g_inst_exit = 0;
static __thread int tls_installer = 0;
static int (*g_installer_owns_gate_fn)(void) = NULL;
static void installer_control_reset(void) {
    pthread_mutex_lock(&g_inst_mu); g_inst_in_delay = 0; g_inst_delay_epoch = 0; g_inst_continue = 0; g_inst_exit = 0; pthread_mutex_unlock(&g_inst_mu);
}
void vTaskDelay(TickType_t ticks) {
    if (tls_installer) {
        // Warmups inside exec_on_socket/install_on_socket (2000/3000ms) run while this
        // installer owns the gate; top-level post-attempt delay (2000ms) runs after op_end
        // with the gate free; deferred 200ms delay is parked unconditionally.
        if (ticks >= 2000 && g_installer_owns_gate_fn && g_installer_owns_gate_fn()) { usleep(500); return; }
        if (ticks == 200) { /* deferred park below */ }
        pthread_mutex_lock(&g_inst_mu); g_inst_in_delay = 1; g_inst_delay_epoch++; pthread_cond_broadcast(&g_inst_cv);
        while (!g_inst_continue && !g_inst_exit) pthread_cond_wait(&g_inst_cv, &g_inst_mu);
        int ex = g_inst_exit; if (!ex) g_inst_continue = 0; g_inst_in_delay = 0; pthread_mutex_unlock(&g_inst_mu);
        if (ex) pthread_exit(NULL); return;
    }
    if (ticks > 0) usleep(1000);
}
void vTaskDelete(TaskHandle_t task) { (void)task; }
static pthread_mutex_t g_sem_mutex = PTHREAD_MUTEX_INITIALIZER;
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (SemaphoreHandle_t)&g_sem_mutex; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) { (void)t; return pthread_mutex_lock((pthread_mutex_t *)s) == 0 ? pdTRUE : pdFALSE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { return pthread_mutex_unlock((pthread_mutex_t *)s) == 0 ? pdTRUE : pdFALSE; }
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out) {
    (void)fn; (void)stack; (void)arg; (void)prio; (void)out; atomic_fetch_add(&f_task_create_calls, 1);
    if ((g_fail_task == 1 && strcmp(name, "led") == 0) || (g_fail_task == 2 && strcmp(name, "installer") == 0)) return pdFAIL;
    return pdPASS;
}
UBaseType_t uxTaskGetNumberOfTasks(void) { return (UBaseType_t)(atomic_load(&f_task_create_calls) + 1); }
uint32_t esp_get_free_heap_size(void) { return 200000u; }
void *xQueueCreate(UBaseType_t len, UBaseType_t size) { (void)len; (void)size; static int d; return &d; }
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait) { (void)q; (void)item; (void)wait; return pdFALSE; }
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait) { (void)q; (void)item; (void)wait; return pdFALSE; }

int64_t esp_timer_get_time(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000; }
const char *esp_err_to_name(esp_err_t e) { switch (e) { case ESP_OK: return "ESP_OK"; case ESP_FAIL: return "ESP_FAIL"; case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG"; case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND"; default: return "ESP_ERR_OTHER"; } }
esp_err_t esp_netif_init(void) { return ESP_OK; }
esp_netif_t *esp_netif_create_default_wifi_sta(void) { atomic_fetch_add(&f_sta_netif_calls, 1); return &g_fake_netif; }
esp_netif_t *esp_netif_create_default_wifi_ap(void) { atomic_fetch_add(&f_ap_netif_calls, 1); return &g_fake_netif; }
esp_err_t esp_netif_set_hostname(esp_netif_t *n, const char *h) { (void)n; (void)h; return ESP_OK; }
esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *i) { (void)n; (void)i; return ESP_FAIL; }
esp_err_t esp_netif_dhcps_get_clients_by_mac(esp_netif_t *n, int num, esp_netif_pair_mac_ip_t *pairs) {
    (void)n; if (num != g_fake_ap_clients || !pairs) return ESP_FAIL;
    for (int i = 0; i < num; i++) { memset(&pairs[i], 0, sizeof(pairs[i])); pairs[i].mac[0] = (uint8_t)(0x10 + i); if (!g_fake_dhcp_zero) pairs[i].ip.addr = (uint32_t)inet_addr("127.0.0.1"); }
    return ESP_OK;
}
esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id, esp_event_handler_t h, void *arg, void **inst) { (void)base; (void)id; (void)h; (void)arg; (void)inst; atomic_fetch_add(&f_event_register_calls, 1); return ESP_OK; }
esp_err_t esp_wifi_init(const wifi_init_config_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t esp_wifi_set_mode(wifi_mode_t mode) { g_last_mode = (int)mode; atomic_fetch_add(&f_wifi_mode_calls, 1); return ESP_OK; }
esp_err_t esp_wifi_set_config(wifi_interface_t iface, wifi_config_t *cfg) { (void)cfg; g_last_cfg_iface = (int)iface; atomic_fetch_add(&f_wifi_config_calls, 1); return ESP_OK; }
esp_err_t esp_wifi_start(void) { atomic_fetch_add(&f_wifi_start_calls, 1); return ESP_OK; }
esp_err_t esp_wifi_connect(void) { atomic_fetch_add(&f_wifi_connect_calls, 1); return ESP_OK; }
esp_err_t esp_wifi_disconnect(void) { atomic_fetch_add(&f_wifi_disconnect_calls, 1); return ESP_OK; }
esp_err_t esp_wifi_ap_get_sta_list(wifi_sta_list_t *list) {
    if (!list) return ESP_FAIL; memset(list, 0, sizeof(*list)); int n = g_fake_ap_clients; if (n > 16) n = 16; list->num = n;
    for (int i = 0; i < n; i++) list->sta[i].mac[0] = (uint8_t)(0x20 + i); return ESP_OK;
}
esp_err_t tinyusb_driver_install(const tinyusb_config_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t tinyusb_cdcacm_init(const tinyusb_config_cdcacm_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t led_strip_new_rmt_device(const led_strip_config_t *c, const led_strip_rmt_config_t *r, led_strip_handle_t *out) { g_last_led_format = c ? c->color_component_format : -1; (void)r; atomic_fetch_add(&f_led_new_calls, 1); if (g_fail_led_stage == 1) { if (out) *out = NULL; return ESP_FAIL; } if (out) *out = &g_fake_led_obj; return ESP_OK; }
esp_err_t led_strip_clear(led_strip_handle_t h) { (void)h; atomic_fetch_add(&f_led_clear_calls, 1); return g_fail_led_stage == 2 ? ESP_FAIL : ESP_OK; }
esp_err_t led_strip_set_pixel(led_strip_handle_t h, uint32_t idx, uint32_t r, uint32_t g, uint32_t b) { (void)h; (void)idx; g_last_led_r = (int)r; g_last_led_g = (int)g; g_last_led_b = (int)b; atomic_fetch_add(&f_led_set_pixel_calls, 1); return g_fail_led_stage == 3 ? ESP_FAIL : ESP_OK; }
esp_err_t led_strip_refresh(led_strip_handle_t h) { (void)h; atomic_fetch_add(&f_led_refresh_calls, 1); return g_fail_led_stage == 4 ? ESP_FAIL : ESP_OK; }

void er6_log_esp_init(void) {}
void er6_log_esp_add_known_secret(const char *s) { (void)s; }
void er6_log_esp_start_run(void) {}
void er6_log_esp_start_console(void) { atomic_fetch_add(&f_console_start_calls, 1); }
bool er6_log_esp_ready(void) { return true; }
bool er6_log_esp_finish_normal(void) { atomic_fetch_add(&f_finish_normal_calls, 1); return !g_finish_normal_fail; }
void er6_log_esp_note(const char *fmt, ...) { va_list ap; va_start(ap, fmt); log_appendv("NOTE: ", fmt, ap); va_end(ap); }
void er6_log_esp_fail(const char *fmt, ...) { va_list ap; va_start(ap, fmt); log_appendv("FAIL: ", fmt, ap); va_end(ap); }
bool er6_log_esp_mark_install_state(const char *state, const char *detail) {
    g_state_mark_calls++; snprintf(g_last_state_name, sizeof(g_last_state_name), "%s", state ? state : "");
    log_appendf("STATE: ", "%s %s", state ? state : "", detail ? detail : "");
    if (state && strcmp(state, "SUCCESS") == 0) {
        if (g_success_mark_hook) g_success_mark_hook();
        if (g_fail_success_mark) return false;
        if (g_fail_led_after_success_mark) g_fail_led_stage = 4;
    }
    return !g_state_mark_fail;
}
er6_prev_install_state_t er6_log_esp_previous_install_state(void) { g_prev_state_reads++; return g_prev_install_state; }
esp_err_t er6_web_start(void) { atomic_fetch_add(&f_web_start_calls, 1); return ESP_OK; }

// Embedded asset symbols referenced by main.c.
const char _binary_autoupdate_b64_txt_start[] = "AAAA";
const char _binary_autoupdate_b64_txt_end[] = "";
const char _binary_autoupdate_md5_txt_start[] = "00000000000000000000000000000000\n";
extern const char _binary_autoupdate_md5_txt_end[] __attribute__((alias("_binary_autoupdate_md5_txt_start")));

// Real main.c under test (copied to isolated build dir without private headers)
#include "main_under_test.c"

static void t_success_mark_hook(void) {
    g_state_at_success_mark = s_led_state;
    g_finish_at_success_mark = atomic_load(&f_finish_normal_calls);
    g_log_success_at_success_mark = log_contains("er6-installer: ER6_INSTALL_STATE=SUCCESS");
}
static int g_checks = 0, g_fails = 0;
#define CHECK(cond, label) do { g_checks++; if (cond) { printf("ok   %s\n", label); } else { g_fails++; printf("FAIL %s (line %d)\n", label, __LINE__); } } while (0)
static int64_t real_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
static int test_installer_owns_gate(void) { pthread_mutex_lock(&s_state_mux); int h = (s_op_kind == OP_INSTALL); pthread_mutex_unlock(&s_state_mux); return h; }
static int get_op_kind(void) { pthread_mutex_lock(&s_state_mux); int k = s_op_kind; pthread_mutex_unlock(&s_state_mux); return k; }
static int is_gate_free(void) { int b = OP_NONE; if (!op_try_begin(OP_INSTALL, &b)) return 0; op_end(); return 1; }
static void reset_runtime_state(void) {
    pthread_mutex_lock(&s_state_mux);
    s_op_kind = OP_NONE; s_car_ip[0] = 0; s_ap_started = false;
    pthread_mutex_unlock(&s_state_mux);
    s_ap_netif = NULL; s_led = &g_fake_led_obj; s_led_state = LED_WORK;  // simulated verified LED driver
    s_led_lock = xSemaphoreCreateMutex();
    s_install_state = INSTALL_STATE_NOT_EXECUTED; s_unknown_hold = false; s_step3_timeout_ms = 300000;
    s_unknown_mismatch_emitted = false;
    s_diag_len = 0; s_diag_buf[0] = 0; s_diag_generation = 0; s_diag_truncated = false;
    g_fail_led_after_success_mark = 0; g_fail_success_mark = 0;
    g_state_at_success_mark = -99; g_finish_at_success_mark = -99; g_log_success_at_success_mark = -99;
}
static void *installer_thread_main(void *arg) { (void)arg; tls_installer = 1; installer_task(NULL); return NULL; }
static int wait_for_log(const char *needle, int timeout_ms) { int64_t d = real_ms() + timeout_ms; while (real_ms() < d) { if (log_contains(needle)) return 1; usleep(1000); } return log_contains(needle); }
static int wait_for_inst_delay(int min_epoch, int timeout_ms) {
    int64_t d = real_ms() + timeout_ms; int ok = 0; pthread_mutex_lock(&g_inst_mu);
    while (g_inst_delay_epoch < min_epoch) { int64_t left = d - real_ms(); if (left <= 0) break; struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += left / 1000; ts.tv_nsec += (left % 1000) * 1000000L; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; } pthread_cond_timedwait(&g_inst_cv, &g_inst_mu, &ts); }
    ok = (g_inst_delay_epoch >= min_epoch); pthread_mutex_unlock(&g_inst_mu); return ok;
}
static void installer_continue_once(void) { pthread_mutex_lock(&g_inst_mu); g_inst_continue = 1; pthread_cond_broadcast(&g_inst_cv); pthread_mutex_unlock(&g_inst_mu); }
static void installer_request_exit(void) { pthread_mutex_lock(&g_inst_mu); g_inst_exit = 1; pthread_cond_broadcast(&g_inst_cv); pthread_mutex_unlock(&g_inst_mu); }

// Loopback fake car shell: handles the read-only state/caps probes and the exact
// upload/step3 protocol used by main.c. It is scripted only for host tests.
static int g_srv_fd = -1; static pthread_t g_srv_thread; static int g_srv_running = 0; static volatile int g_srv_stop = 0;
static atomic_int g_srv_accepts = 0;
static atomic_int g_srv_state_replies = 0;
static atomic_int g_srv_caps_replies = 0;
static atomic_int g_srv_step3_count = 0;
static atomic_int g_srv_echo_lines = 0;
static char g_srv_state_pre[4096] = "";
static char g_srv_state_post[4096] = "";
static char g_srv_caps[4096] = "";
static char g_srv_extra1[2048] = "";
static char g_srv_extra2[2048] = "";
static char g_srv_entry[1024] = "";
static char g_srv_entry_post[1024] = "";
static atomic_int g_srv_extra_replies = 0;
static atomic_int g_srv_entry_replies = 0;
static int g_srv_step3_mode = 0; // 0=AU_RC0, 1=AU_RC1, 2=close, 3=hold-300ms, 4=no AU_RC line
static int g_srv_step3_seen = 0;

static void fake_send(int c, const char *s) {
    if (s && *s) { ssize_t n = send(c, s, strlen(s), MSG_NOSIGNAL); (void)n; }
}

static int fake_handle_line(int c, const char *line) {
    int state_req = strstr(line, STATE_PROBE_MARKER) != NULL;
    int recovery_state_req = strstr(line, "__ER6_END__") != NULL && strstr(line, "p UID") != NULL;
    if (state_req || recovery_state_req) {
        const char *resp = g_srv_step3_seen ? g_srv_state_post : g_srv_state_pre;
        const char *mk = state_req ? STATE_PROBE_MARKER : "__ER6_END__";
        fake_send(c, resp); fake_send(c, "\n"); fake_send(c, mk); fake_send(c, "\n");
        atomic_fetch_add(&g_srv_state_replies, 1);
        return 0;
    }
    if (strstr(line, ENTRY_PROBE_MARKER) || (strstr(line, "__ER6_END__") && strstr(line, "p AVFILE"))) {
        int direct = strstr(line, ENTRY_PROBE_MARKER) != NULL;
        fake_send(c, g_srv_step3_seen ? g_srv_entry_post : g_srv_entry); fake_send(c, "\n");
        fake_send(c, direct ? ENTRY_PROBE_MARKER : "__ER6_END__"); fake_send(c, "\n");
        atomic_fetch_add(&g_srv_entry_replies, 1);
        return 0;
    }
    if (strstr(line, CAPS_PROBE_MARKER)) {
        fake_send(c, g_srv_caps); fake_send(c, "\n"); fake_send(c, CAPS_PROBE_MARKER); fake_send(c, "\n");
        atomic_fetch_add(&g_srv_caps_replies, 1);
        return 0;
    }
    if (strstr(line, EXTRA_PROBE_MARKER)) {
        fake_send(c, g_srv_extra1); fake_send(c, "\n"); fake_send(c, EXTRA_PROBE_MARKER); fake_send(c, "\n");
        atomic_fetch_add(&g_srv_extra_replies, 1); return 0;
    }
    if (strstr(line, EXTRA2_PROBE_MARKER)) {
        fake_send(c, g_srv_extra2); fake_send(c, "\n"); fake_send(c, EXTRA2_PROBE_MARKER); fake_send(c, "\n");
        atomic_fetch_add(&g_srv_extra_replies, 1); return 0;
    }
    if (strstr(line, "__AU0__")) { fake_send(c, "OK\n__AU0__\n"); return 0; }
    if (strstr(line, "__AU1__")) {
        int blen = (int)strlen(_binary_autoupdate_b64_txt_start);
        while (blen > 0 && (_binary_autoupdate_b64_txt_start[blen-1] == '\n' || _binary_autoupdate_b64_txt_start[blen-1] == '\r')) blen--;
        int lines = (blen + 899) / 900;
        char b[64]; snprintf(b, sizeof(b), "%d\n__AU1__\n", blen + lines); fake_send(c, b); return 0;
    }
    if (strstr(line, "__AU2__")) { fake_send(c, "00000000000000000000000000000000  /tmp/er6au.tgz\n__AU2__\n"); return 0; }
    if (strstr(line, "__AU3__")) {
        atomic_fetch_add(&g_srv_step3_count, 1);
        g_srv_step3_seen = 1;
        if (g_srv_step3_mode == 1) { fake_send(c, "AU_RC=1\nSIMULATED FAILURE\n__AU3__\n"); return 0; }
        if (g_srv_step3_mode == 2) return 1;
        if (g_srv_step3_mode == 3) { usleep(300000); fake_send(c, "AU_RC=0\n__AU3__\n"); return 1; }
        if (g_srv_step3_mode == 4) { fake_send(c, "SIMULATED OUTPUT WITHOUT RC\n__AU3__\n"); return 0; }
        fake_send(c, "AU_RC=0\n__AU3__\n");
        return 0;
    }
    if (strncmp(line, "echo '", 6) == 0) { atomic_fetch_add(&g_srv_echo_lines, 1); return 0; }
    return 0;
}

static void *fake_srv_loop(void *arg) {
    (void)arg;
    while (!g_srv_stop) {
        struct pollfd pfd = { .fd = g_srv_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 50); if (pr <= 0) continue;
        int c = accept(g_srv_fd, NULL, NULL); if (c < 0) { if (!g_srv_stop) usleep(1000); continue; }
        atomic_fetch_add(&g_srv_accepts, 1);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 }; setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char line[4096]; size_t used = 0; int drop = 0;
        while (!g_srv_stop && !drop) {
            char chunk[1024]; ssize_t n = recv(c, chunk, sizeof(chunk), 0);
            if (n == 0) break;
            if (n < 0) { if (errno == EINTR) continue; if (errno == EAGAIN || errno == EWOULDBLOCK) continue; break; }
            for (ssize_t i = 0; i < n; i++) {
                char ch = chunk[i];
                if (ch == '\n') { line[used] = 0; used = 0; if (fake_handle_line(c, line)) { drop = 1; break; } }
                else if (used < sizeof(line) - 1) line[used++] = ch;
            }
        }
        close(c);
    }
    return NULL;
}

static int fake_srv_start(int port, int mode) {
    (void)mode; int fd = socket(AF_INET, SOCK_STREAM, 0); if (fd < 0) return -1;
    int one = 1; setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a; memset(&a, 0, sizeof(a)); a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { perror("bind"); close(fd); return -1; }
    if (listen(fd, 8) != 0) { close(fd); return -1; }
    g_srv_fd = fd; g_srv_stop = 0; atomic_store(&g_srv_state_replies, 0); atomic_store(&g_srv_caps_replies, 0); atomic_store(&g_srv_entry_replies, 0); atomic_store(&g_srv_extra_replies, 0);
    atomic_store(&g_srv_accepts, 0); atomic_store(&g_srv_step3_count, 0); atomic_store(&g_srv_echo_lines, 0);
    g_srv_step3_seen = 0;
    if (pthread_create(&g_srv_thread, NULL, fake_srv_loop, NULL) != 0) { close(fd); g_srv_fd = -1; return -1; }
    g_srv_running = 1; return 0;
}
static void fake_srv_stop(void) { if (!g_srv_running) return; g_srv_stop = 1; if (g_srv_fd >= 0) shutdown(g_srv_fd, SHUT_RDWR); pthread_join(g_srv_thread, NULL); if (g_srv_fd >= 0) close(g_srv_fd); g_srv_fd = -1; g_srv_running = 0; }
static void test_01_gate_and_installer_deferral(void) {
    printf("\n[T01] installer gate exclusivity + installer_task defers while gate is held\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    int busy = OP_NONE;
    CHECK(op_try_begin(OP_INSTALL, &busy) && get_op_kind() == OP_INSTALL, "T01 first installer claim succeeds");
    CHECK(!op_try_begin(OP_INSTALL, &busy) && busy == OP_INSTALL, "T01 second claim is refused immediately with OP_INSTALL owner");
    op_end(); CHECK(is_gate_free(), "T01 gate free after release");
    CHECK(op_try_begin(OP_INSTALL, &busy), "T01 hold gate for deferral test");
    pthread_t ith;
    CHECK(pthread_create(&ith, NULL, installer_thread_main, NULL) == 0, "T01 start installer_task while gate held");
    CHECK(wait_for_log("installer: deferred, busy (安装进行中)", 1500), "T01 installer logged deferred with exact owner");
    CHECK(wait_for_inst_delay(1, 1500), "T01 installer parked in 200ms retry delay (not blocked)");
    CHECK(get_op_kind() == OP_INSTALL && atomic_load(&f_wifi_mode_calls) == 0, "T01 deferred installer did not displace owner or touch Wi-Fi");
    CHECK(!log_contains("installer: operation gate free, resuming"), "T01 installer did not start before release");
    op_end(); installer_continue_once();
    CHECK(wait_for_log("installer: operation gate free, resuming", 2000), "T01 installer resumed after gate released");
    CHECK(wait_for_inst_delay(2, 2000), "T01 installer attempted once and parked again");
    CHECK(is_gate_free(), "T01 gate free while installer is between attempts");
    CHECK(log_count("installer: deferred, busy") == 1, "T01 deferral logged once, not spammed");
    installer_request_exit(); pthread_join(ith, NULL); CHECK(is_gate_free(), "T01 installer exit leaves gate free");
}

static void test_02_pure_ap_app_main(void) {
    printf("\n[T02] app_main pure-AP runtime: AP-only Wi-Fi, LED, UART/Flash log init, task count, boot metrics\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); log_clear();
    app_main();
    CHECK(atomic_load(&f_wifi_mode_calls) >= 1 && g_last_mode == WIFI_MODE_AP, "T02 wifi_set_mode is pure WIFI_MODE_AP");
    CHECK(atomic_load(&f_wifi_config_calls) >= 1 && g_last_cfg_iface == WIFI_IF_AP, "T02 Wi-Fi config applied only to WIFI_IF_AP");
    CHECK(atomic_load(&f_sta_netif_calls) == 0, "T02 no STA esp_netif created");
    CHECK(atomic_load(&f_ap_netif_calls) >= 1, "T02 AP esp_netif created");
    CHECK(atomic_load(&f_wifi_connect_calls) == 0 && atomic_load(&f_wifi_disconnect_calls) == 0, "T02 zero STA connect/disconnect calls");
    CHECK(atomic_load(&f_wifi_start_calls) >= 1 && atomic_load(&f_event_register_calls) == 1, "T02 AP started and AP event handler registered once");
    CHECK(atomic_load(&f_led_new_calls) == 1 && s_led != NULL, "T02 LED strip initialized in app_main");
    CHECK(atomic_load(&f_console_start_calls) == 1, "T02 UART/Flash log console init hook invoked once");
    CHECK(atomic_load(&f_web_start_calls) == 1, "T02 read-only HTTP diagnostics server started once");
    CHECK(atomic_load(&f_task_create_calls) == 2, "T02 exactly two app tasks created (led + installer)");
    CHECK(log_contains("wifi_init done: pure AP started (no STA/uplink)"), "T02 boot log records pure-AP init");
    CHECK(log_contains("installer task created"), "T02 boot log records installer task creation");
    CHECK(log_contains("boot metrics: free_heap=200000 tasks=3"), "T02 serial boot metrics log includes free heap and task count");
    CHECK(log_contains("read-only diagnostics HTTP ready: http://192.168.4.1/") && log_contains("GET /, /api/status, /api/log, /api/diag"), "T02 boot log advertises GET-only diagnostics endpoints");
    CHECK(log_contains("NO HTTP") == 0, "T02 no unexpected log");
    CHECK(is_gate_free(), "T02 gate free after app_main stubs");
}

static const char T_HASH_BLOCK[] =
    "B1=1b82753eec446828ceee4dbcd85c93ac2fd8c274b67dd2a4031cef3990d60c72\n"
    "B2=39be117023478d3692d5140899ce6b8c6b5e26bca0f17f1aa1df8cb36e56d88b\n"
    "B3=40a0cf0a316a81e05264c2bb9da36f993e8a81e39c782d68c44ae341149d6bfd\n"
    "B4=7c93d014af71aa145dd3f7347d44300a849ad1eadfe9c728818c59adc180398f\n"
    "B5=a784be71fc94c1334d97b5650804dcf264b7079fb07263e1311fc1cf3a833d17\n"
;

static void make_good_state(char *out, size_t cap, int version) {
    if (version == 7) {
        snprintf(out, cap,
            "UID=0\nHOST=dra7xx-evm\nARCH=armv7l\n"
            "KREL=4.4.84-00466-g29fd8b0-dirty\n"
            "KVER=#1_SMP_PREEMPT_Wed_Sep_30_17:16:30_CST_2020\n"
            "AUTOVER=7\nTIMER_ENABLED=enabled\nTIMER_ACTIVE=active\n"
            "RECOVERY_ACTIVE=inactive\nBT_ACTIVE=active\n"
            "HOLD=0\nROFAIL=0\nTX_PENDING=0\nTX_LOCK=0\n"
            "RESCUE_STATE=\nABLINE=\n"
            "ROOT_OPTS=ro,relatime,data=ordered\n"
            "DATA_AVAIL_KB=1900000\nROOT_AVAIL_KB=1100000\nSYSUNIT=1\n"
            "AVFILE=1\nARTIFACTS=5\nRESCUEDIR=0\nABFILE=0\n%s", T_HASH_BLOCK);
    } else {
        snprintf(out, cap,
            "UID=0\nHOST=dra7xx-evm\nARCH=armv7l\n"
            "KREL=4.4.84-00466-g29fd8b0-dirty\n"
            "KVER=#1_SMP_PREEMPT_Wed_Sep_30_17:16:30_CST_2020\n"
            "AUTOVER=8\nTIMER_ENABLED=enabled\nTIMER_ACTIVE=active\n"
            "RECOVERY_ACTIVE=active\nBT_ACTIVE=active\n"
            "HOLD=0\nROFAIL=0\nTX_PENDING=0\nTX_LOCK=0\n"
            "RESCUE_STATE=v8\nABLINE=A 8 B 0 8 5\n"
            "ROOT_OPTS=ro,relatime,data=ordered\n"
            "DATA_AVAIL_KB=1900000\nROOT_AVAIL_KB=1100000\nSYSUNIT=1\n"
            "AVFILE=1\nARTIFACTS=5\nRESCUEDIR=1\nABFILE=1\n%s", T_HASH_BLOCK);
    }
}

static void make_good_caps(char *out, size_t cap) {
    snprintf(out, cap, "MISSING=\nTIMEOUT_K=0\nSHA_EMPTY=%s\nOPENSSL_EMPTY=%s\nCMP_RC=0\nFLOCK_N_RC=0\n",
             EMPTY_SHA256, EMPTY_SHA256);
}

static void make_good_entry(char *out, size_t cap, int version) {
    if (version >= 8)
        snprintf(out, cap, "AVFILE=1\nARTIFACTS=5\nRESCUEDIR=1\nABFILE=1\n");
    else
        snprintf(out, cap, "AVFILE=1\nARTIFACTS=5\nRESCUEDIR=0\nABFILE=0\n");
}

static void make_not_installed_state(char *out, size_t cap) {
    snprintf(out, cap,
        "UID=0\nHOST=dra7xx-evm\nARCH=armv7l\n"
        "KREL=4.4.84-00466-g29fd8b0-dirty\n"
        "KVER=#1_SMP_PREEMPT_Wed_Sep_30_17:16:30_CST_2020\n"
        "AUTOVER=\nTIMER_ENABLED=disabled\nTIMER_ACTIVE=inactive\n"
        "RECOVERY_ACTIVE=inactive\nBT_ACTIVE=active\n"
        "HOLD=0\nROFAIL=0\nTX_PENDING=0\nTX_LOCK=0\n"
        "RESCUE_STATE=\nABLINE=\nROOT_OPTS=ro,relatime,data=ordered\n"
        "DATA_AVAIL_KB=1900000\nROOT_AVAIL_KB=1100000\nSYSUNIT=1\n"
        "B1=\nB2=\nB3=\nB4=\nB5=\n"
        "AVFILE=0\nARTIFACTS=0\nRESCUEDIR=0\nABFILE=0\n");
}

static void t_make_good_server(void) {
    make_good_state(g_srv_state_pre, sizeof(g_srv_state_pre), 7);
    make_good_state(g_srv_state_post, sizeof(g_srv_state_post), 8);
    make_good_caps(g_srv_caps, sizeof(g_srv_caps));
    make_good_entry(g_srv_entry, sizeof(g_srv_entry), 7);
    make_good_entry(g_srv_entry_post, sizeof(g_srv_entry_post), 8);
    snprintf(g_srv_extra1, sizeof(g_srv_extra1), "TRUSTC=0\nCOMPAT22=0\nABCONFLICT=0\nUNITSMATCH=1\n");
    snprintf(g_srv_extra2, sizeof(g_srv_extra2), "RECONFLICT=0\nGUARDCONFLICT=0\nSYSRO=1\nSYSAVAIL=200000\nDAILYSTATE=active\nUPDATESTATE=inactive\n");
    g_srv_step3_mode = 0;
}

static int t_kv_set(char *buf, size_t cap, const char *key, const char *val) {
    size_t kl = strlen(key);
    char *p = buf;
    while (*p) {
        char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > kl && strncmp(p, key, kl) == 0 && p[kl] == '=') break;
        if (!e) return 0;
        p = e + 1;
    }
    if (!*p) return 0;
    char *e = strchr(p, '\n');
    size_t oldlen = e ? (size_t)(e - p) : strlen(p);
    char repl[400]; int rn = snprintf(repl, sizeof(repl), "%s=%s", key, val);
    if (rn < 0 || (size_t)rn >= sizeof(repl)) return 0;
    char *suffix = e ? e : p + oldlen;
    size_t total = strlen(buf), tail = strlen(suffix);
    if (total + (size_t)rn > cap + oldlen - 1) return 0;
    memmove(p + rn, suffix, tail + 1);
    memcpy(p, repl, (size_t)rn);
    return 1;
}

static void test_03_compat_matrix(void) {
    printf("\n[T03] read-only compatibility matrix: every required field must match\n");
    char base[4096], bad[4096], caps[4096], why[240];
    make_good_state(base, sizeof(base), 7);
    make_good_caps(caps, sizeof(caps));
    CHECK(compat_probe_eval(base, why, sizeof(why)), "T03 valid pre-install state accepted");
    CHECK(compat_caps_eval(caps, why, sizeof(why)), "T03 valid dependency capabilities accepted");
    static const struct { const char *key, *val; } cases[] = {
        {"UID", "1"}, {"HOST", "other-device"}, {"ARCH", "aarch64"}, {"KREL", "4.4.84"},
        {"KVER", "other-build"}, {"AUTOVER", "8"}, {"TIMER_ENABLED", "disabled"},
        {"BT_ACTIVE", "inactive"}, {"HOLD", "1"}, {"ROFAIL", "1"}, {"TX_PENDING", "1"},
        {"TX_LOCK", "1"}, {"RESCUE_STATE", "v8"}, {"ROOT_OPTS", "rw,relatime"},
        {"DATA_AVAIL_KB", "65535"}, {"ROOT_AVAIL_KB", "16383"}, {"SYSUNIT", "0"},
        {"B1", "0000000000000000000000000000000000000000000000000000000000000000"},
        {"B5", "bad"}
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        snprintf(bad, sizeof(bad), "%s", base);
        int set = t_kv_set(bad, sizeof(bad), cases[i].key, cases[i].val);
        char lbl[160]; snprintf(lbl, sizeof(lbl), "T03 reject incompatible %s", cases[i].key);
        CHECK(set && !compat_probe_eval(bad, why, sizeof(why)), lbl);
    }
    const char *tail = strchr(base, '\n'); tail = tail ? tail + 1 : "";
    snprintf(bad, sizeof(bad), "%s", tail);
    CHECK(!compat_probe_eval(bad, why, sizeof(why)), "T03 reject missing identity field (unknown is not pass)");

    static const struct { const char *key, *val; } capcases[] = {
        {"MISSING", "curl,"}, {"TIMEOUT_K", "1"}, {"SHA_EMPTY", "bad"},
        {"OPENSSL_EMPTY", "bad"}, {"CMP_RC", "1"}, {"FLOCK_N_RC", "1"}
    };
    for (size_t i = 0; i < sizeof(capcases) / sizeof(capcases[0]); i++) {
        snprintf(bad, sizeof(bad), "%s", caps);
        int set = t_kv_set(bad, sizeof(bad), capcases[i].key, capcases[i].val);
        char lbl[160]; snprintf(lbl, sizeof(lbl), "T03 reject bad capability %s", capcases[i].key);
        CHECK(set && !compat_caps_eval(bad, why, sizeof(why)), lbl);
    }
    snprintf(bad, sizeof(bad), "%s", strchr(caps, '\n') + 1);
    CHECK(!compat_caps_eval(bad, why, sizeof(why)), "T03 reject missing capability field");
    snprintf(bad, sizeof(bad), "TRUSTC=0\nCOMPAT22=0\nABCONFLICT=0\nUNITSMATCH=1\n");
    CHECK(compat_extra1_eval(bad, why, sizeof(why)), "T03 clean trust/AB/unit conflict precheck accepted");
    t_kv_set(bad, sizeof(bad), "UNITSMATCH", "0");
    CHECK(!compat_extra1_eval(bad, why, sizeof(why)), "T03 mismatched systemd units rejected before write");
    snprintf(bad, sizeof(bad), "TRUSTC=0\nCOMPAT22=0\nABCONFLICT=0\nUNITSMATCH=1\n");
    t_kv_set(bad, sizeof(bad), "TRUSTC", "1");
    CHECK(!compat_extra1_eval(bad, why, sizeof(why)), "T03 pre-existing ota-trust conflict rejected");
    snprintf(bad, sizeof(bad), "RECONFLICT=0\nGUARDCONFLICT=0\nSYSRO=1\nSYSAVAIL=200000\nDAILYSTATE=active\nUPDATESTATE=inactive\n");
    CHECK(compat_extra2_eval(bad, why, sizeof(why)), "T03 clean recovery/systemd-mount precheck accepted");
    t_kv_set(bad, sizeof(bad), "SYSRO", "0");
    CHECK(!compat_extra2_eval(bad, why, sizeof(why)), "T03 systemd unit mount not read-only rejected");
    snprintf(bad, sizeof(bad), "RECONFLICT=0\nGUARDCONFLICT=0\nSYSRO=1\nSYSAVAIL=200000\nDAILYSTATE=active\nUPDATESTATE=inactive\n");
    t_kv_set(bad, sizeof(bad), "GUARDCONFLICT", "1");
    CHECK(!compat_extra2_eval(bad, why, sizeof(why)), "T03 existing guard conflict rejected");
    snprintf(bad, sizeof(bad), "RECONFLICT=0\nGUARDCONFLICT=0\nSYSRO=1\nSYSAVAIL=200000\nDAILYSTATE=active\nUPDATESTATE=inactive\n");
    t_kv_set(bad, sizeof(bad), "UPDATESTATE", "failed");
    CHECK(!compat_extra2_eval(bad, why, sizeof(why)), "T03 failed updater service is not accepted as quiescible");
}

static void test_04_strict_verify_matrix(void) {
    printf("\n[T04] strict post-install acceptance matrix: communication is not success\n");
    char base[4096], bad[4096], why[240]; int rc = -1;
    make_good_state(base, sizeof(base), 8);
    CHECK(strict_verify_eval(base, why, sizeof(why)), "T04 exact v8/enabled/timer active/no hold/v8 transaction/root ro accepted");
    static const struct { const char *key, *val; } cases[] = {
        {"AUTOVER", "7"}, {"TIMER_ENABLED", "disabled"}, {"TIMER_ACTIVE", "inactive"},
        {"HOLD", "1"}, {"ROFAIL", "1"}, {"RESCUE_STATE", "upgrading"},
        {"RECOVERY_ACTIVE", "inactive"}, {"ROOT_OPTS", "rw,relatime,data=ordered"},
        {"HOST", "other-device"}
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        snprintf(bad, sizeof(bad), "%s", base);
        int set = t_kv_set(bad, sizeof(bad), cases[i].key, cases[i].val);
        char lbl[160]; snprintf(lbl, sizeof(lbl), "T04 reject strict-condition %s", cases[i].key);
        CHECK(set && !strict_verify_eval(bad, why, sizeof(why)), lbl);
    }
    snprintf(bad, sizeof(bad), "%s", base);
    t_kv_set(bad, sizeof(bad), "AUTOVER", "9");
    t_kv_set(bad, sizeof(bad), "ABLINE", "A 8 B 0 8 5");
    CHECK(!strict_verify_eval(bad, why, sizeof(why)), "T04 reject v9 version with mismatched AB state");
    t_kv_set(bad, sizeof(bad), "ABLINE", "A 9 B 8 9 5");
    CHECK(strict_verify_eval(bad, why, sizeof(why)), "T04 accept v9 only with complete consistent AB state");
    t_kv_set(bad, sizeof(bad), "ABLINE", "garbage 9");
    CHECK(!strict_verify_eval(bad, why, sizeof(why)), "T04 reject malformed AB state");
    snprintf(bad, sizeof(bad), "%s", base);
    t_kv_set(bad, sizeof(bad), "AUTOVER", "08");
    CHECK(!strict_verify_eval(bad, why, sizeof(why)), "T04 reject non-canonical leading-zero version");
    snprintf(bad, sizeof(bad), "%s", base);
    t_kv_set(bad, sizeof(bad), "ABLINE", "");
    CHECK(!strict_verify_eval(bad, why, sizeof(why)) && strict_verify_status(bad, why, sizeof(why)) == STRICT_UNKNOWN, "T04 v8 missing AB state rejected (UNKNOWN)");
    snprintf(bad, sizeof(bad), "%s", base);
    t_kv_set(bad, sizeof(bad), "ABLINE", "B 8 A 0 8 5");
    CHECK(!strict_verify_eval(bad, why, sizeof(why)), "T04 v8 non-canonical active slot rejected");
    snprintf(bad, sizeof(bad), "%s", base);
    char dup[4608]; snprintf(dup, sizeof(dup), "%sAUTOVER=8\n", bad);
    CHECK(strict_verify_status(dup, why, sizeof(why)) == STRICT_UNKNOWN, "T04 duplicate field is malformed -> UNKNOWN");
    snprintf(bad, sizeof(bad), "%s", base);
    char *mf = strstr(bad, "TIMER_ENABLED=");
    if (mf) { char *me = strchr(mf, '\n'); if (me) memmove(mf, me + 1, strlen(me + 1) + 1); }
    CHECK(strict_verify_status(bad, why, sizeof(why)) == STRICT_UNKNOWN, "T04 missing required field -> UNKNOWN not pass");
    snprintf(bad, sizeof(bad), "%s", base);
    t_kv_set(bad, sizeof(bad), "ROOT_OPTS", "rw,relatime");
    CHECK(strict_verify_status(bad, why, sizeof(why)) == STRICT_FAIL, "T04 structurally complete root-rw is FAIL not pass");
    CHECK(parse_au_rc("noise\nAU_RC=0\nrest", &rc) && rc == 0, "T04 parse exact AU_RC=0 line");
    CHECK(parse_au_rc("AU_RC=7\r\n", &rc) && rc == 7, "T04 parse AU_RC=7 line");
    CHECK(!parse_au_rc("prefix AU_RC=0\n", &rc), "T04 reject AU_RC not at line start");
    CHECK(!parse_au_rc("AU_RC=0x\n", &rc), "T04 reject malformed AU_RC");
    CHECK(!parse_au_rc("no rc here", &rc), "T04 reject absent AU_RC");
}

static void test_05_install_success_4445(void) {
    printf("\n[T05] correct completion over 4445: strict success and no duplicate install\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server();
    CHECK(fake_srv_start(4445, 0) == 0, "T05 fake car shell bound on 127.0.0.1:4445");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0;
    int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_DONE, "T05 complete verified install returns DONE");
    CHECK(s_install_state == INSTALL_STATE_SUCCESS, "T05 state is SUCCESS");
    CHECK(s_led_state == LED_DONE, "T05 GREEN_SOLID after strict success");
    CHECK(g_state_at_success_mark == LED_WORK && g_finish_at_success_mark == 0 && g_log_success_at_success_mark == 0,
          "T05 success is not published before the durable NORMAL seal (no GREEN_SOLID/UART success at marker time)");
    CHECK(g_last_led_r == 0 && g_last_led_g == 128 && g_last_led_b == 0,
          "T05 GREEN_SOLID writes literal green frame (not off)");
    CHECK(log_contains("ER6_SIGNAL state=SUCCESS led=GREEN_SOLID manual=none phase=post-verify") &&
          log_count("ER6_SIGNAL state=SUCCESS led=GREEN_SOLID manual=none phase=post-verify") == 2,
          "T05 success state/LED/manual signal is in BOTH UART and Flash");
    CHECK(atomic_load(&f_finish_normal_calls) == 1, "T05 finish_normal called once");
    CHECK(atomic_load(&g_srv_step3_count) == 1, "T05 install.sh sent once");
    CHECK(atomic_load(&g_srv_echo_lines) == 1, "T05 embedded base64 uploaded once");
    CHECK(atomic_load(&g_srv_state_replies) >= 2, "T05 pre and post state probes answered");
    CHECK(strcmp(g_last_state_name, "SUCCESS") == 0, "T05 last persistent state marker is SUCCESS");
    CHECK(log_contains("STATE: UNKNOWN"), "T05 UNKNOWN marker written before install.sh");
    CHECK(wait_for_log("er6-installer: ER6_INSTALL_STATE=SUCCESS", 500), "T05 UART/Flash emit explicit SUCCESS state");
    CHECK(log_contains("ER6_ENTRY_STATE=V7_HEALTHY"), "T05 preflight classifies the v7 baseline as V7_HEALTHY");
    CHECK(log_contains("ER6_ENTRY_DECISION=UPGRADE_V7_TO_V8 gate=PASS"), "T05 upgrade runs only after the unified gate passes");
    int r2 = installer_attempt(&fails);
    CHECK(r2 == INSTALL_ATTEMPT_DONE && atomic_load(&g_srv_step3_count) == 1,
          "T05 second attempt strict-verifies already installed and does not reinstall");
    CHECK(log_contains("ER6_ENTRY_STATE=V8_PLUS_HEALTHY") && log_contains("ER6_ENTRY_DECISION=SKIP_HEALTHY"),
          "T05 repeat attempt classifies healthy v8 and explicitly SKIPs");
    CHECK(atomic_load(&g_srv_entry_replies) == 3, "T05 presence probe ran preflight, post-install acceptance and skip verification");
    fake_srv_stop();
}

static void test_08_install_4444_oneshot(void) {
    printf("\n[T08] correct completion over 4444 one-shot path\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server();
    CHECK(fake_srv_start(4444, 0) == 0, "T08 fake car shell bound on 127.0.0.1:4444");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0; int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_DONE, "T08 4444 one-shot path completes");
    CHECK(atomic_load(&g_srv_step3_count) == 1 && atomic_load(&g_srv_echo_lines) == 1, "T08 4444 connection used for upload/install once");
    CHECK(s_install_state == INSTALL_STATE_SUCCESS && s_led_state == LED_DONE, "T08 strict success and GREEN_SOLID via 4444");
    fake_srv_stop();
}

static void test_09_compat_fail_no_write(void) {
    printf("\n[T09] compatibility failure stops before system write\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server();
    CHECK(t_kv_set(g_srv_state_pre, sizeof(g_srv_state_pre), "HOST", "other-device"), "T09 prepare incompatible identity");
    CHECK(fake_srv_start(4445, 0) == 0, "T09 fake incompatible car shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0; int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP, "T09 incompatible device stops installer");
    CHECK(s_install_state == INSTALL_STATE_NOT_EXECUTED, "T09 state is NOT_EXECUTED (no persistent write)");
    CHECK(s_led_state == LED_ISOLATED, "T09 RED_SOLID safety hold after rejected compatibility");
    CHECK(atomic_load(&g_srv_step3_count) == 0, "T09 no install.sh command sent");
    CHECK(atomic_load(&g_srv_echo_lines) == 0, "T09 no package upload sent");
    CHECK(atomic_load(&g_srv_caps_replies) == 0, "T09 identity mismatch is blocked at classification, before any capability probe");
    CHECK(strcmp(g_last_state_name, "NOT_EXECUTED") == 0, "T09 last persistent state marker NOT_EXECUTED");
    CHECK(log_contains("ER6_ENTRY_STATE=BLOCKED_CONFIG_MISMATCH") && log_contains("ER6_ENTRY_DECISION=STOP"),
          "T09 identity mismatch is reported as BLOCKED_CONFIG_MISMATCH with a STOP decision");
    fake_srv_stop();
}

static void test_10_disconnect_unknown_readonly_recovery(void) {
    printf("\n[T10] disconnect during install.sh -> UNKNOWN, no auto reinstall, read-only recovery only\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server(); g_srv_step3_mode = 2; // close the connection right after receiving step3
    CHECK(fake_srv_start(4445, 0) == 0, "T10 fake shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0; int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_UNKNOWN, "T10 disconnect after write start returns UNKNOWN");
    CHECK(s_install_state == INSTALL_STATE_UNKNOWN, "T10 state is UNKNOWN");
    CHECK(s_led_state == LED_ISOLATED, "T10 RED_SOLID (LED_ISOLATED) for UNKNOWN");
    CHECK(strcmp(g_last_state_name, "UNKNOWN") == 0, "T10 persistent state marker UNKNOWN");
    CHECK(log_contains("STATE: UNKNOWN") && log_contains("no automatic retry"), "T10 serial/Flash log explicitly say UNKNOWN/no retry");
    CHECK(atomic_load(&f_finish_normal_calls) == 0, "T10 no false SUCCESS after disconnect");
    CHECK(atomic_load(&g_srv_step3_count) == 1, "T10 install.sh occurred exactly once");
    s_unknown_hold = true;
    int ur = installer_recovery_attempt();
    CHECK(ur == INSTALL_STATE_SUCCESS, "T10 later strict read-only verification may resolve UNKNOWN");
    CHECK(atomic_load(&g_srv_step3_count) == 1, "T10 recovery never sent install.sh again");
    CHECK(atomic_load(&g_srv_echo_lines) == 1, "T10 recovery never uploaded package again");
    fake_srv_stop();
}

static void test_11_timeout_task_still_running(void) {
    printf("\n[T11] timeout while remote task may still run -> UNKNOWN; read-only verification catches later completion\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server(); g_srv_step3_mode = 3; // accept step3, hold answer 300ms (task "still running")
    s_step3_timeout_ms = 150;
    CHECK(fake_srv_start(4445, 0) == 0, "T11 fake shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0; int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_UNKNOWN, "T11 timeout after write start returns UNKNOWN");
    CHECK(s_install_state == INSTALL_STATE_UNKNOWN && s_led_state == LED_ISOLATED, "T11 UNKNOWN state + LED isolated (red solid)");
    CHECK(log_contains("ER6_SIGNAL state=UNKNOWN led=RED_SOLID manual=required phase=write-timeout"),
          "T11 timeout UNKNOWN logs RED_SOLID + manual intervention");
    CHECK(atomic_load(&g_srv_step3_count) == 1, "T11 timed-out step3 was sent once");
    CHECK(atomic_load(&f_finish_normal_calls) == 0, "T11 no false success on timeout");
    s_unknown_hold = true;
    int ur = installer_recovery_attempt();
    CHECK(ur == INSTALL_STATE_SUCCESS, "T11 same remote task later completes; only read-only verify resolves it");
    CHECK(atomic_load(&g_srv_step3_count) == 1, "T11 timed-out operation was never auto-retried");
    CHECK(atomic_load(&f_finish_normal_calls) == 1, "T11 finish_normal only after strict verification");
    fake_srv_stop();
}

static void test_12_reboot_keeps_unknown(void) {
    printf("\n[T12] ESP32 reboot with persisted UNKNOWN: LED fault, no install, read-only only\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server();
    CHECK(fake_srv_start(4445, 0) == 0, "T12 fake shell bound for recovery probing");
    g_prev_install_state = ER6_PREV_INSTALL_UNKNOWN;
    app_main();
    CHECK(g_prev_state_reads == 1, "T12 boot read prior state before starting new run");
    CHECK(s_unknown_hold == true, "T12 boot latches persistent UNKNOWN");
    CHECK(s_install_state == INSTALL_STATE_UNKNOWN && s_led_state == LED_ISOLATED, "T12 boot state UNKNOWN -> LED isolated");
    CHECK(log_contains("STATE: UNKNOWN") && log_contains("previous boot ended unconfirmed"), "T12 boot serial/Flash records persisted UNKNOWN");
    CHECK(log_contains("ER6_SIGNAL state=UNKNOWN led=RED_SOLID manual=required phase=boot-recovery"),
          "T12 reboot records RED_SOLID + manual intervention for persisted UNKNOWN");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    installer_control_reset();
    pthread_t ith;
    CHECK(pthread_create(&ith, NULL, installer_thread_main, NULL) == 0, "T12 start installer task after reboot");
    CHECK(wait_for_log("persisted UNKNOWN from previous boot", 2000), "T12 task announces no auto install retry");
    CHECK(wait_for_inst_delay(1, 2500), "T12 task parks in read-only retry after inconclusive verify");
    CHECK(atomic_load(&g_srv_step3_count) == 0, "T12 reboot did NOT re-send install.sh");
    CHECK(atomic_load(&g_srv_echo_lines) == 0, "T12 reboot did NOT re-upload package");
    CHECK(s_install_state == INSTALL_STATE_UNKNOWN && s_led_state == LED_ISOLATED, "T12 UNKNOWN remains isolated until proven");
    installer_request_exit(); pthread_join(ith, NULL);
    fake_srv_stop();
}

static void test_13_postverify_failures_no_false_success(void) {
    printf("\n[T13] post-install mismatches/restore failure are FAILED, never SUCCESS\n");
    int fails = 0, r;
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server();
    t_kv_set(g_srv_state_post, sizeof(g_srv_state_post), "AUTOVER", "7");
    CHECK(fake_srv_start(4445, 0) == 0, "T13 fake shell bound for version-mismatch case");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_FAILED, "T13 AU_RC=0 but wrong updater version -> FAILED");
    CHECK(atomic_load(&f_finish_normal_calls) == 0 && s_led_state == LED_FAULT, "T13 version mismatch no success LED/log");
    CHECK(atomic_load(&g_srv_step3_count) == 1, "T13 mismatch path did not retry install.sh");
    fake_srv_stop();

    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server();
    t_kv_set(g_srv_state_post, sizeof(g_srv_state_post), "ROFAIL", "1");
    t_kv_set(g_srv_state_post, sizeof(g_srv_state_post), "ROOT_OPTS", "rw,relatime,data=ordered");
    CHECK(fake_srv_start(4445, 0) == 0, "T13 fake shell bound for root-restore-failure case");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_FAILED, "T13 root restore failure -> FAILED");
    CHECK(atomic_load(&f_finish_normal_calls) == 0 && s_led_state == LED_FAULT, "T13 root restore failure never reports SUCCESS");
    CHECK(atomic_load(&g_srv_step3_count) == 1, "T13 root failure not auto-retried");
    fake_srv_stop();
}

static void test_14_persist_failure_blocks_write(void) {
    printf("\n[T14] if UNKNOWN cannot be flushed to Flash, do not send install.sh\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server(); g_state_mark_fail = 1;
    CHECK(fake_srv_start(4445, 0) == 0, "T14 fake shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0; int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP, "T14 persistence failure stops installer");
    CHECK(s_install_state == INSTALL_STATE_NOT_EXECUTED, "T14 no persistent write started -> NOT_EXECUTED");
    CHECK(atomic_load(&g_srv_step3_count) == 0, "T14 install.sh NOT sent after failed UNKNOWN persistence");
    CHECK(atomic_load(&g_srv_echo_lines) == 1, "T14 upload happened only in /tmp before the guard");
    CHECK(atomic_load(&f_finish_normal_calls) == 0, "T14 no false success");
    fake_srv_stop();
    g_state_mark_fail = 0;
}


static void test_15_postverify_inconclusive_is_unknown(void) {
    printf("\n[T15] incomplete/malformed strict evidence stays UNKNOWN (not FAILED, not SUCCESS)\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server();
    size_t l = strlen(g_srv_state_post);
    snprintf(g_srv_state_post + l, sizeof(g_srv_state_post) - l, "TIMER_ENABLED=enabled\n"); // duplicate => malformed
    CHECK(fake_srv_start(4445, 0) == 0, "T15 fake shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0; int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_UNKNOWN && s_install_state == INSTALL_STATE_UNKNOWN, "T15 malformed post evidence -> UNKNOWN");
    CHECK(s_led_state == LED_ISOLATED && atomic_load(&f_finish_normal_calls) == 0, "T15 malformed evidence no GREEN_SOLID/no success");
    CHECK(atomic_load(&g_srv_step3_count) == 1, "T15 malformed evidence does not auto-retry");
    fake_srv_stop();
}

static void test_16_success_seal_failure_not_done(void) {
    printf("\n[T16] if NORMAL seal fails, strict success is not reported and LED stays fault\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server(); g_finish_normal_fail = 1;
    CHECK(fake_srv_start(4445, 0) == 0, "T16 fake shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0; int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_UNKNOWN && s_install_state == INSTALL_STATE_UNKNOWN, "T16 failed finish_normal prevents SUCCESS");
    CHECK(s_led_state == LED_ISOLATED, "T16 LED stays ISOLATED when NORMAL seal fails");
    CHECK(atomic_load(&f_finish_normal_calls) == 1 && atomic_load(&g_srv_step3_count) == 1, "T16 seal attempted once; no auto retry");
    CHECK(g_state_at_success_mark == LED_WORK && g_finish_at_success_mark == 0,
          "T16 seal-failure path never showed GREEN_SOLID before the NORMAL seal");
    CHECK(!log_contains("er6-installer: ER6_INSTALL_STATE=SUCCESS"), "T16 no UART SUCCESS line on failed seal");
    CHECK(strcmp(g_last_state_name, "UNKNOWN") == 0, "T16 latest state marker is UNKNOWN after failed seal");
    fake_srv_stop();
}


static void test_06_led_ap_events_and_error_paths(void) {
    printf("\n[T06] LED I/O, AP event state, DHCP lease error path\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    led_init();
    CHECK(s_led != NULL && atomic_load(&f_led_new_calls) == 1, "T06 led_init creates LED strip once");
    CHECK(g_last_led_format == LED_STRIP_COLOR_COMPONENT_FMT_RGB, "T06 LED wire order RGB (board R/G reversed vs GRB; measured 2026-12-24)");
    led_set(10, 20, 30);
    CHECK(g_last_led_r == 10 && g_last_led_g == 20 && g_last_led_b == 30 && atomic_load(&f_led_set_pixel_calls) == 1 && atomic_load(&f_led_refresh_calls) == 1, "T06 led_set writes pixel and refreshes once");
    s_ap_started = false;
    wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_AP_START, NULL);
    CHECK(s_ap_started == true, "T06 AP_START event marks AP started");
    wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_AP_STOP, NULL);
    CHECK(s_ap_started == false, "T06 AP_STOP event clears AP started");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 1;
    char ips[2][16]; memset(ips, 0, sizeof(ips));
    CHECK(ap_get_client_ips(ips, 2) == 0, "T06 associated AP client without DHCP lease yields no target");
    g_fake_dhcp_zero = 0;
    CHECK(ap_get_client_ips(ips, 2) == 1 && strcmp(ips[0], "127.0.0.1") == 0, "T06 DHCP lease MAC match yields client IP");
    g_fake_ap_clients = 0;
    CHECK(ap_get_client_ips(ips, 2) == 0, "T06 no AP clients yields no target");
}

static void test_07_boot_indicator_fail_closed(void) {
    printf("\n[T07] startup failures fail closed; no misleading web URL\n");
    for (int stage = 1; stage <= 4; ++stage) {
        fake_env_reset(); reset_runtime_state(); g_fail_led_stage = stage;
        app_main();
        CHECK(s_led_state == LED_ISOLATED, "T07 LED startup failure marks isolation");
        CHECK(atomic_load(&f_task_create_calls) == 0 && atomic_load(&f_wifi_start_calls) == 0,
              "T07 LED startup failure prevents installer and AP startup");
        CHECK(log_contains("BOOT FAULT: LED initialization/output failed") && log_contains("FAIL:"),
              "T07 startup failure reported to UART and persistent log");
        CHECK(atomic_load(&f_finish_normal_calls) == 0, "T07 no NORMAL/success on LED failure");
    }
    fake_env_reset(); reset_runtime_state(); g_fail_task = 1;
    app_main();
    CHECK(s_led_state == LED_ISOLATED && atomic_load(&f_task_create_calls) == 1,
          "T07 LED task failure prevents installer task creation");
    CHECK(atomic_load(&f_wifi_start_calls) == 0 && g_last_led_r == 128 && g_last_led_g == 0,
          "T07 LED task failure preserves red fault if driver is working");
    CHECK(log_contains("BOOT FAULT: LED task creation failed") && log_contains("FAIL:") && atomic_load(&f_finish_normal_calls) == 0,
          "T07 LED task failure reported, not success");
    fake_env_reset(); reset_runtime_state(); g_fail_task = 2;
    app_main();
    CHECK(s_led_state == LED_ISOLATED && atomic_load(&f_task_create_calls) == 2,
          "T07 installer task creation failure sets LED fault");
    CHECK(log_contains("BOOT FAULT: installer task creation failed") && log_contains("FAIL:") && atomic_load(&f_finish_normal_calls) == 0,
          "T07 installer startup failure reported, not success");
    fake_env_reset(); reset_runtime_state();
    app_main();
    wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_AP_START, NULL);
    CHECK(atomic_load(&f_web_start_calls) == 1 && log_contains("read-only diagnostics HTTP ready: http://192.168.4.1/") && log_contains("no write API"),
          "T07 normal boot starts GET-only diagnostics HTTP once");
    CHECK(log_contains("read-only diagnostics on GET /") && !log_contains("no web service"),
          "T07 AP event log reports read-only diagnostics only");
}


static void test_17_entry_state_classification(void) {
    printf("\n[T17] unified install-entry classification: 3 healthy classes + 5 blocked classes\n");
    char s7[4096], s8[4096], sn[4096], e7[1024], e8[1024], e0[1024], bad[4096], ebad[1024];
    install_entry_verdict_t v;
    make_good_state(s7, sizeof(s7), 7); make_good_entry(e7, sizeof(e7), 7);
    make_good_state(s8, sizeof(s8), 8); make_good_entry(e8, sizeof(e8), 8);
    make_not_installed_state(sn, sizeof(sn));
    snprintf(e0, sizeof(e0), "AVFILE=0\nARTIFACTS=0\nRESCUEDIR=0\nABFILE=0\n");

    install_entry_classify(s7, e7, false, &v);
    CHECK(v.state == ENTRY_STATE_V7_HEALTHY && v.version_known && v.version == 7 && strcmp(v.reason, "v7_baseline_ok") == 0,
          "T17 intact v7 -> V7_HEALTHY (reason v7_baseline_ok)");
    install_entry_classify(s8, e8, false, &v);
    CHECK(v.state == ENTRY_STATE_V8_PLUS_HEALTHY && v.version == 8 && strcmp(v.reason, "v8_plus_healthy") == 0,
          "T17 strict-healthy v8 -> V8_PLUS_HEALTHY");
    snprintf(bad, sizeof(bad), "%s", s8);
    t_kv_set(bad, sizeof(bad), "AUTOVER", "9");
    t_kv_set(bad, sizeof(bad), "ABLINE", "A 9 B 8 9 5");
    install_entry_classify(bad, e8, false, &v);
    CHECK(v.state == ENTRY_STATE_V8_PLUS_HEALTHY && v.version == 9,
          "T17 strict-healthy v9 -> V8_PLUS_HEALTHY (newer healthy is never a downgrade branch)");
    install_entry_classify(sn, e0, false, &v);
    CHECK(v.state == ENTRY_STATE_NOT_INSTALLED && !v.version_known, "T17 clean target with no version/artifacts -> NOT_INSTALLED");

    snprintf(bad, sizeof(bad), "%s", s7); t_kv_set(bad, sizeof(bad), "HOST", "other-device");
    install_entry_classify(bad, e7, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_CONFIG_MISMATCH && strcmp(v.reason, "target_identity") == 0,
          "T17 identity mismatch -> BLOCKED_CONFIG_MISMATCH/target_identity");
    snprintf(bad, sizeof(bad), "%s", sn); t_kv_set(bad, sizeof(bad), "HOST", "other-device");
    install_entry_classify(bad, e0, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_CONFIG_MISMATCH,
          "T17 not-installed evidence cannot bypass the target identity check");

    install_entry_classify(NULL, e7, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_VERSION_UNKNOWN, "T17 absent state evidence -> BLOCKED_VERSION_UNKNOWN (never NOT_INSTALLED)");
    install_entry_classify(s7, NULL, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_VERSION_UNKNOWN && strstr(v.detail, "presence"),
          "T17 missing presence evidence -> BLOCKED_VERSION_UNKNOWN");
    install_entry_classify(strchr(s7, '\n') + 1, e7, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_VERSION_UNKNOWN && strstr(v.detail, "UID"),
          "T17 missing mandatory state field -> BLOCKED_VERSION_UNKNOWN");
    snprintf(bad, sizeof(bad), "%s", s7); t_kv_set(bad, sizeof(bad), "AUTOVER", "not-a-version");
    install_entry_classify(bad, e7, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_VERSION_UNKNOWN && strcmp(v.reason, "version_malformed") == 0,
          "T17 malformed version -> BLOCKED_VERSION_UNKNOWN");
    snprintf(bad, sizeof(bad), "%s", s7); t_kv_set(bad, sizeof(bad), "AUTOVER", "6");
    install_entry_classify(bad, e7, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_VERSION_UNKNOWN && strcmp(v.reason, "unsupported_version") == 0,
          "T17 old unsupported version -> BLOCKED_VERSION_UNKNOWN");

    snprintf(bad, sizeof(bad), "%s", s7); t_kv_set(bad, sizeof(bad), "B3", "0000");
    install_entry_classify(bad, e7, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_INCOMPLETE && strcmp(v.reason, "v7_baseline_mismatch") == 0,
          "T17 damaged v7 baseline -> BLOCKED_INCOMPLETE/v7_baseline_mismatch");
    snprintf(ebad, sizeof(ebad), "%s", e0); t_kv_set(ebad, sizeof(ebad), "ARTIFACTS", "1");
    install_entry_classify(sn, ebad, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_INCOMPLETE && strcmp(v.reason, "not_installed_with_remnants") == 0,
          "T17 missing version file with install remnants -> BLOCKED_INCOMPLETE");
    snprintf(bad, sizeof(bad), "%s", s8); t_kv_set(bad, sizeof(bad), "ABLINE", "");
    install_entry_classify(bad, e8, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_INCOMPLETE && strcmp(v.reason, "v8_state_incomplete") == 0,
          "T17 v8 with missing updater-ab state -> BLOCKED_INCOMPLETE");
    snprintf(ebad, sizeof(ebad), "%s", e8); t_kv_set(ebad, sizeof(ebad), "ABFILE", "0");
    install_entry_classify(s8, ebad, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_INCOMPLETE, "T17 v8 with ABFILE=0 -> BLOCKED_INCOMPLETE");

    snprintf(bad, sizeof(bad), "%s", s7); t_kv_set(bad, sizeof(bad), "RESCUE_STATE", "upgrading");
    install_entry_classify(bad, e7, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_UPGRADING && strcmp(v.reason, "rescue_transition_in_progress") == 0,
          "T17 RESCUE_STATE=upgrading -> BLOCKED_UPGRADING");
    snprintf(bad, sizeof(bad), "%s", s7); t_kv_set(bad, sizeof(bad), "TX_PENDING", "1");
    install_entry_classify(bad, e7, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_UPGRADING, "T17 v7 TX_PENDING=1 -> BLOCKED_UPGRADING");
    snprintf(bad, sizeof(bad), "%s", s7); t_kv_set(bad, sizeof(bad), "TX_LOCK", "1");
    install_entry_classify(bad, e7, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_UPGRADING, "T17 v7 TX_LOCK=1 -> BLOCKED_UPGRADING");
    snprintf(bad, sizeof(bad), "%s", s8); t_kv_set(bad, sizeof(bad), "RESCUE_STATE", "rolling-back");
    install_entry_classify(bad, e8, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_UPGRADING, "T17 v8 RESCUE_STATE=rolling-back -> BLOCKED_UPGRADING");

    install_entry_classify(s8, e8, true, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_TIMEOUT_UNCONFIRMED && strcmp(v.reason, "timeout_unconfirmed") == 0,
          "T17 timeout-unconfirmed override wins even over a healthy state (no auto retry)");

    snprintf(bad, sizeof(bad), "%s", s8); t_kv_set(bad, sizeof(bad), "HOLD", "1");
    install_entry_classify(bad, e8, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_CONFIG_MISMATCH && strcmp(v.reason, "v8_unhealthy") == 0,
          "T17 v8 with HOLD=1 -> BLOCKED_CONFIG_MISMATCH/v8_unhealthy");
    snprintf(bad, sizeof(bad), "%s", s8); t_kv_set(bad, sizeof(bad), "ROOT_OPTS", "rw,relatime");
    install_entry_classify(bad, e8, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_CONFIG_MISMATCH, "T17 v8 root not read-only -> BLOCKED_CONFIG_MISMATCH");
    snprintf(bad, sizeof(bad), "%s", s8); t_kv_set(bad, sizeof(bad), "ABLINE", "A 8 B 0 8");
    install_entry_classify(bad, e8, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_VERSION_UNKNOWN && strcmp(v.reason, "v8_evidence_incomplete") == 0,
          "T17 malformed v8 AB evidence -> BLOCKED_VERSION_UNKNOWN");
    snprintf(bad, sizeof(bad), "%s", s7); t_kv_set(bad, sizeof(bad), "RESCUE_STATE", "v8");
    install_entry_classify(bad, e7, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_CONFIG_MISMATCH && strcmp(v.reason, "v7_rescue_state_mismatch") == 0,
          "T17 v7 with v8 rescue state -> BLOCKED_CONFIG_MISMATCH");
}

static void test_18_not_installed_refuses_fresh_install(void) {
    printf("\n[T18] NOT_INSTALLED without authorised fresh package: explicit refusal, zero writes\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    t_make_good_server();
    make_not_installed_state(g_srv_state_pre, sizeof(g_srv_state_pre));
    snprintf(g_srv_entry, sizeof(g_srv_entry), "AVFILE=0\nARTIFACTS=0\nRESCUEDIR=0\nABFILE=0\n");
    CHECK(fake_srv_start(4445, 0) == 0, "T18 fake car shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0;
    int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP, "T18 not-installed target stops instead of trying a fresh install");
    CHECK(s_install_state == INSTALL_STATE_NOT_EXECUTED && s_led_state == LED_ISOLATED, "T18 state NOT_EXECUTED + LED isolated");
    CHECK(atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_echo_lines) == 0, "T18 no install.sh and no upload were sent");
    CHECK(atomic_load(&g_srv_caps_replies) == 0 && atomic_load(&g_srv_extra_replies) == 0, "T18 no compatibility probes beyond state/presence");
    CHECK(log_contains("ER6_ENTRY_STATE=NOT_INSTALLED"), "T18 logs classification NOT_INSTALLED");
    CHECK(log_contains("ER6_ENTRY_DECISION=REFUSE_FRESH_UNSUPPORTED"), "T18 logs REFUSE_FRESH_UNSUPPORTED decision");
    CHECK(log_contains("暂不支持首次安装"), "T18 reports the explicit Chinese message: 暂不支持首次安装");
    CHECK(!log_contains("ER6_ENTRY_DECISION=UPGRADE"), "T18 not-installed branch never enters the upgrade path");
    CHECK(atomic_load(&f_finish_normal_calls) == 0, "T18 no success is claimed for a refused fresh install");
    CHECK(strcmp(g_last_state_name, "NOT_EXECUTED") == 0, "T18 persistent state stays NOT_EXECUTED");
    fake_srv_stop();
}

static void test_19_blocked_states_stop_without_write(void) {
    printf("\n[T19] blocked state matrix end-to-end: STOP before any persistent write\n");
    int fails = 0, r;

    // (a) version unknown
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    t_kv_set(g_srv_state_pre, sizeof(g_srv_state_pre), "AUTOVER", "");
    CHECK(fake_srv_start(4445, 0) == 0, "T19a fake shell bound for unknown version");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_NOT_EXECUTED && s_led_state == LED_ISOLATED,
          "T19a unknown version -> STOP/NOT_EXECUTED/RED_SOLID hold");
    CHECK(atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_echo_lines) == 0, "T19a unknown version: zero writes");
    CHECK(log_contains("ER6_ENTRY_STATE=BLOCKED_VERSION_UNKNOWN") && log_contains("ER6_ENTRY_DECISION=STOP"),
          "T19a unknown version logged with STOP decision");
    fake_srv_stop();

    // (b) incomplete v7 install
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    t_kv_set(g_srv_state_pre, sizeof(g_srv_state_pre), "B1", "0000000000000000000000000000000000000000000000000000000000000000");
    CHECK(fake_srv_start(4445, 0) == 0, "T19b fake shell bound for incomplete install");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_NOT_EXECUTED,
          "T19b incomplete v7 baseline -> STOP/NOT_EXECUTED");
    CHECK(atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_echo_lines) == 0 && atomic_load(&g_srv_caps_replies) == 0,
          "T19b incomplete v7 baseline: no probes beyond state/presence, zero writes");
    CHECK(log_contains("ER6_ENTRY_STATE=BLOCKED_INCOMPLETE"), "T19b incomplete install logged");
    fake_srv_stop();

    // (c) upgrade in progress
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    t_kv_set(g_srv_state_pre, sizeof(g_srv_state_pre), "RESCUE_STATE", "upgrading");
    CHECK(fake_srv_start(4445, 0) == 0, "T19c fake shell bound for in-progress transition");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_NOT_EXECUTED,
          "T19c RESCUE_STATE=upgrading -> STOP/NOT_EXECUTED");
    CHECK(atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_echo_lines) == 0,
          "T19c in-progress upgrade: zero writes");
    CHECK(log_contains("ER6_ENTRY_STATE=BLOCKED_UPGRADING"), "T19c upgrading state logged");
    fake_srv_stop();

    // (d) config mismatch found by the unified gate (v7 timer disabled)
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    t_kv_set(g_srv_state_pre, sizeof(g_srv_state_pre), "TIMER_ENABLED", "disabled");
    CHECK(fake_srv_start(4445, 0) == 0, "T19d fake shell bound for gate config mismatch");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_NOT_EXECUTED,
          "T19d v7 timer disabled -> gate STOP/NOT_EXECUTED");
    CHECK(atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_caps_replies) == 1 && atomic_load(&g_srv_extra_replies) == 2,
          "T19d gate rejects with zero writes but still collects all read-only gate probes");
    CHECK(log_contains("ER6_ENTRY_STATE=V7_HEALTHY") && log_contains("ER6_ENTRY_DECISION=STOP state=BLOCKED_CONFIG_MISMATCH"),
          "T19d logs V7_HEALTHY observation then BLOCKED_CONFIG_MISMATCH decision");
    fake_srv_stop();

    // (e) dependency capability missing: gate must stop before write
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    t_kv_set(g_srv_caps, sizeof(g_srv_caps), "MISSING", "curl,");
    CHECK(fake_srv_start(4445, 0) == 0, "T19e fake shell bound for missing dependency capability");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_NOT_EXECUTED,
          "T19e missing capability -> STOP/NOT_EXECUTED");
    CHECK(atomic_load(&g_srv_caps_replies) == 1 && atomic_load(&g_srv_extra_replies) == 2 &&
          atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_echo_lines) == 0,
          "T19e caps failure still collects later read-only probes; zero writes");
    fake_srv_stop();

    // (f) recovery condition conflict (guard unit) -> stop
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    t_kv_set(g_srv_extra2, sizeof(g_srv_extra2), "GUARDCONFLICT", "1");
    CHECK(fake_srv_start(4445, 0) == 0, "T19f fake shell bound for recovery-guard conflict");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_NOT_EXECUTED,
          "T19f guard conflict -> STOP/NOT_EXECUTED");
    CHECK(atomic_load(&g_srv_extra_replies) == 2 && atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_echo_lines) == 0,
          "T19f recovery probe ran and rejected; no write was sent");
    CHECK(log_contains("ER6_ENTRY_DECISION=STOP state=BLOCKED_CONFIG_MISMATCH"),
          "T19f gate failure is reported as BLOCKED_CONFIG_MISMATCH");
    fake_srv_stop();

    // (g) backup precondition: not enough /data space -> stop
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    t_kv_set(g_srv_state_pre, sizeof(g_srv_state_pre), "DATA_AVAIL_KB", "65535");
    CHECK(fake_srv_start(4445, 0) == 0, "T19g fake shell bound for insufficient backup space");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_NOT_EXECUTED,
          "T19g insufficient /data space for v7 snapshot -> STOP/NOT_EXECUTED");
    CHECK(atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_echo_lines) == 0,
          "T19g backup precondition failure sends zero writes");
    fake_srv_stop();

    // (h) v8 present but unhealthy -> blocked, not skipped, not reinstalled
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    make_good_state(g_srv_state_pre, sizeof(g_srv_state_pre), 8);
    make_good_entry(g_srv_entry, sizeof(g_srv_entry), 8);
    t_kv_set(g_srv_state_pre, sizeof(g_srv_state_pre), "HOLD", "1");
    CHECK(fake_srv_start(4445, 0) == 0, "T19h fake shell bound for unhealthy v8");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_NOT_EXECUTED && s_led_state == LED_ISOLATED,
          "T19h unhealthy v8 -> STOP/NOT_EXECUTED/RED_SOLID hold");
    CHECK(atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_echo_lines) == 0 && atomic_load(&g_srv_caps_replies) == 0,
          "T19h unhealthy v8 is neither skipped nor reinstalled: zero writes");
    CHECK(log_contains("ER6_ENTRY_STATE=BLOCKED_CONFIG_MISMATCH"), "T19h unhealthy v8 classified as BLOCKED_CONFIG_MISMATCH");
    fake_srv_stop();
}

static void test_20_v8_plus_healthy_skips(void) {
    printf("\n[T20] healthy v8/v9: skip installation, no upload/install/probes, no downgrade\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    make_good_state(g_srv_state_pre, sizeof(g_srv_state_pre), 8);
    make_good_entry(g_srv_entry, sizeof(g_srv_entry), 8);
    CHECK(fake_srv_start(4445, 0) == 0, "T20 fake shell bound for healthy v8");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0;
    int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_DONE && s_install_state == INSTALL_STATE_SUCCESS && s_led_state == LED_DONE,
          "T20 healthy v8 -> DONE/SUCCESS/GREEN_SOLID via skip");
    CHECK(atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_echo_lines) == 0,
          "T20 healthy v8 skip: install.sh/upload never sent");
    CHECK(atomic_load(&g_srv_caps_replies) == 0 && atomic_load(&g_srv_extra_replies) == 0,
          "T20 healthy v8 skip: v7-only compatibility probes never sent");
    CHECK(atomic_load(&f_finish_normal_calls) == 1, "T20 healthy v8 skip uses the unified success seal once");
    CHECK(log_contains("ER6_ENTRY_STATE=V8_PLUS_HEALTHY") && log_contains("ER6_ENTRY_DECISION=SKIP_HEALTHY"),
          "T20 healthy v8 logs V8_PLUS_HEALTHY/SKIP_HEALTHY");
    CHECK(strcmp(g_last_state_name, "SUCCESS") == 0, "T20 skip records unified SUCCESS state");
    fake_srv_stop();

    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    make_good_state(g_srv_state_pre, sizeof(g_srv_state_pre), 8);
    t_kv_set(g_srv_state_pre, sizeof(g_srv_state_pre), "AUTOVER", "9");
    t_kv_set(g_srv_state_pre, sizeof(g_srv_state_pre), "ABLINE", "A 9 B 8 9 5");
    make_good_entry(g_srv_entry, sizeof(g_srv_entry), 8);
    CHECK(fake_srv_start(4445, 0) == 0, "T20 fake shell bound for healthy v9");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_DONE && s_install_state == INSTALL_STATE_SUCCESS && s_led_state == LED_DONE,
          "T20 healthy v9 -> DONE/SUCCESS/GREEN_SOLID via skip");
    CHECK(atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_echo_lines) == 0,
          "T20 healthy v9: never overwritten or downgraded");
    CHECK(log_contains("ER6_ENTRY_STATE=V8_PLUS_HEALTHY version=9"),
          "T20 healthy v9 logged as V8_PLUS_HEALTHY version=9");
    fake_srv_stop();
}

static int t_kv_del(char *buf, const char *key) {
    size_t kl = strlen(key);
    char *p = buf;
    while (*p) {
        char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > kl && strncmp(p, key, kl) == 0 && p[kl] == '=') {
            if (e) memmove(p, e + 1, strlen(e + 1) + 1); else *p = 0;
            return 1;
        }
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

static void test_21_strict_acceptance_hardening(void) {
    printf("\n[T21] strict acceptance hardening: TX quiescence, BT health, exact timer, v8 artifact integrity\n");
    char s8[4096], bad[4096], e8[1024], ebad[1024], why[240];
    install_entry_verdict_t v;
    make_good_state(s8, sizeof(s8), 8);
    make_good_entry(e8, sizeof(e8), 8);
    CHECK(strict_verify_status(s8, why, sizeof(why)) == STRICT_PASS, "T21 baseline v8 strict evidence is PASS");

    snprintf(bad, sizeof(bad), "%s", s8); t_kv_set(bad, sizeof(bad), "TX_PENDING", "1");
    CHECK(!strict_verify_eval(bad, why, sizeof(why)) && strict_verify_status(bad, why, sizeof(why)) == STRICT_FAIL,
          "T21 TX_PENDING=1 is a definite strict acceptance failure (unfinished transaction)");
    snprintf(bad, sizeof(bad), "%s", s8); t_kv_set(bad, sizeof(bad), "TX_LOCK", "1");
    CHECK(!strict_verify_eval(bad, why, sizeof(why)), "T21 TX_LOCK=1 is rejected (unfinished transaction)");
    snprintf(bad, sizeof(bad), "%s", s8); t_kv_set(bad, sizeof(bad), "BT_ACTIVE", "inactive");
    CHECK(!strict_verify_eval(bad, why, sizeof(why)), "T21 BT_ACTIVE=inactive is rejected (health check)");
    snprintf(bad, sizeof(bad), "%s", s8); t_kv_set(bad, sizeof(bad), "TIMER_ENABLED", "active");
    CHECK(!strict_verify_eval(bad, why, sizeof(why)), "T21 timer must be exactly enabled, not merely active");
    snprintf(bad, sizeof(bad), "%s", s8);
    CHECK(t_kv_del(bad, "TX_PENDING") && strict_verify_status(bad, why, sizeof(why)) == STRICT_UNKNOWN,
          "T21 missing TX_PENDING is UNKNOWN, never PASS");
    snprintf(bad, sizeof(bad), "%s", s8);
    CHECK(t_kv_del(bad, "BT_ACTIVE") && strict_verify_status(bad, why, sizeof(why)) == STRICT_UNKNOWN,
          "T21 missing BT_ACTIVE is UNKNOWN, never PASS");

    snprintf(bad, sizeof(bad), "%s", s8); t_kv_set(bad, sizeof(bad), "TX_PENDING", "1");
    install_entry_classify(bad, e8, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_UPGRADING && strcmp(v.reason, "update_transaction_in_progress") == 0,
          "T21 v8 TX_PENDING=1 -> BLOCKED_UPGRADING (stop, never skip/reinstall)");
    snprintf(bad, sizeof(bad), "%s", s8); t_kv_set(bad, sizeof(bad), "TX_LOCK", "1");
    install_entry_classify(bad, e8, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_UPGRADING, "T21 v8 TX_LOCK=1 -> BLOCKED_UPGRADING");
    snprintf(ebad, sizeof(ebad), "%s", e8); t_kv_set(ebad, sizeof(ebad), "ARTIFACTS", "4");
    install_entry_classify(s8, ebad, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_INCOMPLETE && strcmp(v.reason, "v8_state_incomplete") == 0,
          "T21 v8 with only 4/5 updater artifacts -> BLOCKED_INCOMPLETE");
    snprintf(ebad, sizeof(ebad), "%s", e8); t_kv_set(ebad, sizeof(ebad), "RESCUEDIR", "0");
    install_entry_classify(s8, ebad, false, &v);
    CHECK(v.state == ENTRY_STATE_BLOCKED_INCOMPLETE, "T21 v8 without rescue-dir presence -> BLOCKED_INCOMPLETE");
    CHECK(strcmp(led_signal_name(LED_WORK), "GREEN_BLINK") == 0 && strcmp(led_signal_name(LED_DONE), "GREEN_SOLID") == 0 &&
          strcmp(led_signal_name(LED_FAULT), "RED_BLINK") == 0 && strcmp(led_signal_name(LED_ISOLATED), "RED_SOLID") == 0,
          "T21 LED state names match the unified semantics (green blink/solid, red blink/solid)");
}

static void test_22_unified_acceptance_presence_and_recovery(void) {
    printf("\n[T22] post-install and recovery both require the same unified STATE+presence acceptance\n");
    int fails = 0, r;

    // (a) post-install state is perfect but ENTRY presence says 4/5 artifacts -> no success.
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    t_kv_set(g_srv_entry_post, sizeof(g_srv_entry_post), "ARTIFACTS", "4");
    CHECK(fake_srv_start(4445, 0) == 0, "T22a fake shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_FAILED && s_led_state == LED_FAULT,
          "T22a post-install with 4/5 artifacts -> FAILED red blink (never success)");
    CHECK(atomic_load(&f_finish_normal_calls) == 0 && atomic_load(&g_srv_step3_count) == 1,
          "T22a artifact gap blocks success and does not retry install.sh");
    CHECK(log_contains("post-install unified acceptance failed") && log_contains("BLOCKED_INCOMPLETE"),
          "T22a post-install logs unified acceptance failure with BLOCKED_INCOMPLETE reason");
    CHECK(log_contains("ER6_SIGNAL state=FAILED led=RED_BLINK manual=required phase=post-verify"),
          "T22a FAILED signal records red blink + manual intervention");
    fake_srv_stop();

    // (b) post-install TX_PENDING=1 is an unfinished transaction: never success.
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    t_kv_set(g_srv_state_post, sizeof(g_srv_state_post), "TX_PENDING", "1");
    CHECK(fake_srv_start(4445, 0) == 0, "T22b fake shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_FAILED && s_led_state == LED_FAULT,
          "T22b post-install TX_PENDING=1 -> FAILED, not success");
    CHECK(atomic_load(&f_finish_normal_calls) == 0 && atomic_load(&g_srv_step3_count) == 1,
          "T22b unfinished transaction blocks success with no auto retry");
    CHECK(log_contains("BLOCKED_UPGRADING") && log_contains("update_transaction_in_progress"),
          "T22b post-install TX_PENDING=1 classified as BLOCKED_UPGRADING");
    fake_srv_stop();

    // (c) inconclusive post state -> UNKNOWN; recovery needs BOTH state and presence to clear it.
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    char saved_post[4096]; snprintf(saved_post, sizeof(saved_post), "%s", g_srv_state_post);
    char saved_entry[1024]; snprintf(saved_entry, sizeof(saved_entry), "%s", g_srv_entry_post);
    CHECK(t_kv_del(g_srv_state_post, "BT_ACTIVE"), "T22c remove BT_ACTIVE from post state evidence");
    CHECK(fake_srv_start(4445, 0) == 0, "T22c fake shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_UNKNOWN && s_install_state == INSTALL_STATE_UNKNOWN && s_led_state == LED_ISOLATED,
          "T22c missing post evidence -> UNKNOWN + RED_SOLID isolation");
    CHECK(atomic_load(&f_finish_normal_calls) == 0 && atomic_load(&g_srv_step3_count) == 1,
          "T22c incomplete evidence never reports success and never retries");
    s_unknown_hold = true;
    snprintf(g_srv_state_post, sizeof(g_srv_state_post), "%s", saved_post);
    t_kv_set(g_srv_entry_post, sizeof(g_srv_entry_post), "ARTIFACTS", "4");
    int ur = installer_recovery_attempt();
    CHECK(ur == INSTALL_STATE_UNKNOWN && s_install_state == INSTALL_STATE_UNKNOWN && s_led_state == LED_ISOLATED,
          "T22c recovery stays UNKNOWN while ENTRY presence evidence is incomplete");
    CHECK(atomic_load(&f_finish_normal_calls) == 0 && atomic_load(&g_srv_step3_count) == 1,
          "T22c incomplete presence blocks recovery success without writing");
    usleep(60000);
    ur = installer_recovery_attempt();
    CHECK(ur == INSTALL_STATE_UNKNOWN && s_install_state == INSTALL_STATE_UNKNOWN &&
          atomic_load(&g_srv_step3_count) == 1 && atomic_load(&g_srv_echo_lines) == 1,
          "T22c elapsed time does not clear UNKNOWN; no duplicate upload/install.sh");
    snprintf(g_srv_entry_post, sizeof(g_srv_entry_post), "%s", saved_entry);
    ur = installer_recovery_attempt();
    CHECK(ur == INSTALL_STATE_SUCCESS && s_install_state == INSTALL_STATE_SUCCESS && s_led_state == LED_DONE && !s_unknown_hold,
          "T22c recovery clears UNKNOWN only after the same unified acceptance passes");
    CHECK(atomic_load(&f_finish_normal_calls) == 1 && atomic_load(&g_srv_step3_count) == 1,
          "T22c recovery success seals once and never re-sends install.sh/upload");
    CHECK(g_last_led_r == 0 && g_last_led_g == 128 && g_last_led_b == 0,
          "T22c recovery success drives literal GREEN_SOLID (not off)");
    CHECK(log_contains("ER6_SIGNAL state=SUCCESS led=GREEN_SOLID manual=none phase=recovery-verify") &&
          log_count("ER6_SIGNAL state=SUCCESS led=GREEN_SOLID manual=none phase=recovery-verify") == 2,
          "T22c success state/led/manual recorded in BOTH UART and Flash");
    fake_srv_stop();
}

static void test_23_success_requires_working_solid_green_led(void) {
    printf("\n[T23] LED driver failure at acceptance time: no success report; recovery later may succeed\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    g_fail_led_stage = 4;  // led_strip_refresh fails at the GREEN_SOLID frame
    CHECK(fake_srv_start(4445, 0) == 0, "T23 fake shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0;
    int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_UNKNOWN && s_install_state == INSTALL_STATE_UNKNOWN && s_led_state == LED_ISOLATED,
          "T23 GREEN_SOLID frame failure -> UNKNOWN/RED_SOLID, never SUCCESS");
    CHECK(atomic_load(&f_finish_normal_calls) == 0 && atomic_load(&g_srv_step3_count) == 1,
          "T23 LED failure blocks SUCCESS and does not retry install.sh");
    CHECK(log_contains("ER6_SIGNAL state=UNKNOWN led=RED_SOLID manual=required phase=led-preflight"),
          "T23 LED preflight failure is recorded as led-preflight");
    CHECK(!log_contains("ER6_INSTALL_STATE=SUCCESS"), "T23 no SUCCESS marker was written when the LED frame failed");
    CHECK(log_contains("manual=required") && log_contains("led=RED_SOLID"),
          "T23 isolation signal records red solid and manual intervention");
    g_fail_led_stage = 0;
    int ur = installer_recovery_attempt();
    CHECK(ur == INSTALL_STATE_SUCCESS && s_install_state == INSTALL_STATE_SUCCESS && s_led_state == LED_DONE,
          "T23 read-only recovery succeeds once the LED driver works and unified acceptance passes");
    CHECK(g_last_led_r == 0 && g_last_led_g == 128 && g_last_led_b == 0,
          "T23 recovered success drives literal GREEN_SOLID green frame");
    fake_srv_stop();
}

static void test_27_success_publication_order_and_late_led_failure(void) {
    printf("\n[T27] success only after durable seal; late LED failure revokes; success-marker failure never reports success\n");
    int fails = 0, r;
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    g_fail_led_after_success_mark = 1;
    CHECK(fake_srv_start(4445, 0) == 0, "T27 fake shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_UNKNOWN && s_install_state == INSTALL_STATE_UNKNOWN && s_led_state == LED_ISOLATED,
          "T27 GREEN_SOLID failure after sealed success -> UNKNOWN/RED_SOLID, not success");
    CHECK(g_state_at_success_mark == LED_WORK && g_finish_at_success_mark == 0,
          "T27 success marker is written with LED_WORK (no success display) and before finish_normal");
    CHECK(atomic_load(&f_finish_normal_calls) == 1,
          "T27 sealed success record exists before the final GREEN_SOLID attempt (required ordering)");
    CHECK(strcmp(g_last_state_name, "UNKNOWN") == 0, "T27 late LED failure appends a new latest UNKNOWN state");
    CHECK(!log_contains("er6-installer: ER6_INSTALL_STATE=SUCCESS"), "T27 late LED failure emitted no UART SUCCESS line");
    CHECK(log_contains("ER6_SIGNAL state=UNKNOWN led=RED_SOLID manual=required phase=led-success") &&
          log_count("ER6_SIGNAL state=UNKNOWN led=RED_SOLID manual=required phase=led-success") == 2,
          "T27 revoked success is RED_SOLID/manual required in both UART and Flash");
    CHECK(log_contains("success revoked"), "T27 log explicitly records that the sealed success candidate was revoked");
    fake_srv_stop();
    g_fail_led_stage = 0; g_fail_led_after_success_mark = 0;

    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    g_fail_success_mark = 1;
    CHECK(fake_srv_start(4445, 0) == 0, "T27b fake shell bound");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_UNKNOWN && s_install_state == INSTALL_STATE_UNKNOWN && s_led_state == LED_ISOLATED,
          "T27b success-marker persistence failure -> UNKNOWN/RED_SOLID, never success");
    CHECK(atomic_load(&f_finish_normal_calls) == 0, "T27b failed success marker never reaches finish_normal");
    CHECK(!log_contains("er6-installer: ER6_INSTALL_STATE=SUCCESS"), "T27b no UART SUCCESS line without a durable marker");
    CHECK(log_contains("success-persist") && log_contains("not reporting SUCCESS"),
          "T27b persistence failure is logged as success-persist, not success");
    CHECK(atomic_load(&g_srv_step3_count) == 1, "T27b persistence failure does not retry install.sh");
    fake_srv_stop();
    g_fail_success_mark = 0;
}

static void test_28_readonly_diag_snapshot_and_status(void) {
    printf("\n[T28] read-only diagnostics: RAM snapshot of all raw probes, concise Flash verdicts, live status\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    diag_begin("unit");
    diag_add_raw("CAPS", "MISSING=src\nTIMEOUT_K=1\n");
    static char buf[ER6_DIAG_MAX + 1];
    size_t n = er6_diag_copy(buf, sizeof(buf));
    CHECK(n > 0 && strstr(buf, "ER6_DIAG read-only probe snapshot generation=1") && strstr(buf, "--- CAPS (raw) ---") && strstr(buf, "MISSING=src") && strstr(buf, "TIMEOUT_K=1"),
          "T28 diag buffer keeps raw probe text with NUL-terminated copy");
    char st[768];
    s_install_state = INSTALL_STATE_NOT_EXECUTED; s_led_state = LED_WORK; s_unknown_hold = false;
    er6_live_status_text(st, sizeof(st));
    CHECK(strstr(st, "install_state=NOT_EXECUTED") && strstr(st, "led=GREEN_BLINK") && strstr(st, "unknown_hold=0") && strstr(st, "diag_generation=1") && strstr(st, "diag_truncated=0") && strstr(st, "http_readonly=1"),
          "T28 live status text exposes state/led/diag generation/truncation without side effects");
    char stale[64] = "STALE-PREVIOUS-RESPONSE";
    int cw = cmd_wait(-1, stale, sizeof(stale), "echo x", "__ER6_UNIT__", 20);
    CHECK(cw == 0 && stale[0] == '\0', "T28 cmd_wait clears stale response when send fails before diagnostics snapshot");
    diag_begin("trunc");
    for (int i = 0; i < 300; i++) diag_add("0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789\n");
    er6_live_status_text(st, sizeof(st));
    CHECK(strstr(st, "diag_bytes=16384") && strstr(st, "diag_truncated=1"), "T28 diag reports truncation explicitly when capacity is reached");

    fake_env_reset(); reset_runtime_state(); installer_control_reset(); t_make_good_server();
    t_kv_set(g_srv_caps, sizeof(g_srv_caps), "MISSING", "curl,");
    CHECK(fake_srv_start(4445, 0) == 0, "T28 fake shell bound for full diagnostic gate attempt");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; g_fake_dhcp_zero = 0;
    int fails = 0; int r = installer_attempt(&fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_install_state == INSTALL_STATE_NOT_EXECUTED && s_led_state == LED_ISOLATED, "T28 failed gate still stops with red solid isolation");
    CHECK(atomic_load(&g_srv_caps_replies) == 1 && atomic_load(&g_srv_extra_replies) == 2 && atomic_load(&g_srv_step3_count) == 0 && atomic_load(&g_srv_echo_lines) == 0,
          "T28 all read-only probes ran once even after CAPS failure; zero writes");
    n = er6_diag_copy(buf, sizeof(buf));
    CHECK(n > 0 && strstr(buf, "--- STATE (raw) ---") && strstr(buf, "AUTOVER=7") && strstr(buf, "--- ENTRY (raw) ---") && strstr(buf, "--- CAPS (raw) ---") && strstr(buf, "MISSING=curl,") && strstr(buf, "--- EXTRA (raw) ---") && strstr(buf, "TRUSTC=0") && strstr(buf, "--- EXTRA2 (raw) ---") && strstr(buf, "SYSAVAIL=200000"),
          "T28 diag snapshot keeps raw STATE/ENTRY/CAPS/EXTRA/EXTRA2 responses");
    CHECK(strstr(buf, "EVAL caps io=OK verdict=FAIL detail=missing commands: curl,") && strstr(buf, "EVAL extra1 io=OK verdict=PASS") && strstr(buf, "EVAL extra2 io=OK verdict=PASS"),
          "T28 diag snapshot records PASS/FAIL verdict and reason per probe");
    CHECK(log_contains("ER6_DIAG state_compat=PASS") && log_contains("ER6_DIAG caps io=OK verdict=FAIL detail=missing commands: curl,") && log_contains("ER6_DIAG extra1 io=OK verdict=PASS") && log_contains("ER6_DIAG extra2 io=OK verdict=PASS"),
          "T28 concise diagnostic verdicts also appended to Flash/UART log");
    CHECK(log_contains("ER6_ENTRY_DECISION=STOP state=BLOCKED_CONFIG_MISMATCH"), "T28 final decision unchanged after collecting all probes");
    fake_srv_stop();
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IONBF, 0);
    g_installer_owns_gate_fn = test_installer_owns_gate;
    g_success_mark_hook = t_success_mark_hook;
    printf("== er6-installer trimmed pure-AP host regression (no voice/web) ==\n");
    test_01_gate_and_installer_deferral();
    test_02_pure_ap_app_main();
    test_03_compat_matrix();
    test_04_strict_verify_matrix();
    test_05_install_success_4445();
    test_06_led_ap_events_and_error_paths();
    test_07_boot_indicator_fail_closed();
    test_08_install_4444_oneshot();
    test_09_compat_fail_no_write();
    test_10_disconnect_unknown_readonly_recovery();
    test_11_timeout_task_still_running();
    test_12_reboot_keeps_unknown();
    test_13_postverify_failures_no_false_success();
    test_14_persist_failure_blocks_write();
    test_15_postverify_inconclusive_is_unknown();
    test_16_success_seal_failure_not_done();
    test_17_entry_state_classification();
    test_18_not_installed_refuses_fresh_install();
    test_19_blocked_states_stop_without_write();
    test_20_v8_plus_healthy_skips();
    test_21_strict_acceptance_hardening();
    test_22_unified_acceptance_presence_and_recovery();
    test_23_success_requires_working_solid_green_led();
    test_27_success_publication_order_and_late_led_failure();
    test_28_readonly_diag_snapshot_and_status();
    printf("\nCHECKS=%d FAILS=%d\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}

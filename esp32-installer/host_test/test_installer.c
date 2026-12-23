// Host regression tests for the trimmed pure-AP installer (no voice, no web server).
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

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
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
static int g_last_mode = -1;
static int g_last_cfg_iface = -1;
static int g_fake_ap_clients = 0;
static int g_fake_dhcp_zero = 0;
static int g_last_led_r = -1, g_last_led_g = -1, g_last_led_b = -1;
static esp_netif_t g_fake_netif = { 1 };
static int g_fake_led_obj = 1;
static int g_fake_led_val = 0;
static int g_fail_led_stage = 0; // 1=create, 2=clear, 3=set, 4=refresh
static int g_fail_task = 0;      // 1=LED, 2=installer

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
    g_last_mode = -1; g_last_cfg_iface = -1; g_fake_ap_clients = 0; g_fake_dhcp_zero = 0;
    g_last_led_r = g_last_led_g = g_last_led_b = -1; g_fail_led_stage = 0; g_fail_task = 0; log_clear();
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
esp_err_t led_strip_new_rmt_device(const led_strip_config_t *c, const led_strip_rmt_config_t *r, led_strip_handle_t *out) { (void)c; (void)r; atomic_fetch_add(&f_led_new_calls, 1); if (g_fail_led_stage == 1) { if (out) *out = NULL; return ESP_FAIL; } if (out) *out = &g_fake_led_obj; return ESP_OK; }
esp_err_t led_strip_clear(led_strip_handle_t h) { (void)h; atomic_fetch_add(&f_led_clear_calls, 1); return g_fail_led_stage == 2 ? ESP_FAIL : ESP_OK; }
esp_err_t led_strip_set_pixel(led_strip_handle_t h, uint32_t idx, uint32_t r, uint32_t g, uint32_t b) { (void)h; (void)idx; g_last_led_r = (int)r; g_last_led_g = (int)g; g_last_led_b = (int)b; atomic_fetch_add(&f_led_set_pixel_calls, 1); return g_fail_led_stage == 3 ? ESP_FAIL : ESP_OK; }
esp_err_t led_strip_refresh(led_strip_handle_t h) { (void)h; atomic_fetch_add(&f_led_refresh_calls, 1); return g_fail_led_stage == 4 ? ESP_FAIL : ESP_OK; }

void er6_log_esp_init(void) {}
void er6_log_esp_add_known_secret(const char *s) { (void)s; }
void er6_log_esp_start_run(void) {}
void er6_log_esp_start_console(void) { atomic_fetch_add(&f_console_start_calls, 1); }
bool er6_log_esp_ready(void) { return true; }
void er6_log_esp_finish_normal(void) { atomic_fetch_add(&f_finish_normal_calls, 1); }
void er6_log_esp_note(const char *fmt, ...) { va_list ap; va_start(ap, fmt); log_appendv("NOTE: ", fmt, ap); va_end(ap); }
void er6_log_esp_fail(const char *fmt, ...) { va_list ap; va_start(ap, fmt); log_appendv("FAIL: ", fmt, ap); va_end(ap); }

// Embedded asset symbols referenced by main.c.
const char _binary_autoupdate_b64_txt_start[] = "AAAA";
const char _binary_autoupdate_b64_txt_end[] = "";
const char _binary_autoupdate_md5_txt_start[] = "00000000000000000000000000000000\n";
extern const char _binary_autoupdate_md5_txt_end[] __attribute__((alias("_binary_autoupdate_md5_txt_start")));

// Real main.c under test (copied to isolated build dir without private headers)
#include "main_under_test.c"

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
    s_ap_netif = NULL; s_led = NULL; s_led_state = LED_WORK;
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

// Loopback fake car shell (support 4445 version probe and 4444 one-shot/step0 failure)
static int g_srv_fd = -1; static pthread_t g_srv_thread; static int g_srv_running = 0; static volatile int g_srv_stop = 0;
static atomic_int g_srv_version_replies = 0; static atomic_int g_srv_accepts = 0; static char g_srv_probe_response[2048];
static void *fake_srv_loop(void *arg) {
    (void)arg;
    while (!g_srv_stop) {
        struct pollfd pfd = { .fd = g_srv_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 50); if (pr <= 0) continue;
        int c = accept(g_srv_fd, NULL, NULL); if (c < 0) { if (!g_srv_stop) usleep(1000); continue; }
        atomic_fetch_add(&g_srv_accepts, 1);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 }; setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char buf[4096]; size_t used = 0; buf[0] = 0;
        while (!g_srv_stop && used < sizeof(buf) - 1) {
            int n = (int)recv(c, buf + used, sizeof(buf) - 1 - used, 0);
            if (n > 0) { used += (size_t)n; buf[used] = 0; if (memchr(buf, '\n', used)) break; continue; }
            if (n == 0) break; if (errno == EINTR) continue; if (errno == EAGAIN || errno == EWOULDBLOCK) break; break;
        }
        if (strstr(buf, "AUTOUPDATE_VERSION") && strstr(buf, "__ER6_END__")) {
            const char *resp = g_srv_probe_response[0] ? g_srv_probe_response : "0\n__ER6_END__\n";
            ssize_t _ign = send(c, resp, strlen(resp), 0); (void)_ign; atomic_fetch_add(&g_srv_version_replies, 1);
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
    g_srv_fd = fd; g_srv_stop = 0; atomic_store(&g_srv_version_replies, 0); atomic_store(&g_srv_accepts, 0); g_srv_probe_response[0] = 0;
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
    CHECK(atomic_load(&f_task_create_calls) == 2, "T02 exactly two app tasks created (led + installer)");
    CHECK(log_contains("wifi_init done: pure AP started (no STA/uplink)"), "T02 boot log records pure-AP init");
    CHECK(log_contains("installer task created"), "T02 boot log records installer task creation");
    CHECK(log_contains("boot metrics: free_heap=200000 tasks=3"), "T02 serial boot metrics log includes free heap and task count");
    CHECK(log_contains("NO HTTP") == 0, "T02 no unexpected log");
    CHECK(is_gate_free(), "T02 gate free after app_main stubs");
}

static void test_03_ap_4445_failure_led_and_gate(void) {
    printf("\n[T03] AP client 4445 path: upload failure -> LED_FAULT/no success, gate released\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    CHECK(fake_srv_start(4445, 1) == 0, "T03 fake car shell bound on 127.0.0.1:4445");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; s_car_ip[0] = 0;
    pthread_t ith;
    CHECK(pthread_create(&ith, NULL, installer_thread_main, NULL) == 0, "T03 start real installer_task over AP client path");
    CHECK(wait_for_log("AP client 4445 shell 127.0.0.1", 2000), "T03 discovered AP client via DHCP lease and probed 4445");
    int failed = wait_for_log("install attempt failed (fails=1)", 3000);
    CHECK(failed, "T03 installer recorded real upload failure fails=1");
    CHECK(wait_for_inst_delay(1, 1500), "T03 installer parked after releasing gate");
    CHECK(get_op_kind() == OP_NONE && is_gate_free(), "T03 gate free after failure (no permanent BUSY/deadlock)");
    CHECK(s_led_state == LED_FAULT, "T03 LED state set to LED_FAULT");
    CHECK(atomic_load(&f_finish_normal_calls) == 0, "T03 failed install did not seal normal success");
    CHECK(atomic_load(&g_srv_version_replies) >= 1, "T03 fake shell answered installer version probe");
    installer_request_exit(); pthread_join(ith, NULL); fake_srv_stop();
    CHECK(is_gate_free(), "T03 final gate free");
}

static void test_04_ap_4444_one_shot(void) {
    printf("\n[T04] AP client 4444 one-shot path: successful connect is used directly (no throwaway probe)\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    CHECK(fake_srv_start(4444, 1) == 0, "T04 fake car shell bound on 127.0.0.1:4444");
    s_ap_netif = &g_fake_netif; s_ap_started = true; g_fake_ap_clients = 1; s_car_ip[0] = 0;
    pthread_t ith;
    CHECK(pthread_create(&ith, NULL, installer_thread_main, NULL) == 0, "T04 start real installer_task with only 4444 listener");
    CHECK(wait_for_log("AP client 4444 one-shot shell 127.0.0.1", 2500), "T04 AP fallback connected directly to 4444");
    CHECK(wait_for_log("connected to 127.0.0.1:4444", 1500), "T04 install_on_socket used the same 4444 connection");
    CHECK(wait_for_log("install attempt failed (fails=1)", 2500), "T04 4444 path reached upload failure (fake peer close)");
    CHECK(wait_for_inst_delay(1, 1500), "T04 installer parked after 4444 failure");
    CHECK(s_led_state == LED_FAULT && atomic_load(&f_finish_normal_calls) == 0, "T04 4444 failure sets LED_FAULT and no success log");
    CHECK(atomic_load(&g_srv_version_replies) == 0, "T04 4444 path was never used as persistent version-query probe");
    CHECK(is_gate_free(), "T04 gate free after 4444 failure");
    installer_request_exit(); pthread_join(ith, NULL); fake_srv_stop();
}

static int run_probe_attempt(const char *response, int *fails_out) {
    snprintf(g_srv_probe_response, sizeof(g_srv_probe_response), "%s", response);
    int busy = OP_NONE; if (!op_try_begin(OP_INSTALL, &busy)) return -999;
    int fails = 0; int r = installer_attempt(&fails); op_end(); if (fails_out) *fails_out = fails; return r;
}
static void test_05_installed_state_verification(void) {
    printf("\n[T05] installed-state/step4 verification: timer enabled, no update-hold, version>=8 accepted\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    CHECK(fake_srv_start(4445, 1) == 0, "T05 fake shell on 127.0.0.1:4445");
    strcpy(s_car_ip, "127.0.0.1");
    CHECK(install_verify_ok("8\nenabled\nER6_NO_UPDATE_HOLD\n"), "T05 verify accepts v8/enabled/no-hold");
    CHECK(install_verify_ok("9\nenabled\nER6_NO_UPDATE_HOLD\n"), "T05 verify accepts v9 self-OTA race");
    CHECK(!install_verify_ok("8\nenabled\nER6_UPDATE_HOLD\n"), "T05 verify rejects .update-hold");
    CHECK(!install_verify_ok("8\ndisabled\nER6_NO_UPDATE_HOLD\n"), "T05 verify rejects timer disabled");
    CHECK(!install_verify_ok("7\nenabled\nER6_NO_UPDATE_HOLD\n"), "T05 verify rejects v7");
    CHECK(!install_verify_ok("8\nenabled\n"), "T05 verify rejects missing hold result");
    const char *good = "A=8 T=enabled\n8\nER6_NO_UPDATE_HOLD\n__ER6_END__\n";
    const char *timer_off = "A=8 T=disabled\n8\nER6_NO_UPDATE_HOLD\n__ER6_END__\n";
    const char *held = "A=8 T=enabled\n8\nER6_UPDATE_HOLD\n__ER6_END__\n";
    const char *ro = "A=8 T=enabled\n8\nER6_NO_UPDATE_HOLD\nRORESTORE_FAILED\n__ER6_END__\n";
    atomic_store(&f_finish_normal_calls, 0); s_led_state = LED_WORK; log_clear();
    int fails = 0; int r = run_probe_attempt(good, &fails);
    CHECK(r == INSTALL_ATTEMPT_DONE && fails == 0 && s_led_state == LED_DONE && atomic_load(&f_finish_normal_calls) == 1, "T05 clean installed state => DONE/LED_DONE/finish_normal");
    atomic_store(&f_finish_normal_calls, 0); s_led_state = LED_WORK; log_clear();
    r = run_probe_attempt(timer_off, &fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_led_state == LED_FAULT && atomic_load(&f_finish_normal_calls) == 0 && log_contains("timer_enabled=0"), "T05 A=8 timer disabled => STOP/LED_FAULT/no success");
    atomic_store(&f_finish_normal_calls, 0); s_led_state = LED_WORK; log_clear();
    r = run_probe_attempt(held, &fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_led_state == LED_FAULT && atomic_load(&f_finish_normal_calls) == 0 && log_contains("update_hold=1"), "T05 A=8 .update-hold => STOP/LED_FAULT/no success");
    atomic_store(&f_finish_normal_calls, 0); s_led_state = LED_WORK; log_clear();
    r = run_probe_attempt(ro, &fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && s_led_state == LED_FAULT && atomic_load(&f_finish_normal_calls) == 0 && log_contains("ro-restore-failed"), "T05 .ro-restore-failed => STOP/LED_FAULT/no success");
    fake_srv_stop(); CHECK(is_gate_free(), "T05 gate free after probe cases");
}

static void test_06_led_ap_events_and_error_paths(void) {
    printf("\n[T06] LED I/O, AP event state, DHCP lease error path\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    led_init();
    CHECK(s_led != NULL && atomic_load(&f_led_new_calls) == 1, "T06 led_init creates LED strip once");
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
        CHECK(s_led_state == LED_FAULT, "T07 LED startup failure marks fault");
        CHECK(atomic_load(&f_task_create_calls) == 0 && atomic_load(&f_wifi_start_calls) == 0,
              "T07 LED startup failure prevents installer and AP startup");
        CHECK(log_contains("BOOT FAULT: LED initialization/output failed") && log_contains("FAIL:"),
              "T07 startup failure reported to UART and persistent log");
        CHECK(atomic_load(&f_finish_normal_calls) == 0, "T07 no NORMAL/success on LED failure");
    }
    fake_env_reset(); reset_runtime_state(); g_fail_task = 1;
    app_main();
    CHECK(s_led_state == LED_FAULT && atomic_load(&f_task_create_calls) == 1,
          "T07 LED task failure prevents installer task creation");
    CHECK(atomic_load(&f_wifi_start_calls) == 0 && g_last_led_r == 128 && g_last_led_g == 0,
          "T07 LED task failure preserves red fault if driver is working");
    CHECK(log_contains("BOOT FAULT: LED task creation failed") && log_contains("FAIL:") && atomic_load(&f_finish_normal_calls) == 0,
          "T07 LED task failure reported, not success");
    fake_env_reset(); reset_runtime_state(); g_fail_task = 2;
    app_main();
    CHECK(s_led_state == LED_FAULT && atomic_load(&f_task_create_calls) == 2,
          "T07 installer task creation failure sets LED fault");
    CHECK(log_contains("BOOT FAULT: installer task creation failed") && log_contains("FAIL:") && atomic_load(&f_finish_normal_calls) == 0,
          "T07 installer startup failure reported, not success");
    fake_env_reset(); reset_runtime_state();
    app_main();
    wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_AP_START, NULL);
    CHECK(log_contains("no web service") && !log_contains("open http://") && !log_contains("http://192.168.4.1/"),
          "T07 AP log lists its address without advertising deleted web service");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    g_installer_owns_gate_fn = test_installer_owns_gate;
    printf("== er6-installer trimmed pure-AP host regression (no voice/web) ==\n");
    test_01_gate_and_installer_deferral();
    test_02_pure_ap_app_main();
    test_03_ap_4445_failure_led_and_gate();
    test_04_ap_4444_one_shot();
    test_05_installed_state_verification();
    test_06_led_ap_events_and_error_paths();
    test_07_boot_indicator_fail_closed();
    printf("\nCHECKS=%d FAILS=%d\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}

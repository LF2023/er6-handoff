// Host-side concurrency regression tests for er6-installer's unified operation gate.
// Compiles the REAL main_under_test.c (copied without wifi_secret.local.h) against
// minimal ESP-IDF stubs, then drives real handlers + installer_task from pthreads.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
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
#include "freertos/semphr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_cdc_acm.h"
#include "led_strip.h"
#include "driver/i2s_std.h"
#include "er6_log_esp.h"

// Embedded asset symbols referenced by main.c (not needed for lock tests, but the linker
// wants definitions because all of main.c is compiled in one translation unit).
const char _binary_autoupdate_b64_txt_start[] = "AAAA";
const char _binary_autoupdate_b64_txt_end[] = "";
const char _binary_autoupdate_md5_txt_start[] = "00000000000000000000000000000000\n";
extern const char _binary_autoupdate_md5_txt_end[] __attribute__((alias("_binary_autoupdate_md5_txt_start")));
const char _binary_index_html_start[] = "<html></html>";
const char _binary_index_html_end[] = "";
const uint8_t _binary_snd_boot_pcm_start[] = {0};
const uint8_t _binary_snd_boot_pcm_end[] = {0};
const uint8_t _binary_snd_installing_pcm_start[] = {0};
const uint8_t _binary_snd_installing_pcm_end[] = {0};
const uint8_t _binary_snd_done_pcm_start[] = {0};
const uint8_t _binary_snd_done_pcm_end[] = {0};
const uint8_t _binary_snd_already_pcm_start[] = {0};
const uint8_t _binary_snd_already_pcm_end[] = {0};

// ---------------------------------------------------------------------------
// Fake environment and counters
// ---------------------------------------------------------------------------
typedef void (*fake_hook_t)(void);
static fake_hook_t g_hook_wifi_set_mode = NULL;
static fake_hook_t g_hook_wifi_set_config = NULL;
static fake_hook_t g_hook_wifi_disconnect = NULL;
static fake_hook_t g_hook_wifi_connect = NULL;
static fake_hook_t g_hook_netif_get_ip_info = NULL;

static atomic_int f_wifi_set_mode_calls;
static atomic_int f_wifi_set_config_calls;
static atomic_int f_wifi_disconnect_calls;
static atomic_int f_wifi_connect_calls;
static atomic_int f_wifi_set_ps_calls;
static atomic_int f_nvs_set_str_calls;
static atomic_int f_nvs_commit_calls;
static atomic_int f_netif_get_ip_info_calls;
static atomic_int f_retry_timer_schedules;
static atomic_int f_finish_normal_calls;
static atomic_int f_time_scale = 1;

static int g_wifi_set_mode_ret = ESP_OK;
static int g_wifi_set_config_ret = ESP_OK;
static int g_wifi_connect_ret = ESP_OK;
static int g_fail_nvs_set = 0;
static int g_fake_sta_ip_valid = 0;
static char g_fake_sta_ip[32] = "127.0.0.2";
static char g_fake_sta_mask[32] = "255.255.255.0";
static int g_fake_ap_clients = 0;
static wifi_config_t g_last_sta_cfg;

static esp_netif_t g_fake_netif = { 1 };
static struct { pthread_mutex_t m; } g_fake_sem;

static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_log_buf[262144];
static size_t g_log_len = 0;

static void log_clear(void) {
    pthread_mutex_lock(&g_log_mu);
    g_log_len = 0;
    g_log_buf[0] = 0;
    pthread_mutex_unlock(&g_log_mu);
}
static void log_appendv(const char *prefix, const char *fmt, va_list ap) {
    char tmp[2048];
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    pthread_mutex_lock(&g_log_mu);
    if (g_log_len < sizeof(g_log_buf) - 1) {
        int n = snprintf(g_log_buf + g_log_len, sizeof(g_log_buf) - g_log_len, "%s%s\n", prefix, tmp);
        if (n > 0) {
            size_t add = (size_t)n;
            if (g_log_len + add >= sizeof(g_log_buf)) add = sizeof(g_log_buf) - 1 - g_log_len;
            g_log_len += add;
        }
    }
    pthread_mutex_unlock(&g_log_mu);
}
static int log_contains(const char *needle) {
    pthread_mutex_lock(&g_log_mu);
    int found = strstr(g_log_buf, needle) != NULL;
    pthread_mutex_unlock(&g_log_mu);
    return found;
}
static int log_count(const char *needle) {
    int count = 0;
    pthread_mutex_lock(&g_log_mu);
    const char *p = g_log_buf;
    size_t nl = strlen(needle);
    while ((p = strstr(p, needle)) != NULL) { count++; p += nl; }
    pthread_mutex_unlock(&g_log_mu);
    return count;
}

void er6_test_esp_log(char level, const char *tag, const char *fmt, ...) {
    char fmt2[2304];
    snprintf(fmt2, sizeof(fmt2), "%c %s: %s", level, tag ? tag : "?", fmt ? fmt : "");
    va_list ap;
    va_start(ap, fmt);
    log_appendv("", fmt2, ap);
    va_end(ap);
}
void esp_log_set_vprintf(vprintf_like_t f) { (void)f; }

static void fake_env_reset(void) {
    atomic_store(&f_wifi_set_mode_calls, 0);
    atomic_store(&f_wifi_set_config_calls, 0);
    atomic_store(&f_wifi_disconnect_calls, 0);
    atomic_store(&f_wifi_connect_calls, 0);
    atomic_store(&f_wifi_set_ps_calls, 0);
    atomic_store(&f_nvs_set_str_calls, 0);
    atomic_store(&f_nvs_commit_calls, 0);
    atomic_store(&f_netif_get_ip_info_calls, 0);
    atomic_store(&f_retry_timer_schedules, 0);
    atomic_store(&f_finish_normal_calls, 0);
    atomic_store(&f_time_scale, 1);
    g_hook_wifi_set_mode = NULL;
    g_hook_wifi_set_config = NULL;
    g_hook_wifi_disconnect = NULL;
    g_hook_wifi_connect = NULL;
    g_hook_netif_get_ip_info = NULL;
    g_wifi_set_mode_ret = ESP_OK;
    g_wifi_set_config_ret = ESP_OK;
    g_wifi_connect_ret = ESP_OK;
    g_fail_nvs_set = 0;
    g_fake_sta_ip_valid = 0;
    strcpy(g_fake_sta_ip, "127.0.0.2");
    strcpy(g_fake_sta_mask, "255.255.255.0");
    g_fake_ap_clients = 0;
    memset(&g_last_sta_cfg, 0, sizeof(g_last_sta_cfg));
    log_clear();
}

// ---------------------------------------------------------------------------
// Stub implementations: FreeRTOS-ish, Wi-Fi, NVS, timers, HTTP
// ---------------------------------------------------------------------------
const char * const ER6_TEST_WIFI_EVENT = "WIFI_EVENT";
const char * const ER6_TEST_IP_EVENT = "IP_EVENT";

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out) {
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)out;
    return pdPASS;
}
void vTaskDelete(TaskHandle_t task) { (void)task; }
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    size_t item_size;
    int cap, count, head, tail;
    unsigned char data[8][64];
} fake_queue_t;
QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t size) {
    if (len == 0 || len > 8 || size == 0 || size > 64) return NULL;
    fake_queue_t *q = calloc(1, sizeof(*q));
    if (!q) return NULL;
    pthread_mutex_init(&q->mu, NULL);
    pthread_cond_init(&q->cv, NULL);
    q->item_size = size;
    q->cap = (int)len;
    return q;
}
BaseType_t xQueueSend(QueueHandle_t qh, const void *item, TickType_t wait) {
    fake_queue_t *q = (fake_queue_t *)qh;
    if (!q || !item) return pdFALSE;
    (void)wait;
    pthread_mutex_lock(&q->mu);
    if (q->count >= q->cap) { pthread_mutex_unlock(&q->mu); return pdFALSE; }
    memcpy(q->data[q->tail], item, q->item_size);
    q->tail = (q->tail + 1) % q->cap;
    q->count++;
    pthread_cond_signal(&q->cv);
    pthread_mutex_unlock(&q->mu);
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t qh, void *item, TickType_t wait) {
    fake_queue_t *q = (fake_queue_t *)qh;
    if (!q || !item) return pdFALSE;
    pthread_mutex_lock(&q->mu);
    while (q->count == 0 && wait == portMAX_DELAY) pthread_cond_wait(&q->cv, &q->mu);
    if (q->count == 0) { pthread_mutex_unlock(&q->mu); return pdFALSE; }
    memcpy(item, q->data[q->head], q->item_size);
    q->head = (q->head + 1) % q->cap;
    q->count--;
    pthread_mutex_unlock(&q->mu);
    return pdTRUE;
}

// Deterministic installer delays: when installer_task calls vTaskDelay, it parks there
// until the test says continue (one loop) or exit (pthread_exit, with gate already released).
static pthread_mutex_t g_inst_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_inst_cv = PTHREAD_COND_INITIALIZER;
static int g_inst_in_delay = 0;
static int g_inst_delay_epoch = 0;
static int g_inst_continue = 0;
static int g_inst_exit = 0;
static __thread int tls_is_installer = 0;
static int (*g_installer_owns_gate_fn)(void) = NULL;

static void installer_control_reset(void) {
    pthread_mutex_lock(&g_inst_mu);
    g_inst_in_delay = 0;
    g_inst_delay_epoch = 0;
    g_inst_continue = 0;
    g_inst_exit = 0;
    pthread_mutex_unlock(&g_inst_mu);
}
void vTaskDelay(TickType_t ticks) {
    if (tls_is_installer) {
        // Warmup sleeps inside exec_on_socket/install_on_socket happen only while this
        // installer thread owns OP_INSTALL; the top-level retry delay happens after op_end
        // (or after a deferred try-acquire), so it is the deterministic parking point.
        if (g_installer_owns_gate_fn && g_installer_owns_gate_fn()) {
            if (ticks > 0) usleep(1000);
            return;
        }
        pthread_mutex_lock(&g_inst_mu);
        g_inst_in_delay = 1;
        g_inst_delay_epoch++;
        pthread_cond_broadcast(&g_inst_cv);
        while (!g_inst_continue && !g_inst_exit) pthread_cond_wait(&g_inst_cv, &g_inst_mu);
        int ex = g_inst_exit;
        if (!ex) g_inst_continue = 0;
        g_inst_in_delay = 0;
        pthread_mutex_unlock(&g_inst_mu);
        if (ex) pthread_exit(NULL);
        return;
    }
    // Speed up non-installer protocol sleeps (warmups 2000/3000 ms, loop 2000 ms).
    if (ticks > 0) usleep(2000);
}

SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    pthread_mutex_init(&g_fake_sem.m, NULL);
    return &g_fake_sem;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks) {
    (void)s;
    if (ticks == 0) return pthread_mutex_trylock(&g_fake_sem.m) == 0 ? pdTRUE : pdFALSE;
    return pthread_mutex_lock(&g_fake_sem.m) == 0 ? pdTRUE : pdFALSE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) {
    (void)s;
    return pthread_mutex_unlock(&g_fake_sem.m) == 0 ? pdTRUE : pdFALSE;
}

const char *esp_err_to_name(esp_err_t e) {
    switch (e) {
        case ESP_OK: return "ESP_OK";
        case ESP_FAIL: return "ESP_FAIL";
        case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
        case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
        case ESP_ERR_WIFI_STATE: return "ESP_ERR_WIFI_STATE";
        default: return "ESP_ERR_OTHER";
    }
}

int64_t esp_timer_get_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t us = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
    int scale = atomic_load(&f_time_scale);
    if (scale < 1) scale = 1;
    return us * scale;
}
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out) {
    (void)args;
    if (out) *out = &g_fake_netif;
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t h, uint64_t timeout_us) {
    (void)h; (void)timeout_us;
    atomic_fetch_add(&f_retry_timer_schedules, 1);
    return ESP_OK;
}

esp_err_t esp_netif_init(void) { return ESP_OK; }
esp_netif_t *esp_netif_create_default_wifi_sta(void) { return &g_fake_netif; }
esp_netif_t *esp_netif_create_default_wifi_ap(void) { return &g_fake_netif; }
esp_err_t esp_netif_set_hostname(esp_netif_t *n, const char *h) { (void)n; (void)h; return ESP_OK; }
esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *info) {
    (void)n;
    atomic_fetch_add(&f_netif_get_ip_info_calls, 1);
    fake_hook_t h = g_hook_netif_get_ip_info;
    if (h) h();
    if (!g_fake_sta_ip_valid || !info) return ESP_FAIL;
    memset(info, 0, sizeof(*info));
    info->ip.addr = (uint32_t)inet_addr(g_fake_sta_ip);
    info->netmask.addr = (uint32_t)inet_addr(g_fake_sta_mask);
    return ESP_OK;
}
esp_err_t esp_netif_dhcps_get_clients_by_mac(esp_netif_t *n, int num, esp_netif_pair_mac_ip_t *pairs) {
    (void)n;
    if (num != g_fake_ap_clients || !pairs) return ESP_FAIL;
    for (int i = 0; i < num; i++) {
        memset(&pairs[i], 0, sizeof(pairs[i]));
        pairs[i].mac[0] = (uint8_t)(0x10 + i);
        pairs[i].ip.addr = (uint32_t)inet_addr("127.0.0.1");
    }
    return ESP_OK;
}

esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id, esp_event_handler_t handler, void *arg, void **instance) {
    (void)base; (void)id; (void)handler; (void)arg; (void)instance;
    return ESP_OK;
}

esp_err_t esp_wifi_init(const wifi_init_config_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t esp_wifi_set_mode(wifi_mode_t mode) {
    (void)mode;
    atomic_fetch_add(&f_wifi_set_mode_calls, 1);
    fake_hook_t h = g_hook_wifi_set_mode;
    if (h) h();
    return g_wifi_set_mode_ret;
}
esp_err_t esp_wifi_set_config(wifi_interface_t iface, wifi_config_t *cfg) {
    atomic_fetch_add(&f_wifi_set_config_calls, 1);
    if (iface == WIFI_IF_STA && cfg) g_last_sta_cfg = *cfg;
    fake_hook_t h = g_hook_wifi_set_config;
    if (h) h();
    return g_wifi_set_config_ret;
}
esp_err_t esp_wifi_start(void) { return ESP_OK; }
esp_err_t esp_wifi_set_ps(wifi_ps_type_t ps) { (void)ps; atomic_fetch_add(&f_wifi_set_ps_calls, 1); return ESP_OK; }
esp_err_t esp_wifi_connect(void) {
    atomic_fetch_add(&f_wifi_connect_calls, 1);
    fake_hook_t h = g_hook_wifi_connect;
    if (h) h();
    return g_wifi_connect_ret;
}
esp_err_t esp_wifi_disconnect(void) {
    atomic_fetch_add(&f_wifi_disconnect_calls, 1);
    fake_hook_t h = g_hook_wifi_disconnect;
    if (h) h();
    return ESP_OK;
}
esp_err_t esp_wifi_ap_get_sta_list(wifi_sta_list_t *list) {
    if (!list) return ESP_FAIL;
    memset(list, 0, sizeof(*list));
    int n = g_fake_ap_clients;
    if (n > 16) n = 16;
    list->num = n;
    for (int i = 0; i < n; i++) list->sta[i].mac[0] = (uint8_t)(0x20 + i);
    return ESP_OK;
}

esp_err_t nvs_flash_init(void) { return ESP_OK; }
esp_err_t nvs_flash_erase(void) { return ESP_OK; }
esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *out) { (void)ns; (void)mode; if (out) *out = 1; return ESP_OK; }
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len) { (void)h; (void)key; (void)out; (void)len; return ESP_ERR_NOT_FOUND; }
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *val) {
    (void)h; (void)key; (void)val;
    atomic_fetch_add(&f_nvs_set_str_calls, 1);
    return g_fail_nvs_set ? ESP_FAIL : ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; atomic_fetch_add(&f_nvs_commit_calls, 1); return ESP_OK; }
void nvs_close(nvs_handle_t h) { (void)h; }

esp_err_t httpd_start(httpd_handle_t *srv, const httpd_config_t *cfg) { (void)cfg; if (srv) *srv = &g_fake_netif; return ESP_OK; }
esp_err_t httpd_register_uri_handler(httpd_handle_t srv, const httpd_uri_t *uri) { (void)srv; (void)uri; return ESP_OK; }
esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *type) { if (req && type) snprintf(req->test_req_type, sizeof(req->test_req_type), "%s", type); return ESP_OK; }
esp_err_t httpd_resp_set_status(httpd_req_t *req, const char *status) { if (req && status) snprintf(req->test_status, sizeof(req->test_status), "%s", status); return ESP_OK; }
esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *field, const char *value) { (void)req; (void)field; (void)value; return ESP_OK; }
esp_err_t httpd_resp_send(httpd_req_t *req, const char *buf, size_t buf_len) {
    if (!req) return ESP_FAIL;
    size_t n = buf_len;
    if (n > sizeof(req->test_resp) - 1) n = sizeof(req->test_resp) - 1;
    if (buf && n) memcpy(req->test_resp, buf, n);
    req->test_resp[n] = 0;
    req->test_resp_len = n;
    return ESP_OK;
}
esp_err_t httpd_resp_sendstr(httpd_req_t *req, const char *str) { return httpd_resp_send(req, str ? str : "", str ? strlen(str) : 0); }
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *req, const char *field, char *val, size_t val_size) {
    if (!req || !field || !val || val_size == 0) return ESP_ERR_INVALID_ARG;
    if (strcmp(field, "X-ER6-Request") == 0 && req->test_has_auth) {
        snprintf(val, val_size, "1");
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}
int httpd_req_recv(httpd_req_t *req, char *buf, size_t buf_len) {
    if (!req || !buf) return -1;
    size_t left = req->test_body_len - req->test_body_pos;
    if (left == 0) return 0;
    size_t n = left < buf_len ? left : buf_len;
    memcpy(buf, req->test_body + req->test_body_pos, n);
    req->test_body_pos += n;
    return (int)n;
}
esp_err_t httpd_query_key_value(const char *qry, const char *key, char *val, size_t val_size) {
    if (!qry || !key || !val || val_size == 0) return ESP_ERR_INVALID_ARG;
    size_t kl = strlen(key);
    const char *p = qry;
    while (*p) {
        const char *amp = strchr(p, '&');
        const char *eq = strchr(p, '=');
        if (eq && eq < (amp ? amp : p + strlen(p))) {
            size_t klen = (size_t)(eq - p);
            const char *vend = amp ? amp : p + strlen(p);
            if (klen == kl && strncmp(p, key, kl) == 0) {
                size_t vlen = (size_t)(vend - (eq + 1));
                if (vlen >= val_size) return ESP_ERR_INVALID_ARG;
                memcpy(val, eq + 1, vlen);
                val[vlen] = 0;
                return ESP_OK;
            }
        }
        if (!amp) break;
        p = amp + 1;
    }
    return ESP_ERR_NOT_FOUND;
}

// Minimal model of ESP-IDF async HTTP handler ownership: begin allocates a copy, complete
// copies the response back to the original request object and frees the copy.
esp_err_t httpd_req_async_handler_begin(httpd_req_t *r, httpd_req_t **out) {
    if (!r || !out) return ESP_ERR_INVALID_ARG;
    httpd_req_t *copy = calloc(1, sizeof(*copy));
    if (!copy) return ESP_FAIL;
    *copy = *r;
    copy->test_orig = r;
    *out = copy;
    return ESP_OK;
}
esp_err_t httpd_req_async_handler_complete(httpd_req_t *r) {
    if (!r) return ESP_ERR_INVALID_ARG;
    httpd_req_t *orig = r->test_orig;
    if (orig) {
        snprintf(orig->test_status, sizeof(orig->test_status), "%s", r->test_status);
        snprintf(orig->test_req_type, sizeof(orig->test_req_type), "%s", r->test_req_type);
        memcpy(orig->test_resp, r->test_resp, r->test_resp_len < sizeof(orig->test_resp) ? r->test_resp_len + 1 : sizeof(orig->test_resp));
        orig->test_resp_len = r->test_resp_len;
    }
    free(r);
    return ESP_OK;
}

// TinyUSB / LED / I2S / audio stubs (none of these init paths are called by the tests).
esp_err_t tinyusb_driver_install(const tinyusb_config_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t tinyusb_cdcacm_init(const tinyusb_config_cdcacm_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t led_strip_new_rmt_device(const led_strip_config_t *c, const led_strip_rmt_config_t *r, led_strip_handle_t *out) { (void)c; (void)r; if (out) *out = NULL; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t led_strip_clear(led_strip_handle_t h) { (void)h; return ESP_OK; }
esp_err_t led_strip_set_pixel(led_strip_handle_t h, uint32_t idx, uint32_t r, uint32_t g, uint32_t b) { (void)h; (void)idx; (void)r; (void)g; (void)b; return ESP_OK; }
esp_err_t led_strip_refresh(led_strip_handle_t h) { (void)h; return ESP_OK; }
esp_err_t i2s_new_channel(const i2s_chan_config_t *cfg, i2s_chan_handle_t *tx, i2s_chan_handle_t *rx) { (void)cfg; if (tx) *tx = NULL; if (rx) *rx = NULL; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t h, const i2s_std_config_t *cfg) { (void)h; (void)cfg; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t i2s_channel_enable(i2s_chan_handle_t h) { (void)h; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t i2s_del_channel(i2s_chan_handle_t h) { (void)h; return ESP_OK; }
esp_err_t i2s_channel_write(i2s_chan_handle_t h, const void *buf, size_t len, size_t *written, uint32_t timeout) { (void)h; (void)buf; (void)len; (void)written; (void)timeout; return ESP_FAIL; }

// Flash-log glue stubs with call recording.
void er6_log_esp_init(void) {}
void er6_log_esp_add_known_secret(const char *secret) { (void)secret; }
void er6_log_esp_start_run(void) {}
void er6_log_esp_start_console(void) {}
bool er6_log_esp_ready(void) { return false; }
void er6_log_esp_finish_normal(void) { atomic_fetch_add(&f_finish_normal_calls, 1); }
void er6_log_esp_note(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); log_appendv("NOTE: ", fmt, ap); va_end(ap);
}
void er6_log_esp_fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); log_appendv("FAIL: ", fmt, ap); va_end(ap);
}

// ---------------------------------------------------------------------------
// REAL main.c under test (copy in build dir; never the version with wifi_secret)
// ---------------------------------------------------------------------------
#include "main_under_test.c"

// ---------------------------------------------------------------------------
// Test infrastructure after including real code
// ---------------------------------------------------------------------------
static int g_checks = 0, g_fails = 0;
#define CHECK(cond, label) do { \
    g_checks++; \
    if (cond) { printf("ok   %s\n", label); } \
    else { g_fails++; printf("FAIL %s  (%s:%d)\n", label, __FILE__, __LINE__); } \
} while (0)

static int64_t real_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static int get_op_kind(void) {
    pthread_mutex_lock(&s_state_mux);
    int k = s_op_kind;
    pthread_mutex_unlock(&s_state_mux);
    return k;
}
static int test_installer_owns_gate(void) {
    pthread_mutex_lock(&s_state_mux);
    int held = (s_op_kind == OP_INSTALL);
    pthread_mutex_unlock(&s_state_mux);
    return held;
}
static int is_gate_free(void) {
    int busy = OP_NONE;
    if (!op_try_begin(OP_SHELL_QUERY, &busy)) return 0;
    op_end();
    return 1;
}
static int remote_unknown_is_set(void) {
    pthread_mutex_lock(&s_state_mux);
    int v = s_remote_task_unknown ? 1 : 0;
    pthread_mutex_unlock(&s_state_mux);
    return v;
}
static int wait_remote_unknown_cleared(int timeout_ms) {
    int64_t deadline = real_ms() + timeout_ms;
    while (real_ms() < deadline) {
        if (!remote_unknown_is_set()) return 1;
        usleep(1000);
    }
    return !remote_unknown_is_set();
}
static void reset_runtime_state(void) {
    pthread_mutex_lock(&s_state_mux);
    s_op_kind = OP_NONE;
    s_sta_reconnect_pending = false;
    s_remote_task_unknown = false;
    s_remote_unknown_since_ms = 0;
    s_installer_running = true;
    s_cache_rc = CAR_EXEC_UNREACHABLE;
    s_cache_v[0] = 0; s_cache_a[0] = 0; s_cache_t[0] = 0; s_cache_l4[0] = 0; s_cache_l5[0] = 0;
    s_sta_ssid[0] = 0;
    s_sta_pass[0] = 0;
    s_sta_connected = false;
    s_sta_ip[0] = 0;
    s_car_ip[0] = 0;
    s_probe_ip[0] = 0;
    s_probe_ms = 0;
    strncpy(s_car_ip_hint, CAR_IP_HINT_DEFAULT, sizeof(s_car_ip_hint) - 1);
    s_car_ip_hint[sizeof(s_car_ip_hint) - 1] = 0;
    s_last_shell_port = 0;
    s_announced_installing = false;
    pthread_mutex_unlock(&s_state_mux);
    s_sta_netif = NULL;
    s_ap_netif = NULL;
    s_sta_retry_timer = NULL;
    s_ap_started = false;
    s_led_state = LED_WORK;
}

static void req_reset(httpd_req_t *r, const char *uri, const char *body, int auth) {
    memset(r, 0, sizeof(*r));
    r->uri = uri;
    r->test_has_auth = auth;
    r->test_body = body;
    r->test_body_len = body ? strlen(body) : 0;
    r->content_len = r->test_body_len;
    snprintf(r->test_status, sizeof(r->test_status), "200 OK");
}

typedef void *(*thread_fn_t)(void *);

typedef struct {
    int in_use;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int entered;
    int release;
} block_hook_t;
static block_hook_t g_block = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static void block_hook_reset(void) {
    pthread_mutex_lock(&g_block.mu);
    g_block.entered = 0;
    g_block.release = 0;
    pthread_mutex_unlock(&g_block.mu);
}
static void block_hook_enter(void) {
    pthread_mutex_lock(&g_block.mu);
    g_block.entered = 1;
    pthread_cond_broadcast(&g_block.cv);
    while (!g_block.release) pthread_cond_wait(&g_block.cv, &g_block.mu);
    pthread_mutex_unlock(&g_block.mu);
}
static int block_hook_wait_entered(int timeout_ms) {
    int64_t deadline = real_ms() + timeout_ms;
    int ok = 0;
    pthread_mutex_lock(&g_block.mu);
    while (!g_block.entered) {
        int64_t left = deadline - real_ms();
        if (left <= 0) break;
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += left / 1000; ts.tv_nsec += (left % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_block.cv, &g_block.mu, &ts);
    }
    ok = g_block.entered;
    pthread_mutex_unlock(&g_block.mu);
    return ok;
}
static void block_hook_release(void) {
    pthread_mutex_lock(&g_block.mu);
    g_block.release = 1;
    pthread_cond_broadcast(&g_block.cv);
    pthread_mutex_unlock(&g_block.mu);
}

static int wait_for_log(const char *needle, int timeout_ms) {
    int64_t deadline = real_ms() + timeout_ms;
    while (real_ms() < deadline) {
        if (log_contains(needle)) return 1;
        usleep(1000);
    }
    return log_contains(needle);
}
static int wait_for_req_response(httpd_req_t *req, int timeout_ms) {
    int64_t deadline = real_ms() + timeout_ms;
    while (real_ms() < deadline) {
        if (req->test_resp_len > 0) return 1;
        usleep(1000);
    }
    return req->test_resp_len > 0;
}
static int wait_for_inst_delay(int min_epoch, int timeout_ms) {
    int64_t deadline = real_ms() + timeout_ms;
    int ok = 0;
    pthread_mutex_lock(&g_inst_mu);
    while (g_inst_delay_epoch < min_epoch) {
        int64_t left = deadline - real_ms();
        if (left <= 0) break;
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += left / 1000; ts.tv_nsec += (left % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_inst_cv, &g_inst_mu, &ts);
    }
    ok = (g_inst_delay_epoch >= min_epoch);
    pthread_mutex_unlock(&g_inst_mu);
    return ok;
}
static void installer_continue_once(void) {
    pthread_mutex_lock(&g_inst_mu);
    g_inst_continue = 1;
    pthread_cond_broadcast(&g_inst_cv);
    pthread_mutex_unlock(&g_inst_mu);
}
static void installer_request_exit(void) {
    pthread_mutex_lock(&g_inst_mu);
    g_inst_exit = 1;
    pthread_cond_broadcast(&g_inst_cv);
    pthread_mutex_unlock(&g_inst_mu);
}

static void *car_action_worker_main(void *arg) { car_action_task(arg); return NULL; }
static void *installer_thread_main(void *arg) {
    (void)arg;
    tls_is_installer = 1;
    installer_task(NULL);
    return NULL;
}
static void *h_sta_thread_main(void *arg) { h_sta((httpd_req_t *)arg); return NULL; }
static void *h_action_thread_main(void *arg) { h_action((httpd_req_t *)arg); return NULL; }
static void *h_status_thread_main(void *arg) { h_status((httpd_req_t *)arg); return NULL; }

// ---------------------------------------------------------------------------
// Minimal loopback fake car shell (root can bind 4445 in this WSL environment)
// ---------------------------------------------------------------------------
typedef enum { SRV_OFF = 0, SRV_SHELL_FAIL = 1, SRV_STALL = 2 } srv_mode_t;
static int g_srv_fd = -1;
static pthread_t g_srv_thread;
static int g_srv_running = 0;
static volatile int g_srv_stop = 0;
static atomic_int g_srv_mode = SRV_OFF;
static atomic_int g_srv_accepts = 0;
static atomic_int g_srv_version_replies = 0;
static atomic_int g_srv_verify_held = 0;
static char g_srv_probe_response[2048];

static void *fake_srv_loop(void *arg) {
    (void)arg;
    while (!g_srv_stop) {
        struct pollfd pfd = { .fd = g_srv_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) continue;
        int c = accept(g_srv_fd, NULL, NULL);
        if (c < 0) { if (!g_srv_stop) usleep(1000); continue; }
        atomic_fetch_add(&g_srv_accepts, 1);
        int mode = atomic_load(&g_srv_mode);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char buf[4096];
        size_t used = 0;
        buf[0] = 0;
        int would_block = 0;
        while (!g_srv_stop && used < sizeof(buf) - 1) {
            int n = (int)recv(c, buf + used, sizeof(buf) - 1 - used, 0);
            if (n > 0) {
                used += (size_t)n;
                buf[used] = 0;
                if (memchr(buf, '\n', used)) break;
                continue;
            }
            if (n == 0) break;
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { would_block = 1; break; }
            break;
        }
        if (mode == SRV_SHELL_FAIL) {
            if (strstr(buf, "AUTOUPDATE_VERSION") && strstr(buf, "__ER6_END__")) {
                const char *resp = g_srv_probe_response[0] ? g_srv_probe_response : "0\n__ER6_END__\n";
                ssize_t _ign = send(c, resp, strlen(resp), 0); (void)_ign;
                atomic_fetch_add(&g_srv_version_replies, 1);
            }
            // Any other command (install step0 __AU0__, etc.): close => installer failure.
        } else if (mode == SRV_STALL) {
            (void)would_block;
            if (strstr(buf, "ER6_VERIFY_WEB_TASK")) {
                const char *resp = atomic_load(&g_srv_verify_held)
                    ? "ER6_WEB_LOCK_HELD\nER6_APP_TX_PRESENT\n__ER6_END__\n"
                    : "ER6_WEB_LOCK_FREE\nER6_APP_TX_ABSENT\n__ER6_END__\n";
                ssize_t _ign = send(c, resp, strlen(resp), 0); (void)_ign;
            } else {
                // Keep the connection open until the client times out/closes or test stops.
                while (!g_srv_stop) {
                    int n = (int)recv(c, buf, sizeof(buf), 0);
                    if (n > 0) continue;
                    if (n == 0) break;
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
                    break;
                }
            }
        }
        close(c);
    }
    return NULL;
}
static int fake_srv_start(srv_mode_t mode) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(4445);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { perror("bind 127.0.0.1:4445"); close(fd); return -1; }
    if (listen(fd, 8) != 0) { close(fd); return -1; }
    g_srv_fd = fd;
    g_srv_stop = 0;
    atomic_store(&g_srv_mode, (int)mode);
    atomic_store(&g_srv_accepts, 0);
    atomic_store(&g_srv_version_replies, 0);
    atomic_store(&g_srv_verify_held, 0);
    g_srv_probe_response[0] = 0;
    if (pthread_create(&g_srv_thread, NULL, fake_srv_loop, NULL) != 0) { close(fd); g_srv_fd = -1; return -1; }
    g_srv_running = 1;
    return 0;
}
static void fake_srv_stop(void) {
    if (!g_srv_running) return;
    g_srv_stop = 1;
    if (g_srv_fd >= 0) shutdown(g_srv_fd, SHUT_RDWR);
    pthread_join(g_srv_thread, NULL);
    if (g_srv_fd >= 0) close(g_srv_fd);
    g_srv_fd = -1;
    g_srv_running = 0;
    atomic_store(&g_srv_mode, SRV_OFF);
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------
typedef struct { pthread_barrier_t *bar; int kind; int got; int busy; } racer_t;
typedef struct { pthread_barrier_t bar; racer_t a; racer_t b; } pair_t;
static void *racer(void *arg) {
    racer_t *r = (racer_t *)arg;
    pthread_barrier_wait(r->bar);
    r->busy = OP_NONE;
    r->got = op_try_begin(r->kind, &r->busy) ? 1 : 0;
    return NULL;
}
static atomic_int active, max_active, acquired;
typedef struct { int rounds; } stress_t;
static void *stress_worker(void *arg) {
    stress_t *s = (stress_t *)arg;
    for (int i = 0; i < s->rounds; i++) {
        int busy = OP_NONE;
        if (op_try_begin(OP_CAR_ACTION, &busy)) {
            int now = atomic_fetch_add(&active, 1) + 1;
            int prev = atomic_load(&max_active);
            while (now > prev && !atomic_compare_exchange_weak(&max_active, &prev, now)) {}
            atomic_fetch_add(&acquired, 1);
            sched_yield();
            atomic_fetch_sub(&active, 1);
            op_end();
        } else {
            sched_yield();
        }
    }
    return NULL;
}
typedef struct { httpd_req_t req; pthread_t th; int done; } dup_arg_t;
static void *dup_action(void *arg) {
    dup_arg_t *d = (dup_arg_t *)arg;
    h_action(&d->req);
    d->done = 1;
    return NULL;
}
static void *h_carip_thread_main(void *arg) { h_carip((httpd_req_t *)arg); return NULL; }

static void test_01_atomic_gate(void) {
    printf("\n[T01] atomic once-only claim (no check-then-take window)\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    CHECK(is_gate_free(), "T01 setup: gate starts free");

    int ok_rounds = 0;
    for (int i = 0; i < 200; i++) {
        pair_t p;
        memset(&p, 0, sizeof(p));
        pthread_barrier_init(&p.bar, NULL, 3);
        p.a.bar = &p.bar; p.a.kind = OP_INSTALL;
        p.b.bar = &p.bar; p.b.kind = OP_WIFI_CONFIG;
        pthread_t ta, tb;
        pthread_create(&ta, NULL, racer, &p.a);
        pthread_create(&tb, NULL, racer, &p.b);
        pthread_barrier_wait(&p.bar);
        pthread_join(ta, NULL); pthread_join(tb, NULL);
        int one = (p.a.got + p.b.got == 1);
        int loser_kind = p.a.got ? p.b.busy : p.a.busy;
        int winner_kind = p.a.got ? OP_INSTALL : OP_WIFI_CONFIG;
        int state_ok = (get_op_kind() == winner_kind);
        if (one && loser_kind == winner_kind && state_ok) {
            op_end();
            ok_rounds++;
        } else {
            if (p.a.got || p.b.got) op_end();
            pthread_barrier_destroy(&p.bar);
            break;
        }
        pthread_barrier_destroy(&p.bar);
    }
    CHECK(ok_rounds == 200, "T01 200 barrier rounds: exactly one winner, loser sees busy owner, state consistent");

    // Stress: four threads hammer try-acquire/release, assert never two owners.
    atomic_store(&active, 0); atomic_store(&max_active, 0); atomic_store(&acquired, 0);
    pthread_t th[4]; stress_t st = { .rounds = 3000 };
    for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, stress_worker, &st);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    CHECK(atomic_load(&acquired) > 1000, "T01 stress: many successful claims happened");
    CHECK(atomic_load(&max_active) == 1, "T01 stress: at most one owner at any moment");
    CHECK(is_gate_free(), "T01 gate released after stress");
}

static void test_02_install_busy_rejects_conflicts(void) {
    printf("\n[T02] install active: /api/sta, /api/carip, /api/install, /api/log immediately 409, no side effects; status stays 200\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    pthread_mutex_lock(&s_state_mux);
    strcpy(s_sta_ssid, "OldNet");
    strcpy(s_sta_pass, "OldPass123");
    s_sta_connected = true;
    strcpy(s_sta_ip, "192.168.43.2");
    strcpy(s_car_ip_hint, "192.168.43.10");
    strcpy(s_car_ip, "192.168.43.10");
    pthread_mutex_unlock(&s_state_mux);

    int busy = OP_NONE;
    CHECK(op_try_begin(OP_INSTALL, &busy) && get_op_kind() == OP_INSTALL, "T02 simulated installer holds OP_INSTALL");

    int mode0 = atomic_load(&f_wifi_set_mode_calls);
    int cfg0 = atomic_load(&f_wifi_set_config_calls);
    int disc0 = atomic_load(&f_wifi_disconnect_calls);
    int conn0 = atomic_load(&f_wifi_connect_calls);
    int nvs0 = atomic_load(&f_nvs_set_str_calls);
    int netif0 = atomic_load(&f_netif_get_ip_info_calls);

    httpd_req_t req;
    req_reset(&req, "/api/sta", "ssid=NewNet&pass=NewPass123", 1);
    int64_t t0 = real_ms();
    h_sta(&req);
    int64_t elapsed = real_ms() - t0;
    CHECK(strcmp(req.test_status, "409 Conflict") == 0, "T02 /api/sta during install => HTTP 409");
    CHECK(strstr(req.test_resp, "busy:") == req.test_resp && strstr(req.test_resp, "安装进行中") != NULL, "T02 /api/sta busy body names install owner");
    CHECK(elapsed < 250, "T02 /api/sta rejected immediately (<250ms)");
    CHECK(atomic_load(&f_wifi_set_mode_calls) == mode0 && atomic_load(&f_wifi_set_config_calls) == cfg0 &&
          atomic_load(&f_wifi_disconnect_calls) == disc0 && atomic_load(&f_wifi_connect_calls) == conn0,
          "T02 /api/sta conflict: zero Wi-Fi driver side effects");
    CHECK(atomic_load(&f_nvs_set_str_calls) == nvs0 && atomic_load(&f_nvs_commit_calls) == 0,
          "T02 /api/sta conflict: zero NVS side effects");
    pthread_mutex_lock(&s_state_mux);
    int state_untouched = (strcmp(s_sta_ssid, "OldNet") == 0 && strcmp(s_sta_pass, "OldPass123") == 0 &&
                           s_sta_connected == true && strcmp(s_sta_ip, "192.168.43.2") == 0 &&
                           strcmp(s_car_ip_hint, "192.168.43.10") == 0 && s_op_kind == OP_INSTALL);
    pthread_mutex_unlock(&s_state_mux);
    CHECK(state_untouched, "T02 /api/sta conflict: shared state and install ownership untouched");

    req_reset(&req, "/api/carip", "ip=10.0.0.5", 1);
    h_carip(&req);
    CHECK(strcmp(req.test_status, "409 Conflict") == 0 && strstr(req.test_resp, "busy:") != NULL, "T02 /api/carip during install => 409 busy");
    pthread_mutex_lock(&s_state_mux);
    int hint_untouched = (strcmp(s_car_ip_hint, "192.168.43.10") == 0 && strcmp(s_car_ip, "192.168.43.10") == 0);
    pthread_mutex_unlock(&s_state_mux);
    CHECK(atomic_load(&f_nvs_set_str_calls) == nvs0 && hint_untouched, "T02 /api/carip conflict: no NVS/hint/cache change");

    // Repeated install requests while install is active (threads, each own request object).
    dup_arg_t dups[4];
    for (int i = 0; i < 4; i++) {
        req_reset(&dups[i].req, "/api/install", NULL, 1);
        dups[i].done = 0;
        pthread_create(&dups[i].th, NULL, dup_action, &dups[i]);
    }
    int all409 = 1, allBusy = 1, allNoEffect = 1;
    for (int i = 0; i < 4; i++) {
        pthread_join(dups[i].th, NULL);
        if (strcmp(dups[i].req.test_status, "409 Conflict") != 0) all409 = 0;
        if (strstr(dups[i].req.test_resp, "busy:") == NULL) allBusy = 0;
        if (dups[i].req.test_resp_len == 0) allNoEffect = 0;
    }
    CHECK(all409 && allBusy && allNoEffect, "T02 four concurrent/repeated /api/install during install => all 409 busy");
    CHECK(atomic_load(&f_netif_get_ip_info_calls) == netif0, "T02 rejected install requests never probed the car");
    CHECK(atomic_load(&f_nvs_set_str_calls) == nvs0 && atomic_load(&f_wifi_disconnect_calls) == disc0,
          "T02 rejected install requests had no NVS/Wi-Fi side effects");

    req_reset(&req, "/api/log", NULL, 0);
    h_log(&req);
    CHECK(strcmp(req.test_status, "409 Conflict") == 0 && strstr(req.test_resp, "busy:") != NULL, "T02 /api/log during install => 409 busy (no queueing)");
    CHECK(atomic_load(&f_netif_get_ip_info_calls) == netif0, "T02 rejected /api/log never touched the car shell");

    req_reset(&req, "/api/status", NULL, 0);
    t0 = real_ms();
    h_status(&req);
    elapsed = real_ms() - t0;
    CHECK(strcmp(req.test_status, "200 OK") == 0, "T02 /api/status during install remains HTTP 200");
    CHECK(strstr(req.test_resp, "当前操作: 安装进行中") != NULL, "T02 status shows install owner");
    CHECK(strstr(req.test_resp, "忙碌：安装进行中（显示缓存快照，未主动查询）") != NULL, "T02 status shell line reports busy cache snapshot instead of querying");
    CHECK(strstr(req.test_resp, "车机 IP: 192.168.43.10") != NULL, "T02 status still returns local cached IP");
    CHECK(elapsed < 250, "T02 status response immediate (<250ms)");
    CHECK(atomic_load(&f_netif_get_ip_info_calls) == netif0, "T02 status contention did not touch car shell");
    CHECK(get_op_kind() == OP_INSTALL, "T02 status query did not steal/alter install ownership");

    req_reset(&req, "/api/devlog", NULL, 0);
    h_devlog(&req);
    CHECK(req.test_status[0] && strcmp(req.test_status, "200 OK") == 0, "T02 /api/devlog remains local and available");

    op_end();
    CHECK(get_op_kind() == OP_NONE && is_gate_free(), "T02 releasing install ownership frees gate");
}

static void test_03_network_config_blocks_installer(void) {
    printf("\n[T03] Wi-Fi config active: real installer_task defers, no overlap/no side effects, then resumes after config finishes\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    block_hook_reset();
    // Use a fake STA netif pointer with no valid IP => installer probe fails fast when it runs.
    s_sta_netif = &g_fake_netif;
    s_sta_connected = false;
    s_car_ip[0] = 0;
    strcpy(s_car_ip_hint, "192.168.43.10");

    g_hook_wifi_set_config = block_hook_enter;
    httpd_req_t hreq;
    req_reset(&hreq, "/api/sta", "ssid=NewNet2&pass=NewPass456", 1);
    pthread_t hth;
    CHECK(pthread_create(&hth, NULL, h_sta_thread_main, &hreq) == 0, "T03 start /api/sta thread");
    CHECK(block_hook_wait_entered(1500), "T03 /api/sta reached Wi-Fi set_config (owns OP_WIFI_CONFIG)");
    CHECK(get_op_kind() == OP_WIFI_CONFIG, "T03 gate owner is OP_WIFI_CONFIG while handler is inside radio config");
    int snap_mode = atomic_load(&f_wifi_set_mode_calls);
    int snap_cfg = atomic_load(&f_wifi_set_config_calls);
    int snap_disc = atomic_load(&f_wifi_disconnect_calls);
    int snap_conn = atomic_load(&f_wifi_connect_calls);
    int snap_nvs = atomic_load(&f_nvs_set_str_calls);
    int snap_netif = atomic_load(&f_netif_get_ip_info_calls);

    pthread_t ith;
    CHECK(pthread_create(&ith, NULL, installer_thread_main, NULL) == 0, "T03 start installer_task while Wi-Fi config blocked");
    CHECK(wait_for_log("installer: deferred, busy (Wi-Fi 配置/重连中)", 1500), "T03 installer observed Wi-Fi config owner and deferred");
    CHECK(wait_for_inst_delay(1, 1500), "T03 installer parked in retry delay (not blocked on lock)");
    CHECK(get_op_kind() == OP_WIFI_CONFIG, "T03 installer did not displace config owner");
    CHECK(atomic_load(&f_wifi_set_mode_calls) == snap_mode && atomic_load(&f_wifi_set_config_calls) == snap_cfg &&
          atomic_load(&f_wifi_disconnect_calls) == snap_disc && atomic_load(&f_wifi_connect_calls) == snap_conn &&
          atomic_load(&f_nvs_set_str_calls) == snap_nvs && atomic_load(&f_netif_get_ip_info_calls) == snap_netif,
          "T03 deferred installer had zero Wi-Fi/NVS/car-probe side effects");
    CHECK(!log_contains("installer: operation gate free, resuming"), "T03 installer did not start while network config still active");

    g_hook_wifi_set_config = NULL;
    block_hook_release();
    pthread_join(hth, NULL);
    CHECK(strcmp(hreq.test_status, "200 OK") == 0, "T03 /api/sta completes HTTP 200 after hook release");
    int after_nvs = atomic_load(&f_nvs_set_str_calls);
    CHECK(after_nvs == snap_nvs + 3, "T03 Wi-Fi config completed NVS ssid+pass+cleared-carip saves");
    pthread_mutex_lock(&s_state_mux);
    int ssid_ok = (strcmp(s_sta_ssid, "NewNet2") == 0 && strcmp(s_sta_pass, "NewPass456") == 0);
    pthread_mutex_unlock(&s_state_mux);
    CHECK(ssid_ok, "T03 configured SSID/password visible in shared state");

    installer_continue_once();
    CHECK(wait_for_log("installer: operation gate free, resuming", 2000), "T03 installer acquired gate after config handler released it");
    CHECK(wait_for_inst_delay(2, 2000), "T03 installer completed one gated attempt and parked again (gate already released)");
    CHECK(atomic_load(&f_netif_get_ip_info_calls) > snap_netif, "T03 installer actually executed its probe path after resume");
    CHECK(is_gate_free(), "T03 gate free while installer is between attempts");
    CHECK(log_count("installer: deferred, busy") == 1, "T03 deferral was logged once, not spammed");

    installer_request_exit();
    pthread_join(ith, NULL);
    CHECK(is_gate_free(), "T03 installer exit leaves gate free");
}

static void test_04_installer_failure_releases_gate_and_retry(void) {
    printf("\n[T04] real installer failure path releases OP_INSTALL; subsequent /api/sta succeeds; LED/state are failure not success\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    block_hook_reset();
    CHECK(fake_srv_start(SRV_SHELL_FAIL) == 0, "T04 fake car shell bound on 127.0.0.1:4445");
    s_sta_netif = &g_fake_netif;
    g_fake_sta_ip_valid = 1;
    strcpy(g_fake_sta_ip, "127.0.0.2");
    strcpy(g_fake_sta_mask, "255.255.255.0");
    pthread_mutex_lock(&s_state_mux);
    strcpy(s_car_ip_hint, "127.0.0.1");
    s_car_ip[0] = 0;
    s_sta_connected = true;
    strcpy(s_sta_ip, "127.0.0.2");
    pthread_mutex_unlock(&s_state_mux);

    pthread_t ith;
    CHECK(pthread_create(&ith, NULL, installer_thread_main, NULL) == 0, "T04 start real installer_task against local fake shell");
    int failed = wait_for_log("install attempt failed (fails=1)", 3000);
    CHECK(failed, "T04 installer reached real upload failure and recorded fails=1");
    CHECK(wait_for_inst_delay(1, 1500), "T04 installer parked after releasing gate");
    CHECK(get_op_kind() == OP_NONE && is_gate_free(), "T04 gate is free after installer failure (no permanent BUSY/deadlock)");
    CHECK(s_led_state == LED_FAULT, "T04 LED state is LED_FAULT on failed install, not LED_DONE");
    CHECK(atomic_load(&f_finish_normal_calls) == 0, "T04 failed install did not seal/log normal success");
    CHECK(atomic_load(&g_srv_version_replies) >= 1, "T04 fake shell actually answered the installer version probe");
    CHECK(is_gate_free(), "T04 gate still free immediately before retry");

    // Retry operation after failure: network config must work, then gate must be free again.
    httpd_req_t req;
    req_reset(&req, "/api/sta", "ssid=AfterFail&pass=AfterFail88", 1);
    h_sta(&req);
    CHECK(strcmp(req.test_status, "200 OK") == 0, "T04 /api/sta succeeds after installer failure");
    pthread_mutex_lock(&s_state_mux);
    int ssid_ok = strcmp(s_sta_ssid, "AfterFail") == 0;
    pthread_mutex_unlock(&s_state_mux);
    CHECK(ssid_ok && get_op_kind() == OP_NONE, "T04 retry applied config and released gate");

    installer_request_exit();
    pthread_join(ith, NULL);
    fake_srv_stop();
    CHECK(is_gate_free(), "T04 final state gate free");
}

static void test_05_web_action_timeout_releases_gate_and_retry(void) {
    printf("\n[T05] /api/check times out against stalled fake shell, releases gate, then /api/sta and a failed /api/sta both release cleanly\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    block_hook_reset();
    CHECK(fake_srv_start(SRV_STALL) == 0, "T05 fake stalled shell bound on 127.0.0.1:4445");
    strcpy(s_car_ip, "127.0.0.1");   // cached target => car_exec_locked tries connect directly
    s_car_ip_hint[0] = 0;

    atomic_store(&g_srv_verify_held, 1);   // car-side lock stays held until test releases it
    httpd_req_t req;
    req_reset(&req, "/api/check", NULL, 1);
    atomic_store(&f_time_scale, 100);   // 60s wait_marker timeout elapses in ~600ms
    int64_t t0 = real_ms();
    h_action(&req);
    int64_t handler_elapsed = real_ms() - t0;
    CHECK(handler_elapsed < 250, "T05 /api/check HTTP handler returns immediately; worker runs the command");
    CHECK(wait_for_req_response(&req, 3000), "T05 async /api/check response delivered");
    int64_t elapsed = real_ms() - t0;
    atomic_store(&f_time_scale, 1);
    CHECK(strcmp(req.test_status, "200 OK") == 0, "T05 /api/check timeout keeps HTTP 200 error text");
    CHECK(strstr(req.test_resp, "timed out") != NULL && strstr(req.test_resp, "may still be running") != NULL,
          "T05 timeout response explicitly says car-side task may still be running");
    CHECK(elapsed >= 300, "T05 timeout actually waited (accelerated clock, >=300ms wall)");
    CHECK(get_op_kind() == OP_NONE || get_op_kind() == OP_REMOTE_VERIFY, "T05 timeout released OP_CAR_ACTION worker ownership");
    CHECK(remote_unknown_is_set() == 1, "T05 timeout marks car task unknown, not equivalent to finished");
    CHECK(!is_gate_free(), "T05 while unknown, conflicting operation claims are refused");
    CHECK(atomic_load(&g_srv_accepts) >= 1, "T05 fake shell accepted the timed-out connection");

    // While the verifier reports the car-side lock still held, all conflicts are refused
    // with the explicit unknown state and must have zero side effects.
    int wifi0 = atomic_load(&f_wifi_set_config_calls);
    int nvs0 = atomic_load(&f_nvs_set_str_calls);
    req_reset(&req, "/api/sta", "ssid=TooSoon&pass=TooSoon123", 1);
    h_sta(&req);
    CHECK(strcmp(req.test_status, "409 Conflict") == 0 && strstr(req.test_resp, "状态未知") != NULL,
          "T05 /api/sta during unknown car task => 409 unknown (not allowed to interrupt)");
    CHECK(atomic_load(&f_wifi_set_config_calls) == wifi0 && atomic_load(&f_nvs_set_str_calls) == nvs0,
          "T05 rejected /api/sta during unknown had zero radio/NVS side effects");
    req_reset(&req, "/api/install", NULL, 1);
    h_action(&req);
    CHECK(strcmp(req.test_status, "409 Conflict") == 0 && strstr(req.test_resp, "状态未知") != NULL,
          "T05 new /api/install during unknown => 409 unknown");
    req_reset(&req, "/api/status", NULL, 0);
    h_status(&req);
    CHECK(strcmp(req.test_status, "200 OK") == 0 && strstr(req.test_resp, "当前操作: 车机任务状态未知") != NULL &&
          strstr(req.test_resp, "状态未知：上次网页命令超时") != NULL,
          "T05 /api/status during unknown returns 200 cached snapshot with unknown state");
    req_reset(&req, "/api/log", NULL, 0);
    h_log(&req);
    CHECK(strcmp(req.test_status, "409 Conflict") == 0 && strstr(req.test_resp, "状态未知") != NULL,
          "T05 /api/log during unknown => 409 unknown");

    // Release the simulated car-side lock. The background verifier must confirm free
    // before the unknown state is cleared and Wi-Fi config may proceed.
    atomic_store(&g_srv_verify_held, 0);
    CHECK(wait_remote_unknown_cleared(2000), "T05 verifier confirms car lock free and clears unknown");
    CHECK(is_gate_free(), "T05 gate usable again only after verification");

    req_reset(&req, "/api/sta", "ssid=AfterTimeout&pass=AfterTimeout88", 1);
    h_sta(&req);
    CHECK(strcmp(req.test_status, "200 OK") == 0, "T05 /api/sta succeeds after verification cleared unknown");
    pthread_mutex_lock(&s_state_mux);
    int ok1 = strcmp(s_sta_ssid, "AfterTimeout") == 0;
    pthread_mutex_unlock(&s_state_mux);
    CHECK(ok1 && get_op_kind() == OP_NONE, "T05 post-timeout Wi-Fi config applied and released gate");

    // Failure path inside /api/sta (NVS save fails after radio config): wrapper must release.
    g_fail_nvs_set = 1;
    req_reset(&req, "/api/sta", "ssid=FailNet&pass=FailPass99", 1);
    h_sta(&req);
    g_fail_nvs_set = 0;
    CHECK(strcmp(req.test_status, "500 Internal Server Error") == 0 && strstr(req.test_resp, "save failed") != NULL,
          "T05 /api/sta NVS failure returns 500 save failed");
    CHECK(get_op_kind() == OP_NONE && is_gate_free(), "T05 /api/sta early error path released OP_WIFI_CONFIG");
    req_reset(&req, "/api/sta", "ssid=Recovered&pass=Recovered88", 1);
    h_sta(&req);
    CHECK(strcmp(req.test_status, "200 OK") == 0, "T05 /api/sta succeeds again after its failure");
    CHECK(is_gate_free(), "T05 final gate free");

    fake_srv_stop();
}

static void test_06_deferred_reconnect(void) {
    printf("\n[T06] automatic reconnect during install is deferred; runs once after release; no connect while install owns gate\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    block_hook_reset();
    s_sta_retry_timer = &g_fake_netif;   // allow DISCONNECTED handler to "schedule" retry via fake timer
    int busy = OP_NONE;
    CHECK(op_try_begin(OP_INSTALL, &busy), "T06 simulated install holds gate");
    int conn0 = atomic_load(&f_wifi_connect_calls);
    sta_retry_cb(NULL);   // timer callback while install owns gate
    CHECK(atomic_load(&f_wifi_connect_calls) == conn0, "T06 retry timer did not call esp_wifi_connect during install");
    wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_START, NULL);
    CHECK(atomic_load(&f_wifi_connect_calls) == conn0, "T06 STA_START event did not call esp_wifi_connect during install");
    wifi_event_sta_disconnected_t disc = { .reason = 8 };
    wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &disc);
    CHECK(atomic_load(&f_wifi_connect_calls) == conn0, "T06 STA_DISCONNECTED handler only clears state/schedules retry, no connect");
    CHECK(atomic_load(&f_retry_timer_schedules) == 1, "T06 in-install disconnect scheduled retry timer (not executed inline)");
    sta_retry_cb(NULL);
    CHECK(atomic_load(&f_wifi_connect_calls) == conn0, "T06 fired retry timer while install active still did not connect");
    pthread_mutex_lock(&s_state_mux);
    int pending = s_sta_reconnect_pending;
    pthread_mutex_unlock(&s_state_mux);
    CHECK(pending == 1, "T06 reconnect is marked pending");

    op_end();
    usleep(10000);
    CHECK(atomic_load(&f_wifi_connect_calls) == conn0 + 1, "T06 releasing install gate serviced pending reconnect exactly once");
    pthread_mutex_lock(&s_state_mux);
    int pending_after = s_sta_reconnect_pending;
    pthread_mutex_unlock(&s_state_mux);
    CHECK(pending_after == 0 && get_op_kind() == OP_NONE && is_gate_free(), "T06 pending cleared and gate free after deferred connect");

    // Also defer while network config owns gate.
    conn0 = atomic_load(&f_wifi_connect_calls);
    CHECK(op_try_begin(OP_WIFI_CONFIG, &busy), "T06 simulated Wi-Fi config holds gate");
    sta_retry_cb(NULL);
    CHECK(atomic_load(&f_wifi_connect_calls) == conn0, "T06 retry deferred during Wi-Fi config");
    op_end();
    CHECK(atomic_load(&f_wifi_connect_calls) == conn0 + 1, "T06 retry runs after Wi-Fi config releases gate");
    CHECK(get_op_kind() == OP_NONE && is_gate_free(), "T06 final gate free");
}

static void test_07_early_returns_release_gate(void) {
    printf("\n[T07] early-return/error paths in handlers release gate; read-only status and devlog stay usable\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    block_hook_reset();
    httpd_req_t req;

    req_reset(&req, "/api/sta", "ssid=&pass=whatever", 1);
    h_sta(&req);
    CHECK(strcmp(req.test_status, "400 Bad Request") == 0, "T07 invalid /api/sta returns 400");
    CHECK(get_op_kind() == OP_NONE && is_gate_free(), "T07 invalid /api/sta released gate");
    CHECK(atomic_load(&f_wifi_set_config_calls) == 0 && atomic_load(&f_nvs_set_str_calls) == 0, "T07 invalid /api/sta had no config/NVS side effects");

    req_reset(&req, "/api/sta", "ssid=OkNet&pass=short", 1);
    h_sta(&req);
    CHECK(strcmp(req.test_status, "400 Bad Request") == 0 && is_gate_free(), "T07 short password /api/sta 400 and gate free");

    req_reset(&req, "/api/carip", "ip=999.1.1.1", 1);
    h_carip(&req);
    CHECK(strcmp(req.test_status, "400 Bad Request") == 0 && is_gate_free(), "T07 invalid /api/carip 400 and gate free");
    CHECK(atomic_load(&f_nvs_set_str_calls) == 0, "T07 invalid /api/carip had no NVS side effects");

    req_reset(&req, "/api/install", NULL, 1);
    req.uri = "/api/nope";
    h_action(&req);
    CHECK(strcmp(req.test_status, "400 Bad Request") == 0 && is_gate_free(), "T07 unknown action 400 and gate free");

    req_reset(&req, "/api/status", NULL, 0);
    h_status(&req);
    CHECK(strcmp(req.test_status, "200 OK") == 0 && get_op_kind() == OP_NONE && is_gate_free(), "T07 status works with free gate without taking ownership");
    CHECK(strstr(req.test_resp, "当前操作: 空闲") != NULL, "T07 status shows idle when nothing is active");

    req_reset(&req, "/api/log", NULL, 0);
    h_log(&req);
    CHECK(strcmp(req.test_status, "200 OK") == 0 && is_gate_free(), "T07 /api/log with free gate returns 200 and releases ownership");

    req_reset(&req, "/api/devlog", NULL, 0);
    h_devlog(&req);
    CHECK(strcmp(req.test_status, "200 OK") == 0 && is_gate_free(), "T07 /api/devlog available and gate free");
}

static void test_08_carip_and_web_action_conflicts(void) {
    printf("\n[T08] /api/carip active blocks /api/sta, /api/install and installer claim; active web action rejects duplicate installs without extra shell connects\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    block_hook_reset();
    s_sta_netif = &g_fake_netif;
    g_fake_sta_ip_valid = 1;
    strcpy(g_fake_sta_ip, "192.168.43.2");
    strcpy(g_fake_sta_mask, "255.255.255.0");
    g_hook_netif_get_ip_info = block_hook_enter;

    httpd_req_t creq;
    req_reset(&creq, "/api/carip", "ip=192.168.43.10", 1);
    pthread_t cth;
    CHECK(pthread_create(&cth, NULL, h_carip_thread_main, &creq) == 0, "T08 start /api/carip thread");
    CHECK(block_hook_wait_entered(1500), "T08 /api/carip reached netif validation while holding OP_CARIP");
    CHECK(get_op_kind() == OP_CARIP, "T08 gate owner is OP_CARIP");
    int snap_netif = atomic_load(&f_netif_get_ip_info_calls);
    int snap_nvs = atomic_load(&f_nvs_set_str_calls);
    int snap_wifi = atomic_load(&f_wifi_set_mode_calls);

    httpd_req_t req;
    req_reset(&req, "/api/sta", "ssid=BlockedNet&pass=BlockedPass1", 1);
    h_sta(&req);
    CHECK(strcmp(req.test_status, "409 Conflict") == 0 && strstr(req.test_resp, "车机 IP 设置中") != NULL, "T08 /api/sta during carip validation => 409 busy(carip)");
    CHECK(atomic_load(&f_wifi_set_mode_calls) == snap_wifi && atomic_load(&f_nvs_set_str_calls) == snap_nvs,
          "T08 /api/sta conflict had zero radio/NVS side effects");

    req_reset(&req, "/api/install", NULL, 1);
    h_action(&req);
    CHECK(strcmp(req.test_status, "409 Conflict") == 0 && strstr(req.test_resp, "车机 IP 设置中") != NULL, "T08 /api/install during carip validation => 409 busy(carip)");
    CHECK(atomic_load(&f_netif_get_ip_info_calls) == snap_netif, "T08 rejected /api/install did not probe the car");

    int busy = OP_NONE;
    CHECK(!op_try_begin(OP_INSTALL, &busy) && busy == OP_CARIP, "T08 installer cannot atomically claim OP_INSTALL while carip owns gate");
    CHECK(atomic_load(&f_nvs_set_str_calls) == snap_nvs, "T08 failed installer claim caused no NVS writes");

    g_hook_netif_get_ip_info = NULL;
    block_hook_release();
    pthread_join(cth, NULL);
    CHECK(strcmp(creq.test_status, "200 OK") == 0, "T08 /api/carip completes HTTP 200 after validation");
    pthread_mutex_lock(&s_state_mux);
    int hint_ok = strcmp(s_car_ip_hint, "192.168.43.10") == 0;
    pthread_mutex_unlock(&s_state_mux);
    CHECK(hint_ok && get_op_kind() == OP_NONE && is_gate_free(), "T08 carip applied hint and released gate");
    CHECK(atomic_load(&f_nvs_set_str_calls) == snap_nvs + 1, "T08 carip performed one NVS save after validation");

    // Active web /api/check against a stalled loopback shell; a duplicate /api/install
    // must be rejected immediately without a second shell connection.
    CHECK(fake_srv_start(SRV_STALL) == 0, "T08 fake stalled shell restarted");
    strcpy(s_car_ip, "127.0.0.1");
    s_car_ip_hint[0] = 0;
    atomic_store(&f_time_scale, 100);
    httpd_req_t areq, dreq;
    req_reset(&areq, "/api/check", NULL, 1);
    pthread_t ath;
    CHECK(pthread_create(&ath, NULL, h_action_thread_main, &areq) == 0, "T08 start active /api/check thread");
    int saw_active = 0;
    int64_t deadline = real_ms() + 1500;
    while (real_ms() < deadline) {
        if (get_op_kind() == OP_CAR_ACTION && atomic_load(&g_srv_accepts) >= 1) { saw_active = 1; break; }
        usleep(1000);
    }
    CHECK(saw_active, "T08 active /api/check owns OP_CAR_ACTION and connected to fake shell");
    int accepts_before = atomic_load(&g_srv_accepts);
    req_reset(&dreq, "/api/install", NULL, 1);
    int64_t t0 = real_ms();
    h_action(&dreq);
    int64_t elapsed = real_ms() - t0;
    CHECK(strcmp(dreq.test_status, "409 Conflict") == 0 && strstr(dreq.test_resp, "车机命令执行中") != NULL,
          "T08 duplicate /api/install during active car action => 409 busy(car action)");
    CHECK(elapsed < 250, "T08 duplicate install rejected immediately");
    CHECK(atomic_load(&g_srv_accepts) == accepts_before, "T08 duplicate install opened zero extra shell connections");

    // The async handler API lets the single HTTP task serve status while the worker is busy.
    httpd_req_t sreq;
    req_reset(&sreq, "/api/status", NULL, 0);
    int64_t st0 = real_ms();
    h_status(&sreq);
    int64_t selapsed = real_ms() - st0;
    CHECK(strcmp(sreq.test_status, "200 OK") == 0 && strstr(sreq.test_resp, "当前操作: 车机命令执行中") != NULL &&
          strstr(sreq.test_resp, "忙碌：车机命令执行中（显示缓存快照，未主动查询）") != NULL,
          "T08 /api/status during active web action => HTTP 200 local busy snapshot");
    CHECK(selapsed < 250, "T08 status returned promptly while async action active");

    int64_t tj = real_ms();
    pthread_join(ath, NULL);
    CHECK(real_ms() - tj < 250, "T08 h_action HTTP callback returned before the 60s-scaled command finished");
    CHECK(wait_for_req_response(&areq, 3000), "T08 async response delivered after active /api/check timeout");
    atomic_store(&f_time_scale, 1);
    CHECK(strcmp(areq.test_status, "200 OK") == 0 && strstr(areq.test_resp, "timed out") != NULL,
          "T08 active /api/check eventually times out; response states unresolved car task");
    CHECK(remote_unknown_is_set() == 1, "T08 active action timeout enters unknown until verified");
    CHECK(wait_remote_unknown_cleared(2000), "T08 verifier confirms free (verify_held=0) and clears unknown");
    CHECK(get_op_kind() == OP_NONE && is_gate_free(), "T08 gate usable after verification");
    fake_srv_stop();
}

typedef struct {
    pthread_barrier_t start, mid, end;
    int rounds;
} reconnect_race_t;
static void *reconnect_owner_thread(void *arg) {
    reconnect_race_t *c = (reconnect_race_t *)arg;
    for (int i = 0; i < c->rounds; i++) {
        pthread_barrier_wait(&c->start);
        int busy = OP_NONE;
        (void)op_try_begin(OP_INSTALL, &busy);
        pthread_barrier_wait(&c->mid);
        op_end();
        pthread_barrier_wait(&c->end);
    }
    return NULL;
}
static void *reconnect_retry_thread(void *arg) {
    reconnect_race_t *c = (reconnect_race_t *)arg;
    for (int i = 0; i < c->rounds; i++) {
        pthread_barrier_wait(&c->start);
        pthread_barrier_wait(&c->mid);
        sta_retry_cb(NULL);
        pthread_barrier_wait(&c->end);
    }
    return NULL;
}

static void test_09_reconnect_claim_no_lost_wakeup(void) {
    printf("\n[T09] concurrent op_end vs reconnect request: atomic claim+pending, exactly one connect per round\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    reconnect_race_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rounds = 3000;
    pthread_barrier_init(&ctx.start, NULL, 3);
    pthread_barrier_init(&ctx.mid, NULL, 3);
    pthread_barrier_init(&ctx.end, NULL, 3);
    pthread_t owner, retry;
    pthread_create(&owner, NULL, reconnect_owner_thread, &ctx);
    pthread_create(&retry, NULL, reconnect_retry_thread, &ctx);
    int ok_rounds = 0, prev_conn = 0;
    for (int i = 0; i < ctx.rounds; i++) {
        pthread_barrier_wait(&ctx.start);
        pthread_barrier_wait(&ctx.mid);
        pthread_barrier_wait(&ctx.end);
        pthread_mutex_lock(&s_state_mux);
        int pending = s_sta_reconnect_pending ? 1 : 0;
        int kind = s_op_kind;
        pthread_mutex_unlock(&s_state_mux);
        int got = atomic_load(&f_wifi_connect_calls);
        int delta = got - prev_conn;
        prev_conn = got;
        if (delta == 1 && pending == 0 && kind == OP_NONE) ok_rounds++;
        else if (ok_rounds == i) printf("DEBUG T09 first anomaly round=%d delta=%d pending=%d kind=%d\n", i, delta, pending, kind);
    }
    pthread_join(owner, NULL);
    pthread_join(retry, NULL);
    pthread_barrier_destroy(&ctx.start);
    pthread_barrier_destroy(&ctx.mid);
    pthread_barrier_destroy(&ctx.end);
    CHECK(ok_rounds == ctx.rounds, "T09 3000 rounds: each op_end/reconnect race yields exactly one connect, pending cleared, gate free");
    CHECK(get_op_kind() == OP_NONE && is_gate_free(), "T09 gate free after reconnect race stress");
}

static void test_10_status_cache_only(void) {
    printf("\n[T10] /api/status is cache-only: zero network on read, cached fields shown, refresh helper owns gate\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    httpd_req_t req;
    req_reset(&req, "/api/status", NULL, 0);
    h_status(&req);
    CHECK(strcmp(req.test_status, "200 OK") == 0 && strstr(req.test_resp, "不可达/未找到（缓存）") != NULL &&
          atomic_load(&f_netif_get_ip_info_calls) == 0,
          "T10 initial status reads cache with zero network/shell calls");
    status_cache_store(0, "V=16.1 A=8 T=enabled\nL4444=1\nL4445=1\n");
    req_reset(&req, "/api/status", NULL, 0);
    h_status(&req);
    CHECK(strstr(req.test_resp, "车机 Hellocar 版本: 16.1") != NULL && strstr(req.test_resp, "自动更新器版本: 8") != NULL &&
          strstr(req.test_resp, "更新器 timer: enabled") != NULL && strstr(req.test_resp, "可达（缓存）") != NULL,
          "T10 status reflects cached VERSION/AUTOUPDATE/timer without network");
    int busy = OP_NONE;
    CHECK(op_try_begin(OP_INSTALL, &busy), "T10 hold gate to prepare status test");
    req_reset(&req, "/api/status", NULL, 0);
    int64_t t0 = real_ms();
    h_status(&req);
    int64_t el = real_ms() - t0;
    CHECK(strstr(req.test_resp, "忙碌：安装进行中（显示缓存快照，未主动查询）") != NULL &&
          strstr(req.test_resp, "当前操作: 安装进行中") != NULL && el < 250,
          "T10 status during busy returns immediate cached snapshot");
    CHECK(atomic_load(&f_netif_get_ip_info_calls) == 0, "T10 status during busy made zero network calls");
    op_end();
    pthread_mutex_lock(&s_state_mux);
    s_installer_running = false;
    pthread_mutex_unlock(&s_state_mux);
    int refreshed = status_cache_refresh_once();
    CHECK(refreshed == 1 && get_op_kind() == OP_NONE && is_gate_free(),
          "T10 background refresh helper takes gate, runs, releases");
    CHECK(atomic_load(&f_netif_get_ip_info_calls) == 0, "T10 refresh helper with no netif made no external network call");
}

static int run_probe_attempt(const char *response, int *fails_out) {
    snprintf(g_srv_probe_response, sizeof(g_srv_probe_response), "%s", response);
    int busy = OP_NONE;
    if (!op_try_begin(OP_INSTALL, &busy)) return -999;
    int fails = 0;
    int r = installer_attempt(&fails);
    op_end();
    if (fails_out) *fails_out = fails;
    return r;
}

static void test_11_installer_state_verification(void) {
    printf("\n[T11] installed fast-path + step4 verify require timer enabled, reject update-hold, accept self-OTA newer version\n");
    fake_env_reset(); reset_runtime_state(); installer_control_reset();
    CHECK(fake_srv_start(SRV_SHELL_FAIL) == 0, "T11 fake shell on 127.0.0.1:4445");
    strcpy(s_car_ip, "127.0.0.1");
    s_car_ip_hint[0] = 0;
    s_sta_netif = NULL;
    s_sta_connected = false;
    CHECK(install_verify_ok("8\nenabled\nER6_NO_UPDATE_HOLD\n"), "T11 step4 verify accepts v8/timer enabled/no hold");
    CHECK(install_verify_ok("9\nenabled\nER6_NO_UPDATE_HOLD\n"), "T11 step4 verify accepts newer v9 from self-OTA race");
    CHECK(!install_verify_ok("8\nenabled\nER6_UPDATE_HOLD\n"), "T11 step4 verify rejects .update-hold");
    CHECK(!install_verify_ok("8\ndisabled\nER6_NO_UPDATE_HOLD\n"), "T11 step4 verify rejects timer disabled");
    CHECK(!install_verify_ok("7\nenabled\nER6_NO_UPDATE_HOLD\n"), "T11 step4 verify rejects older version 7");
    CHECK(!install_verify_ok("8\nenabled\n"), "T11 step4 verify rejects missing hold result");

    const char *good = "V=23 A=8 T=enabled\nL4444=0\nL4445=1\n8\nER6_NO_UPDATE_HOLD\n__ER6_END__\n";
    const char *timer_off = "V=23 A=8 T=disabled\nL4444=0\nL4445=1\n8\nER6_NO_UPDATE_HOLD\n__ER6_END__\n";
    const char *held = "V=23 A=8 T=enabled\nL4444=0\nL4445=1\n8\nER6_UPDATE_HOLD\n__ER6_END__\n";

    atomic_store(&f_finish_normal_calls, 0); s_led_state = LED_WORK; log_clear();
    int fails = 0;
    int r = run_probe_attempt(good, &fails);
    CHECK(r == INSTALL_ATTEMPT_DONE && fails == 0 && s_led_state == LED_DONE && atomic_load(&f_finish_normal_calls) == 1,
          "T11 A=8 + timer enabled + no hold => DONE (legitimate already-installed path)");
    CHECK(!log_contains("not reporting success"), "T11 clean installed state not marked failure");

    atomic_store(&f_finish_normal_calls, 0); s_led_state = LED_WORK; log_clear();
    r = run_probe_attempt(timer_off, &fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && fails == 0 && s_led_state == LED_FAULT && atomic_load(&f_finish_normal_calls) == 0,
          "T11 A=8 but timer disabled => STOP/FAULT and no success log");
    CHECK(log_contains("timer_enabled=0 update_hold=0 no_hold=1; not reporting success"), "T11 disabled-timer failure reason logged");

    atomic_store(&f_finish_normal_calls, 0); s_led_state = LED_WORK; log_clear();
    r = run_probe_attempt(held, &fails);
    CHECK(r == INSTALL_ATTEMPT_STOP && fails == 0 && s_led_state == LED_FAULT && atomic_load(&f_finish_normal_calls) == 0,
          "T11 A=8 + .update-hold => STOP/FAULT and no success log");
    CHECK(log_contains("timer_enabled=1 update_hold=1 no_hold=0; not reporting success"), "T11 update-hold failure reason logged");

    fake_srv_stop();
    CHECK(get_op_kind() == OP_NONE && is_gate_free(), "T11 gate free after probe cases");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    g_installer_owns_gate_fn = test_installer_owns_gate;
    s_action_q = xQueueCreate(1, sizeof(car_action_job_t));
    if (!s_action_q) { fprintf(stderr, "failed to create action queue\n"); return 2; }
    pthread_t action_worker;
    if (pthread_create(&action_worker, NULL, car_action_worker_main, s_action_q) != 0) {
        fprintf(stderr, "failed to start action worker\n");
        return 2;
    }
    pthread_detach(action_worker);
    printf("== er6-installer unified operation-gate concurrency regression ==\n");
    printf("real main.c compiled against host stubs; WSL/Linux pthreads; loopback 127.0.0.1:4445 fake shell\n");
    test_01_atomic_gate();
    test_02_install_busy_rejects_conflicts();
    test_03_network_config_blocks_installer();
    test_04_installer_failure_releases_gate_and_retry();
    test_05_web_action_timeout_releases_gate_and_retry();
    test_06_deferred_reconnect();
    test_07_early_returns_release_gate();
    test_08_carip_and_web_action_conflicts();
    test_09_reconnect_claim_no_lost_wakeup();
    test_10_status_cache_only();
    test_11_installer_state_verification();
    printf("\nCHECKS=%d FAILS=%d\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}

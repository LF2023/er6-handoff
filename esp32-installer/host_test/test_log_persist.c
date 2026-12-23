#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_partition.h"
#include "driver/uart.h"
#include "soc/uart_pins.h"

static uint8_t g_mem[24576];
static esp_partition_t g_part = { .size = sizeof(g_mem) };
static int g_checks = 0, g_fails = 0;
static void chk(const char *label, int cond) { g_checks++; printf("%s %s\n", cond ? "ok  " : "FAIL", label); if (!cond) g_fails++; }

const esp_partition_t *esp_partition_find_first(esp_partition_type_t t, esp_partition_subtype_t s, const char *l) { (void)t;(void)s;(void)l; return &g_part; }
esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t len) { (void)p; if (off > sizeof(g_mem) || len > sizeof(g_mem) - off) return ESP_FAIL; memcpy(dst, g_mem + off, len); return ESP_OK; }
esp_err_t esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t len) { (void)p; if (off > sizeof(g_mem) || len > sizeof(g_mem) - off) return ESP_FAIL; const uint8_t *s = src; for (size_t i = 0; i < len; i++) { if ((g_mem[off+i] & s[i]) != s[i]) return ESP_FAIL; g_mem[off+i] &= s[i]; } return ESP_OK; }
esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t len) { (void)p; if (off > sizeof(g_mem) || len > sizeof(g_mem) - off) return ESP_FAIL; memset(g_mem + off, 0xFF, len); return ESP_OK; }
const char *esp_err_to_name(esp_err_t e) { (void)e; return "err"; }
int64_t esp_timer_get_time(void) { static int64_t t = 0; t += 1000; return t; }
void er6_test_esp_log(char level, const char *tag, const char *fmt, ...) { (void)level; (void)tag; (void)fmt; }

void vTaskDelay(TickType_t t) { (void)t; }
void vTaskDelete(TaskHandle_t t) { (void)t; }
UBaseType_t uxTaskGetNumberOfTasks(void) { return 3; }
BaseType_t xTaskCreate(TaskFunction_t f, const char *n, uint32_t s, void *a, UBaseType_t p, TaskHandle_t *o) { (void)f;(void)n;(void)s;(void)a;(void)p; if(o)*o=NULL; return pdPASS; }
typedef struct { int x; } lp_sem_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void) { static lp_sem_t s; return &s; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) { (void)s;(void)t; return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return pdTRUE; }
esp_err_t uart_param_config(int p, const uart_config_t *c) { (void)p;(void)c; return ESP_OK; }
esp_err_t uart_set_pin(int p, int tx, int rx, int rts, int cts) { (void)p;(void)tx;(void)rx;(void)rts;(void)cts; return ESP_OK; }
esp_err_t uart_driver_install(int p, int a, int b, int c, void *d, int e) { (void)p;(void)a;(void)b;(void)c;(void)d;(void)e; return ESP_OK; }
int uart_write_bytes(int p, const void *s, uint32_t n) { (void)p;(void)s; return (int)n; }
int uart_read_bytes(int p, void *d, uint32_t l, uint32_t t) { (void)p;(void)d;(void)l;(void)t; return 0; }

#include "../main/er6_log_esp.c"

static void reprobe(void) { er6_log_esp_init(); }
int main(void) {
    memset(g_mem, 0xFF, sizeof(g_mem));
    er6_log_esp_init();
    chk("fresh Flash: previous state NONE", er6_log_esp_previous_install_state() == ER6_PREV_INSTALL_NONE);
    er6_log_esp_start_run();
    chk("active run marker NOT_EXECUTED persisted", er6_log_esp_mark_install_state("NOT_EXECUTED", "phase=persist-test"));
    er6_log_esp_note("ER6_SIGNAL state=UNKNOWN led=RED_SOLID manual=required phase=persist-test");
    chk("Flash contains ER6_SIGNAL UNKNOWN led/manual line",
        memmem(g_mem, sizeof(g_mem), "ER6_SIGNAL state=UNKNOWN led=RED_SOLID manual=required",
               strlen("ER6_SIGNAL state=UNKNOWN led=RED_SOLID manual=required")) != NULL);
    chk("reading active record returns NOT_EXECUTED", er6_log_esp_previous_install_state() == ER6_PREV_INSTALL_NOT_EXECUTED);
    chk("pre-write UNKNOWN marker persisted", er6_log_esp_mark_install_state("UNKNOWN", "phase=persist-test"));
    chk("reading active record returns UNKNOWN", er6_log_esp_previous_install_state() == ER6_PREV_INSTALL_UNKNOWN);
    er6_log_esp_fail("ER6_INSTALL_STATE=UNKNOWN phase=persist-test sealed");
    chk("sealed UNKNOWN still detected", er6_log_esp_previous_install_state() == ER6_PREV_INSTALL_UNKNOWN);
    uint8_t before_clear[sizeof(g_mem)]; memcpy(before_clear, g_mem, sizeof(g_mem));
    er6_log_console_handle_line("CLEAR");
    chk("CLEAR refused while UNKNOWN is sealed (Flash unchanged)", memcmp(before_clear, g_mem, sizeof(g_mem)) == 0);
    reprobe(); // model reboot after sealed UNKNOWN (s_session is NULL)
    chk("after reboot actual Flash scan returns UNKNOWN", er6_log_esp_previous_install_state() == ER6_PREV_INSTALL_UNKNOWN);
    er6_log_esp_start_run();
    chk("carry window: unmarked unsealed new record still inherits old UNKNOWN", er6_log_esp_previous_install_state() == ER6_PREV_INSTALL_UNKNOWN);
    er6_log_esp_note("ER6_SIGNAL state=SUCCESS led=GREEN_SOLID manual=none phase=persist-test");
    chk("SUCCESS marker persisted after strict success", er6_log_esp_mark_install_state("SUCCESS", "phase=persist-test"));
    chk("finish_normal returns true on NORMAL seal", er6_log_esp_finish_normal() == true);
    chk("after sealed SUCCESS previous state is SUCCESS", er6_log_esp_previous_install_state() == ER6_PREV_INSTALL_SUCCESS);
    reprobe();
    chk("after reboot actual Flash scan returns SUCCESS", er6_log_esp_previous_install_state() == ER6_PREV_INSTALL_SUCCESS);
    chk("Flash contains ER6_SIGNAL SUCCESS led/manual line",
        memmem(g_mem, sizeof(g_mem), "ER6_SIGNAL state=SUCCESS led=GREEN_SOLID manual=none",
               strlen("ER6_SIGNAL state=SUCCESS led=GREEN_SOLID manual=none")) != NULL);
    // Abnormal power loss after SUCCESS marker but before NORMAL seal -> UNKNOWN.
    er6_log_esp_start_run();
    chk("SUCCESS candidate marker persisted before seal", er6_log_esp_mark_install_state("SUCCESS", "phase=powerloss-unsealed"));
    er6_log_session_free(s_session); s_session = NULL;  // simulate abrupt power loss (no finish_normal)
    reprobe();
    chk("unsealed SUCCESS after power loss -> previous state UNKNOWN", er6_log_esp_previous_install_state() == ER6_PREV_INSTALL_UNKNOWN);
    er6_log_view_t v; int top = -1;
    for (int i = 0; i < (int)ER6_LOG_SLOT_COUNT; i++) { if (er6_log_inspect(&s_store, i, &v) == ER6_LOG_OK && v.kind == ER6_LOG_KIND_RECORD && (top < 0 || v.seq > 0)) top = i; }
    // pick the highest-seq slot reliably
    uint32_t topseq = 0; top = -1;
    for (int i = 0; i < (int)ER6_LOG_SLOT_COUNT; i++) { if (er6_log_inspect(&s_store, i, &v) == ER6_LOG_OK && v.kind == ER6_LOG_KIND_RECORD && v.seq >= topseq) { topseq = v.seq; top = i; } }
    chk("found top record for corruption test", top >= 0);
    if (top >= 0) { g_mem[(size_t)top * ER6_LOG_SECTOR_SIZE] ^= 0x01; reprobe();
        chk("corrupted latest record header fails closed to UNKNOWN", er6_log_esp_previous_install_state() == ER6_PREV_INSTALL_UNKNOWN); }
    printf("PERSIST_CHECKS=%d FAILS=%d\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}

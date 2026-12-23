#ifndef ER6_TEST_LOG_ESP_H
#define ER6_TEST_LOG_ESP_H
#include <stdbool.h>
void er6_log_esp_init(void);
void er6_log_esp_add_known_secret(const char *secret);
void er6_log_esp_start_run(void);
void er6_log_esp_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void er6_log_esp_finish_normal(void);
void er6_log_esp_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void er6_log_esp_start_console(void);
bool er6_log_esp_ready(void);
#endif

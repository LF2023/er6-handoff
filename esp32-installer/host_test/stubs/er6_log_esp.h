#ifndef ER6_TEST_LOG_ESP_H
#define ER6_TEST_LOG_ESP_H
#include <stdbool.h>
void er6_log_esp_init(void);
void er6_log_esp_add_known_secret(const char *secret);
void er6_log_esp_start_run(void);
void er6_log_esp_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool er6_log_esp_finish_normal(void);
void er6_log_esp_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void er6_log_esp_start_console(void);
bool er6_log_esp_ready(void);
bool er6_log_esp_mark_install_state(const char *state, const char *detail);
typedef enum {
    ER6_PREV_INSTALL_NONE = 0,
    ER6_PREV_INSTALL_NOT_EXECUTED,
    ER6_PREV_INSTALL_FAILED,
    ER6_PREV_INSTALL_SUCCESS,
    ER6_PREV_INSTALL_UNKNOWN
} er6_prev_install_state_t;
er6_prev_install_state_t er6_log_esp_previous_install_state(void);
#endif

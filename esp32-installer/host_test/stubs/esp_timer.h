#ifndef ER6_TEST_ESP_TIMER_H
#define ER6_TEST_ESP_TIMER_H
#include <stdint.h>
#include "esp_err.h"
typedef void *esp_timer_handle_t;
typedef void (*esp_timer_cb_t)(void *);
typedef struct { esp_timer_cb_t callback; const char *name; } esp_timer_create_args_t;
int64_t esp_timer_get_time(void);
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out);
esp_err_t esp_timer_start_once(esp_timer_handle_t h, uint64_t timeout_us);
#endif

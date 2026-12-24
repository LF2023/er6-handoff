#ifndef ER6_TEST_WEB_H
#define ER6_TEST_WEB_H
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#define ER6_DIAG_MAX 16384
esp_err_t er6_web_start(void);
void er6_live_status_text(char *out, size_t cap);
size_t er6_diag_copy(char *dst, size_t cap);
#endif

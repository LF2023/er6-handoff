#ifndef ER6_TEST_ESP_LOG_H
#define ER6_TEST_ESP_LOG_H
#include <stdarg.h>
typedef int (*vprintf_like_t)(const char *, va_list);
void esp_log_set_vprintf(vprintf_like_t f);
void er6_test_esp_log(char level, const char *tag, const char *fmt, ...);
#define ESP_LOGE(tag, fmt, ...) er6_test_esp_log('E', tag, fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) er6_test_esp_log('W', tag, fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) er6_test_esp_log('I', tag, fmt, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) er6_test_esp_log('D', tag, fmt, ##__VA_ARGS__)
#endif

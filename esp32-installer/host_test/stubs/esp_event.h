#ifndef ER6_TEST_ESP_EVENT_H
#define ER6_TEST_ESP_EVENT_H
#include <stdint.h>
#include "esp_err.h"
typedef const char *esp_event_base_t;
typedef void (*esp_event_handler_t)(void *arg, esp_event_base_t base, int32_t id, void *data);
extern const char * const ER6_TEST_WIFI_EVENT;
extern const char * const ER6_TEST_IP_EVENT;
#define WIFI_EVENT ER6_TEST_WIFI_EVENT
#define IP_EVENT ER6_TEST_IP_EVENT
#define ESP_EVENT_ANY_ID (-1)
esp_err_t esp_event_loop_create_default(void);
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id, esp_event_handler_t handler, void *arg, void **instance);
#endif

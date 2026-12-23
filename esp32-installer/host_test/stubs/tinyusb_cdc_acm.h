#ifndef ER6_TEST_TINYUSB_CDC_ACM_H
#define ER6_TEST_TINYUSB_CDC_ACM_H
#include "esp_err.h"
#define TINYUSB_CDC_ACM_0 0
typedef struct { int cdc_port; void *callback_rx; void *callback_rx_wanted_char; void *callback_line_state_changed; void *callback_line_coding_changed; } tinyusb_config_cdcacm_t;
esp_err_t tinyusb_cdcacm_init(const tinyusb_config_cdcacm_t *cfg);
#endif

#ifndef ER6_TEST_LED_STRIP_H
#define ER6_TEST_LED_STRIP_H
#include <stdint.h>
#include "esp_err.h"
#include "er6_test_gpio.h"
typedef void *led_strip_handle_t;
typedef enum { LED_MODEL_WS2812 = 0 } led_model_t;
typedef struct { int strip_gpio_num; uint32_t max_leds; led_model_t led_model; int color_component_format; } led_strip_config_t;
typedef struct { int clk_src; uint32_t resolution_hz; int mem_block_symbols; struct { int with_dma; } flags; } led_strip_rmt_config_t;
#define LED_STRIP_COLOR_COMPONENT_FMT_GRB 0
#define LED_STRIP_COLOR_COMPONENT_FMT_RGB 1
#define RMT_CLK_SRC_DEFAULT 0
esp_err_t led_strip_new_rmt_device(const led_strip_config_t *c, const led_strip_rmt_config_t *r, led_strip_handle_t *out);
esp_err_t led_strip_clear(led_strip_handle_t h);
esp_err_t led_strip_set_pixel(led_strip_handle_t h, uint32_t idx, uint32_t r, uint32_t g, uint32_t b);
esp_err_t led_strip_refresh(led_strip_handle_t h);
#endif

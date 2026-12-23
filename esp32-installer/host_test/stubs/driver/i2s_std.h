#ifndef ER6_TEST_I2S_STD_H
#define ER6_TEST_I2S_STD_H
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#include "er6_test_gpio.h"
typedef void *i2s_chan_handle_t;
typedef enum { I2S_NUM_0 = 0 } i2s_port_t;
typedef enum { I2S_ROLE_MASTER = 0 } i2s_role_t;
typedef struct { i2s_port_t id; i2s_role_t role; int auto_clear_after_cb; } i2s_chan_config_t;
typedef struct { uint32_t sample_rate_hz; } i2s_std_clk_config_t;
typedef struct { int data_bit_width; int slot_mode; } i2s_std_slot_config_t;
typedef struct { int mclk_inv; int bclk_inv; int ws_inv; } i2s_std_gpio_invert_t;
typedef struct { int mclk; int bclk; int ws; int dout; int din; i2s_std_gpio_invert_t invert_flags; } i2s_std_gpio_config_t;
typedef struct { i2s_std_clk_config_t clk_cfg; i2s_std_slot_config_t slot_cfg; i2s_std_gpio_config_t gpio_cfg; } i2s_std_config_t;
#define I2S_CHANNEL_DEFAULT_CONFIG(i, r) { .id = (i), .role = (r), .auto_clear_after_cb = 0 }
#define I2S_STD_CLK_DEFAULT_CONFIG(rate) { .sample_rate_hz = (rate) }
#define I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bits, mode) { .data_bit_width = (bits), .slot_mode = (mode) }
#define I2S_DATA_BIT_WIDTH_32BIT 32
#define I2S_SLOT_MODE_MONO 1
#define I2S_GPIO_UNUSED (-1)
esp_err_t i2s_new_channel(const i2s_chan_config_t *cfg, i2s_chan_handle_t *tx, i2s_chan_handle_t *rx);
esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t h, const i2s_std_config_t *cfg);
esp_err_t i2s_channel_enable(i2s_chan_handle_t h);
esp_err_t i2s_del_channel(i2s_chan_handle_t h);
esp_err_t i2s_channel_write(i2s_chan_handle_t h, const void *buf, size_t len, size_t *written, uint32_t timeout);
#endif

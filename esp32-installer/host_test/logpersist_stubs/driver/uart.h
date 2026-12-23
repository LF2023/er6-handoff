#ifndef LP_UART_H
#define LP_UART_H
#include <stdint.h>
#include "esp_err.h"
#define UART_NUM_0 0
#define UART_DATA_8_BITS 3
#define UART_PARITY_DISABLE 0
#define UART_STOP_BITS_1 1
#define UART_HW_FLOWCTRL_DISABLE 0
#define UART_SCLK_DEFAULT 0
#define UART_PIN_NO_CHANGE (-1)
typedef struct { int baud_rate, data_bits, parity, stop_bits, flow_ctrl, source_clk; } uart_config_t;
esp_err_t uart_param_config(int port, const uart_config_t *cfg);
esp_err_t uart_set_pin(int port, int tx, int rx, int rts, int cts);
esp_err_t uart_driver_install(int port, int rx_buf, int tx_buf, int queue, void *q, int intr);
int uart_write_bytes(int port, const void *src, uint32_t len);
int uart_read_bytes(int port, void *dst, uint32_t len, uint32_t timeout);
#endif

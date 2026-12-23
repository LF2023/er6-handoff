#ifndef ER6_TEST_ESP_WIFI_H
#define ER6_TEST_ESP_WIFI_H
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"
typedef enum { WIFI_IF_STA = 0, WIFI_IF_AP = 1 } wifi_interface_t;
typedef enum { WIFI_MODE_AP = 1, WIFI_MODE_APSTA = 3 } wifi_mode_t;
typedef enum { WIFI_PS_NONE = 0 } wifi_ps_type_t;
typedef enum { WIFI_AUTH_WPA2_PSK = 3 } wifi_auth_mode_t;
typedef struct { uint8_t ssid[32]; uint8_t password[64]; } wifi_sta_config_t;
typedef struct { uint8_t ssid[32]; uint8_t ssid_len; uint8_t channel; wifi_auth_mode_t authmode; uint8_t max_connection; uint8_t password[64]; } wifi_ap_config_t;
typedef union { wifi_sta_config_t sta; wifi_ap_config_t ap; } wifi_config_t;
typedef struct { uint8_t mac[6]; } wifi_sta_info_t;
typedef struct { int num; wifi_sta_info_t sta[16]; } wifi_sta_list_t;
#define ESP_WIFI_MAX_CONN_NUM 16
typedef struct { int dummy; } wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() { .dummy = 0 }
typedef struct { uint8_t reason; } wifi_event_sta_disconnected_t;
typedef struct { esp_netif_ip_info_t ip_info; } ip_event_got_ip_t;
enum { WIFI_EVENT_STA_START = 1, WIFI_EVENT_STA_DISCONNECTED = 2, WIFI_EVENT_AP_START = 3, WIFI_EVENT_AP_STOP = 4 };
enum { IP_EVENT_STA_GOT_IP = 100, IP_EVENT_STA_LOST_IP = 101 };
esp_err_t esp_wifi_init(const wifi_init_config_t *cfg);
esp_err_t esp_wifi_set_mode(wifi_mode_t mode);
esp_err_t esp_wifi_set_config(wifi_interface_t iface, wifi_config_t *cfg);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_set_ps(wifi_ps_type_t ps);
esp_err_t esp_wifi_connect(void);
esp_err_t esp_wifi_disconnect(void);
esp_err_t esp_wifi_ap_get_sta_list(wifi_sta_list_t *list);
#endif

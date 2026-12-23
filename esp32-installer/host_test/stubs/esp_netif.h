#ifndef ER6_TEST_ESP_NETIF_H
#define ER6_TEST_ESP_NETIF_H
#include <stdint.h>
#include "esp_err.h"
typedef struct er6_test_netif { int unused; } esp_netif_t;
typedef struct { uint32_t addr; } esp_ip4_addr_t;
typedef struct { esp_ip4_addr_t ip; esp_ip4_addr_t netmask; esp_ip4_addr_t gw; } esp_netif_ip_info_t;
typedef struct { uint8_t mac[6]; esp_ip4_addr_t ip; } esp_netif_pair_mac_ip_t;
#define IPSTR "%u.%u.%u.%u"
#define IP2STR(ipaddr) (unsigned)((ipaddr)->addr & 0xff), (unsigned)(((ipaddr)->addr >> 8) & 0xff), (unsigned)(((ipaddr)->addr >> 16) & 0xff), (unsigned)(((ipaddr)->addr >> 24) & 0xff)
esp_err_t esp_netif_init(void);
esp_netif_t *esp_netif_create_default_wifi_sta(void);
esp_netif_t *esp_netif_create_default_wifi_ap(void);
esp_err_t esp_netif_set_hostname(esp_netif_t *n, const char *h);
esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *info);
esp_err_t esp_netif_dhcps_get_clients_by_mac(esp_netif_t *n, int num, esp_netif_pair_mac_ip_t *pairs);
#endif

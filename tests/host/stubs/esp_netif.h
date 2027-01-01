#pragma once
// Host-test stub for the esp_netif surface wifi_provision uses.
#include <stdint.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { uint32_t addr; } esp_ip4_addr_t;
typedef struct {
  esp_ip4_addr_t ip;
  esp_ip4_addr_t netmask;
  esp_ip4_addr_t gw;
} esp_netif_ip_info_t;
typedef struct {
  esp_netif_ip_info_t ip_info;
} ip_event_got_ip_t;
typedef struct { int dummy; } esp_netif_t;
#define IPSTR "%u.%u.%u.%u"
#define IP2STR(x) 0u, 0u, 0u, 0u
esp_err_t esp_netif_init(void);
esp_netif_t* esp_netif_create_default_wifi_sta(void);
esp_netif_t* esp_netif_create_default_wifi_ap(void);
#ifdef __cplusplus
}
#endif

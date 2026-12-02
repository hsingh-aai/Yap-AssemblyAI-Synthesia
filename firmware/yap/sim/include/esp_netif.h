#pragma once
// Simulator: just what mode_info.c reads (the station's IP), answered by the fake Wi-Fi (sim/src/fake_net.cpp).
#include <stdint.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { uint32_t addr; } esp_ip4_addr_t;
typedef struct { esp_ip4_addr_t ip, netmask, gw; } esp_netif_ip_info_t;
typedef struct esp_netif_obj esp_netif_t;
esp_netif_t *esp_netif_get_handle_from_ifkey(const char *if_key);
esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *ip_info);
#ifdef __cplusplus
}
#endif
#define IPSTR "%d.%d.%d.%d"
#define esp_ip4_addr1_16(a) ((uint16_t)((a)->addr & 0xff))
#define esp_ip4_addr2_16(a) ((uint16_t)(((a)->addr >> 8) & 0xff))
#define esp_ip4_addr3_16(a) ((uint16_t)(((a)->addr >> 16) & 0xff))
#define esp_ip4_addr4_16(a) ((uint16_t)(((a)->addr >> 24) & 0xff))
#define IP2STR(ipaddr) esp_ip4_addr1_16(ipaddr), esp_ip4_addr2_16(ipaddr), esp_ip4_addr3_16(ipaddr), esp_ip4_addr4_16(ipaddr)

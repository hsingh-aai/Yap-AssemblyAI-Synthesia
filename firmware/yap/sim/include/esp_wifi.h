#pragma once
// Simulator: just what mode_info.c reads (the joined AP), answered by the fake Wi-Fi (sim/src/fake_net.cpp).
#include <stdint.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { uint8_t bssid[6]; uint8_t ssid[33]; uint8_t primary; int8_t rssi; } wifi_ap_record_t;
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap_info);
#ifdef __cplusplus
}
#endif

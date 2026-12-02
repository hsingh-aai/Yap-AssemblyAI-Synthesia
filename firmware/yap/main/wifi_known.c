// Saved Wi-Fi networks (wifi.h): the list in NVS, and joining the first one in range at boot. Only uses wifi.c's
// public calls, so the simulator runs this file as it is against its stand-in network.

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "wifi.h"

static const char *TAG = "wifi";

int wifi_known(wifi_known_t *out, int max)
{
    nvs_handle_t h;
    if (nvs_open("watch", NVS_READONLY, &h) != ESP_OK) return 0;
    int n = 0;
    for (int i = 0; i < WIFI_KNOWN_MAX && n < max; i++) {
        char ks[8], kp[8];
        snprintf(ks, sizeof ks, i ? "ssid%d" : "ssid", i);
        snprintf(kp, sizeof kp, i ? "pass%d" : "pass", i);
        size_t len = sizeof out[n].ssid;
        if (nvs_get_str(h, ks, out[n].ssid, &len) != ESP_OK || !out[n].ssid[0]) continue;
        len = sizeof out[n].pass;
        if (nvs_get_str(h, kp, out[n].pass, &len) != ESP_OK) out[n].pass[0] = 0;
        bool dup = false;
        for (int j = 0; j < n; j++) dup |= strcmp(out[j].ssid, out[n].ssid) == 0;
        if (!dup) n++;
    }
    nvs_close(h);
    return n;
}

bool wifi_known_pass(const char *ssid, char *pass, size_t pass_len)
{
    wifi_known_t k[WIFI_KNOWN_MAX];
    int n = wifi_known(k, WIFI_KNOWN_MAX);
    for (int i = 0; i < n; i++)
        if (strcmp(k[i].ssid, ssid) == 0) {
            strlcpy(pass, k[i].pass, pass_len);
            return true;
        }
    return false;
}

static bool join_blocking(const wifi_known_t *k)
{
    wifi_join(k->ssid, k->pass);
    int r;
    while ((r = wifi_join_poll()) == 0) vTaskDelay(pdMS_TO_TICKS(100));
    if (r < 0) ESP_LOGW(TAG, "WIFI '%s' failed: %s", k->ssid, wifi_why());
    return r > 0;
}

bool wifi_join_known(char *joined, size_t joined_len)
{
    wifi_known_t k[WIFI_KNOWN_MAX];
    int n = wifi_known(k, WIFI_KNOWN_MAX);
    if (!n) return false;
    static wifi_net_t heard[24];  // boot only; keeps it off the main task's stack
    int nh = wifi_scan(heard, sizeof heard / sizeof heard[0]);
    bool tried[WIFI_KNOWN_MAX] = { 0 };
    for (int i = 0; i < n; i++) {
        bool near = false;
        for (int j = 0; j < nh; j++) near |= strcmp(heard[j].ssid, k[i].ssid) == 0;
        if (!near) continue;
        tried[i] = true;
        strlcpy(joined, k[i].ssid, joined_len);
        if (join_blocking(&k[i])) return true;
    }
    if (tried[0]) return false;
    strlcpy(joined, k[0].ssid, joined_len);  // nothing saved was heard, or only others: maybe the first is hidden
    return join_blocking(&k[0]);
}

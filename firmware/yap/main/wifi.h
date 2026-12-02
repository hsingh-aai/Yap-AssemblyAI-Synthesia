#pragma once
// Wi-Fi for the watch: station mode, joins in the background, scans for the on-watch picker (mode_wifi.cpp), and keeps
// the chosen network in NVS (namespace "watch", keys "ssid"/"pass": the same keys tools/yap_provision.py writes).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secure;
} wifi_net_t;

/// Start the Wi-Fi driver (station mode, no power save). Call once, after nvs_flash_init.
void wifi_init(void);

/// Start joining ssid (pass may be "" for an open network). Returns at once; poll with wifi_join_poll().
void wifi_join(const char *ssid, const char *pass);
/// 1 = connected, 0 = still trying, -1 = gave up after 15 s (wifi_why() says why).
int wifi_join_poll(void);
/// Why the last join failed, in plain words ("wrong password", "out of range", ...).
const char *wifi_why(void);

bool wifi_up(void);
/// Current network name, signal and IP (when connected).
bool wifi_current(char *ssid, size_t ssid_len, int *rssi, char *ip, size_t ip_len);

/// Scan (blocks ~2-3 s). Hidden networks skipped, one entry per name (the strongest), strongest first. Returns count.
int wifi_scan(wifi_net_t *out, int max);

/// Saved network (NVS). False if none.
bool wifi_load(char *ssid, size_t ssid_len, char *pass, size_t pass_len);
void wifi_save(const char *ssid, const char *pass);

/// Wait up to timeout_ms for the clock to be set (TLS needs it). True if set.
bool wifi_wait_time(int timeout_ms);

#ifdef __cplusplus
}
#endif

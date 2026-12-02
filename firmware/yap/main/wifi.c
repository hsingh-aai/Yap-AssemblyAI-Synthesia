// Wi-Fi (see wifi.h). Moved out of main.c for the on-watch picker; ideas from Harnoor Singh's Pocket Voice (net.cpp):
// deduplicate the scan and sort strongest-first, and turn the driver's disconnect reason into words a guest can act on.

#include "wifi.h"

#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "nvs.h"

static const char *TAG = "wifi";
#define BIT_UP BIT0
static const int64_t JOIN_TIMEOUT_US = 15 * 1000000LL;

static EventGroupHandle_t ev;
static esp_netif_t *sta;
static volatile bool retry_ok = false;  // reconnect on disconnect (off while scanning or after giving up)
static volatile int last_reason = 0;
static int64_t join_start_us = 0;
static bool joining = false, sntp_started = false;

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        xEventGroupClearBits(ev, BIT_UP);
        // Only real failures count: our own disconnects (giving up, switching network) would overwrite the reason.
        if (retry_ok && d->reason != WIFI_REASON_ASSOC_LEAVE) last_reason = d->reason;
        ESP_LOGW(TAG, "WIFI disconnected (reason %d)%s", d->reason, retry_ok ? ", retrying" : "");
        if (retry_ok) esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "WIFI up, IP " IPSTR, IP2STR(&e->ip_info.ip));
        last_reason = 0;
        xEventGroupSetBits(ev, BIT_UP);
    }
}

void wifi_init(void)
{
    ev = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    sta = esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);  // power save adds latency
}

void wifi_join(const char *ssid, const char *pass)
{
    retry_ok = false;
    esp_wifi_disconnect();
    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, pass ? pass : "", sizeof(wc.sta.password));
    if (!pass || !pass[0]) wc.sta.threshold.authmode = WIFI_AUTH_OPEN;
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    last_reason = 0;
    joining = true;
    join_start_us = esp_timer_get_time();
    retry_ok = true;
    esp_wifi_connect();
    ESP_LOGI(TAG, "WIFI joining '%s'", ssid);
}

int wifi_join_poll(void)
{
    if (xEventGroupGetBits(ev) & BIT_UP) {
        joining = false;
        if (!sntp_started) {  // TLS (LiveKit, AssemblyAI) needs the right time
            esp_sntp_config_t c = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
                2, ESP_SNTP_SERVER_LIST("time.google.com", "pool.ntp.org"));
            esp_netif_sntp_init(&c);
            sntp_started = true;
        }
        return 1;
    }
    if (joining && esp_timer_get_time() - join_start_us > JOIN_TIMEOUT_US) {
        joining = false;
        retry_ok = false;  // stop hammering a network that won't have us (and let scans run)
        esp_wifi_disconnect();
        ESP_LOGW(TAG, "WIFI join gave up: %s (reason %d)", wifi_why(), last_reason);
        return -1;
    }
    return joining ? 0 : -1;
}

const char *wifi_why(void)
{
    switch (last_reason) {
    case 0: return "no answer";
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD: return "out of range";
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "wrong password";
    case WIFI_REASON_ASSOC_FAIL: return "the router said no";
    default: return "couldn't connect";
    }
}

bool wifi_up(void) { return ev && (xEventGroupGetBits(ev) & BIT_UP); }

bool wifi_current(char *ssid, size_t ssid_len, int *rssi, char *ip, size_t ip_len)
{
    wifi_ap_record_t ap;
    if (!wifi_up() || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return false;
    if (ssid) strlcpy(ssid, (const char *)ap.ssid, ssid_len);
    if (rssi) *rssi = ap.rssi;
    esp_netif_ip_info_t info;
    if (ip && sta && esp_netif_get_ip_info(sta, &info) == ESP_OK) snprintf(ip, ip_len, IPSTR, IP2STR(&info.ip));
    return true;
}

int wifi_scan(wifi_net_t *out, int max)
{
    // A scan can't run while the driver is busy retrying a join: pause retries when not connected.
    bool was_up = wifi_up();
    if (!was_up) {
        retry_ok = false;
        joining = false;
        esp_wifi_disconnect();
    }
    static wifi_ap_record_t recs[40];
    uint16_t n = 0;
    if (esp_wifi_scan_start(NULL, true) == ESP_OK) {
        n = sizeof recs / sizeof recs[0];
        esp_wifi_scan_get_ap_records(&n, recs);
    } else {
        ESP_LOGW(TAG, "WIFI scan failed to start");
    }
    int count = 0;
    for (int i = 0; i < n; i++) {
        const char *name = (const char *)recs[i].ssid;
        if (!name[0]) continue;  // hidden
        int j = 0;
        while (j < count && strcmp(out[j].ssid, name) != 0) j++;
        if (j < count) {  // a mesh answers once per node: keep the strongest
            if (recs[i].rssi > out[j].rssi) out[j].rssi = recs[i].rssi;
            continue;
        }
        if (count >= max) continue;
        strlcpy(out[count].ssid, name, sizeof out[count].ssid);
        out[count].rssi = recs[i].rssi;
        out[count].secure = recs[i].authmode != WIFI_AUTH_OPEN;
        count++;
    }
    for (int i = 1; i < count; i++) {  // strongest first
        wifi_net_t t = out[i];
        int j = i - 1;
        while (j >= 0 && out[j].rssi < t.rssi) { out[j + 1] = out[j]; j--; }
        out[j + 1] = t;
    }
    ESP_LOGI(TAG, "WIFI scan %u heard, %d distinct", n, count);
    return count;
}

bool wifi_load(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    nvs_handle_t h;
    if (nvs_open("watch", NVS_READONLY, &h) != ESP_OK) return false;
    size_t n = ssid_len;
    bool ok = nvs_get_str(h, "ssid", ssid, &n) == ESP_OK && ssid[0];
    n = pass_len;
    if (ok && nvs_get_str(h, "pass", pass, &n) != ESP_OK) pass[0] = 0;
    nvs_close(h);
    return ok;
}

void wifi_save(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open("watch", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "ssid", ssid);
    nvs_set_str(h, "pass", pass ? pass : "");
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "WIFI saved '%s'", ssid);
}

bool wifi_wait_time(int timeout_ms)
{
    return sntp_started && esp_netif_sntp_sync_wait(pdMS_TO_TICKS(timeout_ms)) == ESP_OK;
}

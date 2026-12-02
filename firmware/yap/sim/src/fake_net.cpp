// Scripted Wi-Fi (wifi.h, plus the esp_wifi / esp_netif getters mode_info.c reads). The networks around are in
// sim/src/script.cpp; joining checks the password against that table. The saved network lives in the fake NVS,
// under the same keys wifi.c uses.

#include <string.h>

#include <mutex>
#include <string>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "wifi.h"

#include "script.h"
#include "sim.h"

static const char *TAG = "sim_wifi";

static std::mutex mtx;
static struct {
    bool up, joining;
    std::string ssid, join_ssid;
    int8_t rssi;
    int64_t join_t;
    int outcome;          // the join's result once its time is up: 1, or -1 with why
    const char *why;
} w = { false, false, "", "", 0, 0, 0, "no answer" };

static const sim_network_t *find(const char *ssid)
{
    for (int i = 0; i < sim_network_count; i++)
        if (strcmp(sim_networks[i].ssid, ssid) == 0) return &sim_networks[i];
    return nullptr;
}

extern "C" {
void wifi_init(void) {}

void wifi_join(const char *ssid, const char *pass)
{
    std::lock_guard<std::mutex> lk(mtx);
    const sim_network_t *n = find(ssid);
    w.up = false;
    w.joining = true;
    w.join_ssid = ssid;
    w.join_t = esp_timer_get_time();
    w.outcome = 1;
    if (!n || n->out_of_range || sim_should_fail(sim_knobs.wifi)) {
        w.outcome = -1;
        w.why = "out of range";
    } else if (n->password && strcmp(n->password, pass ? pass : "") != 0) {
        w.outcome = -1;
        w.why = "wrong password";
    }
    if (n) w.rssi = n->rssi;
    ESP_LOGI(TAG, "WIFI joining '%s' (scripted: %s)", ssid, w.outcome > 0 ? "joins" : w.why);
}

int wifi_join_poll(void)
{
    std::lock_guard<std::mutex> lk(mtx);
    if (w.joining) {
        if (esp_timer_get_time() - w.join_t < SIM_WIFI_JOIN_MS * 1000LL) return 0;
        w.joining = false;
        w.up = w.outcome > 0;
        if (w.up) w.ssid = w.join_ssid;
        return w.outcome;
    }
    return w.up ? 1 : -1;
}

const char *wifi_why(void) { return w.why; }
bool wifi_up(void) { return w.up; }

bool wifi_current(char *ssid, size_t ssid_len, int *rssi, char *ip, size_t ip_len)
{
    std::lock_guard<std::mutex> lk(mtx);
    if (!w.up) return false;
    if (ssid) strlcpy(ssid, w.ssid.c_str(), ssid_len);
    if (rssi) *rssi = w.rssi;
    if (ip) strlcpy(ip, "192.168.1.42", ip_len);
    return true;
}

int wifi_scan(wifi_net_t *out, int max)
{
    vTaskDelay(pdMS_TO_TICKS(SIM_WIFI_SCAN_MS));  // the real scan blocks too
    ESP_LOGI(TAG, "WIFI scan done");
    int n = 0;
    for (int i = 0; i < sim_network_count && n < max; i++, n++) {
        strlcpy(out[n].ssid, sim_networks[i].ssid, sizeof out[n].ssid);
        out[n].rssi = sim_networks[i].rssi;
        out[n].secure = sim_networks[i].password != nullptr;
    }
    return n;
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
    vTaskDelay(pdMS_TO_TICKS(timeout_ms < 600 ? timeout_ms : 600));
    return true;
}

esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap)
{
    std::lock_guard<std::mutex> lk(mtx);
    if (!w.up) return ESP_FAIL;
    memset(ap, 0, sizeof *ap);
    strlcpy((char *)ap->ssid, w.ssid.c_str(), sizeof ap->ssid);
    ap->rssi = w.rssi;
    return ESP_OK;
}

esp_netif_t *esp_netif_get_handle_from_ifkey(const char *if_key)
{
    static int dummy;
    return strcmp(if_key, "WIFI_STA_DEF") == 0 ? (esp_netif_t *)&dummy : nullptr;
}

esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *ip_info)
{
    if (!netif) return ESP_FAIL;
    ip_info->ip.addr = 192u | 168u << 8 | 1u << 16 | 42u << 24;
    ip_info->netmask.addr = 0x00FFFFFFu;
    ip_info->gw.addr = 192u | 168u << 8 | 1u << 16 | 1u << 24;
    return ESP_OK;
}
}

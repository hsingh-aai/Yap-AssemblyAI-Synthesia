// Status and Log modes: what the watch knows about itself, readable without a laptop.

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"

#include "app.h"
#include "input.h"
#include "ui.h"

static int64_t last_draw_us;

static void draw_status(void)
{
    char buf[512];
    char wifi[64] = "not connected", ip[24] = "-", passes[32] = "-";
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        snprintf(wifi, sizeof wifi, "%.32s  %d dBm", (const char *)ap.ssid, ap.rssi);
        esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        esp_netif_ip_info_t info;
        if (n && esp_netif_get_ip_info(n, &info) == ESP_OK) snprintf(ip, sizeof ip, IPSTR, IP2STR(&info.ip));
    }
    nvs_handle_t h;
    if (nvs_open("watch", NVS_READONLY, &h) == ESP_OK) {
        uint32_t n = 0, next = 0;
        if (nvs_get_u32(h, "tok_n", &n) == ESP_OK) {
            nvs_get_u32(h, "tok_next", &next);
            snprintf(passes, sizeof passes, "%u of %u left", (unsigned)(next < n ? n - next : 0), (unsigned)n);
        }
        nvs_close(h);
    }
    snprintf(buf, sizeof buf,
             "Wi-Fi: %s\nIP: %s\nRoom passes: %s\nMemory: %u KB internal (lowest %u), %u KB PSRAM\nTouch: %s\nUp: %u min",
             wifi, ip, passes, (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024), input_touch_chip(),
             (unsigned)(esp_timer_get_time() / 60000000));
    ui_clear();
    ui_caption("STATUS");
    ui_text(buf, ui_cy() - 150, UI_PAPER, 1);
    app_present();
    last_draw_us = esp_timer_get_time();
}

static void status_event(const app_event_t *ev)
{
    if (ev->kind == APP_POKE) draw_status();
}

static void status_tick(void)
{
    if (esp_timer_get_time() - last_draw_us > 2000000) draw_status();  // refresh every 2 s
}

const app_mode_t mode_status = { "Status", "Wi-Fi, memory, room passes", draw_status, NULL, status_event, status_tick };

static void draw_log(void)
{
    ui_clear();
    ui_caption("LOG");
    ui_draw_log();
    app_present();
    last_draw_us = esp_timer_get_time();
}

static void log_event(const app_event_t *ev)
{
    if (ev->kind == APP_POKE) draw_log();
}

static void log_tick(void)
{
    if (esp_timer_get_time() - last_draw_us > 2000000) draw_log();
}

const app_mode_t mode_log = { "Log", "what just happened", draw_log, NULL, log_event, log_tick };

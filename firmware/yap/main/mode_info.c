// Status and Log modes: what the watch knows about itself, readable without a laptop.

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"

#include "app.h"
#include "board.h"
#include "input.h"
#include "ui.h"

static int64_t last_draw_us;

// The battery, short: "77%", "77% +USB"; "" if the power chip didn't answer or there's no cell.
static void battery_text(char *out, size_t len)
{
    int mv, pct;
    bool usb;
    out[0] = 0;
    if (!board_battery(&mv, &pct, &usb)) return;
    if (mv < 2500) {
        if (usb) snprintf(out, len, "USB");
        return;
    }
    snprintf(out, len, "%d%%%s", pct, usb ? " +USB" : "");
}

// Room passes left, or -1 when the watch has none provisioned.
static int passes_left(int *total)
{
    int left = -1;
    nvs_handle_t h;
    if (nvs_open("watch", NVS_READONLY, &h) == ESP_OK) {
        uint32_t n = 0, next = 0;
        if (nvs_get_u32(h, "tok_n", &n) == ESP_OK) {
            nvs_get_u32(h, "tok_next", &next);
            left = (int)(next < n ? n - next : 0);
            *total = (int)n;
        }
        nvs_close(h);
    }
    return left;
}

// Keenan's Status screen (Figma 1620:7): "Online" big, the network under it, then three stats.
static void draw_status(void)
{
    char sub[64], up[16], ram[16], psram[16];
    wifi_ap_record_t ap;
    const bool online = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    if (online) snprintf(sub, sizeof sub, "%.32s / %d dBm", (const char *)ap.ssid, ap.rssi);
    else snprintf(sub, sizeof sub, "no Wi-Fi");
    const unsigned mins = (unsigned)(esp_timer_get_time() / 60000000);
    if (mins < 100) snprintf(up, sizeof up, "%u min", mins);
    else snprintf(up, sizeof up, "%u.%u h", mins / 60, mins % 60 / 6);
    snprintf(ram, sizeof ram, "%u KB", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    const unsigned ps = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    snprintf(psram, sizeof psram, "%u.%u MB", ps / 1024, ps % 1024 * 10 / 1024);

    ui_clear();
    ui_caption("STATUS");
    ui_draw_text(UF_SERIF_BOOK_65, online ? "Online" : "Offline", ui_cx(), ui_fig(87.4f), UI_PAPER, UI_CENTER, 0);
    ui_draw_text(UF_MONO_15, sub, ui_cx(), ui_fig(113.6f), UI_N400, UI_CENTER, 0);
    // Columns 18 px apart, each as wide as its value or label, the row centred.
    const char *vals[3] = { up, ram, psram }, *labels[3] = { "UP", "RAM", "PSRAM" };
    const float track = 0.56f * 466.0f / 244.0f;
    int w[3], total = 2 * ui_figs(18);
    for (int i = 0; i < 3; i++) {
        const int wv = ui_text_width(UF_SERIF_25, vals[i], 0), wl = ui_text_width(UF_MONO_13, labels[i], track);
        w[i] = wv > wl ? wv : wl;
        total += w[i];
    }
    int x = ui_cx() - total / 2;
    for (int i = 0; i < 3; i++) {
        ui_draw_text(UF_SERIF_25, vals[i], x + w[i] / 2, ui_fig(150.2f), UI_PAPER, UI_CENTER, 0);
        ui_draw_text(UF_MONO_13, labels[i], x + w[i] / 2, ui_fig(164.2f), UI_N400, UI_CENTER, track);
        x += w[i] + ui_figs(18);
    }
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

const app_mode_t mode_status = { "Status", "Wi-Fi and memory", draw_status, NULL, status_event, status_tick };

// A colour faded toward the disc (Keenan's rows step from 30% to 90% opacity).
static uint32_t fade(uint32_t c, float a)
{
    const uint32_t bg = UI_INK;
    uint32_t out = 0;
    for (int sh = 0; sh <= 16; sh += 8) {
        const float v = ((bg >> sh) & 0xFF) + ((((c >> sh) & 0xFF)) - (float)((bg >> sh) & 0xFF)) * a;
        out |= (uint32_t)(v + 0.5f) << sh;
    }
    return out;
}

// Keenan's Log screen (Figma 1620:9): a summary line, then the newest events on a timeline, older ones fading. The
// battery and room passes ride on a second summary line above his.
static void draw_log(void)
{
    enum { ROWS = 8 };
    char lines[ROWS][52], top[64], sum[80], bat[16];
    const int n = ui_log_lines(lines, ROWS);
    battery_text(bat, sizeof bat);
    int total = 0;
    const int left = passes_left(&total);
    char passes[24] = "";
    if (left >= 0) snprintf(passes, sizeof passes, "PASSES %d OF %d", left, total);
    snprintf(top, sizeof top, "%s%s%s%s", bat[0] ? "BAT " : "", bat, bat[0] && passes[0] ? "  " : "", passes);
    snprintf(sum, sizeof sum, "%s  INT %uK  MIN %uK  PSRAM %uK", input_touch_chip(),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    ui_clear();
    ui_caption("LOG");
    ui_draw_text(UF_MONO_12, top, ui_cx(), ui_fig(36), UI_N400, UI_CENTER, 0);
    ui_draw_text(UF_MONO_12, sum, ui_cx(), ui_fig(47.9f), UI_N400, UI_CENTER, 0);
    if (n > 1) ui_fill_rect(ui_fig(51), ui_fig(75 + 14 * (ROWS - n)), 2, ui_figs(14 * (n - 1)), UI_B400);  // the spine
    for (int i = 0; i < n; i++) {
        const int row = ROWS - n + i, y = ui_fig(75 + 14 * row);
        const bool newest = i == n - 1;
        const float a = newest ? 1.0f : 0.3f + 0.1f * (row < 7 ? row : 6);
        char *text = lines[i], *val = strchr(text, '\t');
        if (val) *val++ = 0;
        ui_fill_circle(ui_fig(51.5f), y, ui_figs(newest ? 3.0f : 2.0f), newest ? UI_PAPER : fade(UI_N400, a));
        const int vw = val ? ui_text_width(UF_MONO_17, val, 0) : 0;
        if (val) ui_draw_text(UF_MONO_17, val, ui_fig(196), y, fade(UI_N400, a), UI_RIGHT, 0);
        // The text: the 9 px size if it fits, else smaller, else cut.
        const int room = ui_fig(196) - ui_fig(63) - (val ? vw + ui_figs(8) : 0);
        ui_font_t f = UF_MONO_17;
        if (ui_text_width(f, text, 0) > room) f = UF_MONO_15;
        if (ui_text_width(f, text, 0) > room) f = UF_MONO_13;
        size_t len = strlen(text);
        bool cut = false;
        while (len > 2 && ui_text_width(f, text, 0) > room) { text[--len] = 0; cut = true; }
        if (cut && len > 2) { text[len - 2] = '.'; text[len - 1] = '.'; }
        ui_draw_text(f, text, ui_fig(63), y, newest ? UI_PAPER : fade(UI_N100, a), UI_LEFT, 0);
    }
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

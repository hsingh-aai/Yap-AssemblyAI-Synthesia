// Wi-Fi mode: see the current network, or pick one from a scan and type its password on the watch.
//
//   STATUS --tap--> scan --> LIST --tap a row--> KEYBOARD (secured) --done--> JOINING --> RESULT
//                                \--open network-------------------------------/
// On the list, blue pages (or goes back) and yellow rescans. A failed join says why ("wrong password", "out of range")
// and keeps the network that was saved before; a successful one replaces it in NVS.

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "app.h"
#include "keyboard.h"
#include "ui.h"
#include "ui_canvas.hpp"
#include "wifi.h"

static const char *TAG = "wifi_mode";

static enum { ST_STATUS, ST_LIST, ST_KEYBOARD, ST_JOINING, ST_RESULT } st;
static wifi_net_t nets[24];
static int net_count = 0, page = 0, chosen = -1;
static char pass_try[64];
static bool joined_ok;
static int64_t join_draw_us;

static const int ROWS = 6, ROW_H = 38, ROW_DY0 = -112;

static void draw_status(void)
{
    char ssid[33], ip[24], line[64];
    int rssi = 0;
    ui_clear();
    ui_caption("WI-FI");
    if (wifi_current(ssid, sizeof ssid, &rssi, ip, sizeof ip)) {
        ui_title(ssid, UI_PAPER);
        snprintf(line, sizeof line, "%s   %d dBm", ip, rssi);
        ui_status(line, UI_MUTED);
    } else {
        ui_title("Not connected", UI_PAPER);
        ui_status(wifi_why(), UI_MUTED);
    }
    ui_hint("tap to pick a network", UI_ACCENT);
    app_present();
}

static void bars(M5Canvas *cv, int x, int cy, int rssi)
{
    int n = rssi >= -55 ? 4 : rssi >= -65 ? 3 : rssi >= -75 ? 2 : 1;
    for (int i = 0; i < 4; i++) {
        int h = 5 + i * 4;
        cv->fillRect(x + i * 6, cy + 10 - h, 4, h, i < n ? UI_PAPER : UI_ACCENT2);
    }
}

static void lock(M5Canvas *cv, int x, int cy)
{
    cv->fillRect(x, cy - 2, 10, 8, UI_MUTED);
    cv->drawRoundRect(x + 2, cy - 8, 6, 9, 3, UI_MUTED);
}

static void draw_list(void)
{
    M5Canvas *cv = ui_canvas();
    ui_clear();
    ui_caption("PICK A NETWORK");
    if (net_count == 0) {
        ui_title("No networks", UI_PAPER);
        ui_status("2.4 GHz only", UI_MUTED);
        ui_hint("yellow: scan again", UI_ACCENT);
        ui_present();
        return;
    }
    const int pages = (net_count + ROWS - 1) / ROWS;
    for (int i = 0; i < ROWS; i++) {
        int idx = page * ROWS + i;
        if (idx >= net_count) break;
        int dy = ROW_DY0 + i * ROW_H;
        int edge = (dy < 0 ? -dy : dy) + ROW_H / 2;
        float half = ui_chord_half(edge, 22);
        int x0 = ui_cx() - (int)half, x1 = ui_cx() + (int)half, y = ui_cy() + dy;
        cv->fillRoundRect(x0, y - ROW_H / 2 + 3, x1 - x0, ROW_H - 6, 8, 0x22212Cu);
        bars(cv, x1 - 32, y, nets[idx].rssi);
        if (nets[idx].secure) lock(cv, x1 - 50, y);
        // Name, shrunk then cut to fit what's left of the row.
        cv->setFont(&fonts::FreeSans12pt7b);
        cv->setTextDatum(middle_left);
        cv->setTextColor(UI_PAPER);
        int avail = (x1 - 58) - (x0 + 12);
        cv->setTextSize(1.0f);
        if (cv->textWidth(nets[idx].ssid) > avail) cv->setTextSize(0.8f);
        char name[36];
        strlcpy(name, nets[idx].ssid, sizeof name);
        size_t n = strlen(name);
        while (n > 1 && cv->textWidth(name) > avail) name[--n] = 0;
        cv->drawString(name, x0 + 12, y);
        cv->setTextSize(1.0f);
    }
    char foot[48];
    if (pages > 1) snprintf(foot, sizeof foot, "page %d of %d   blue: more", page + 1, pages);
    else snprintf(foot, sizeof foot, "blue: back");
    cv->setFont(&fonts::FreeSans9pt7b);
    cv->setTextDatum(middle_center);
    cv->setTextColor(UI_MUTED);
    cv->drawString(foot, ui_cx(), ui_cy() + 120);
    cv->drawString("tap a network   yellow: rescan", ui_cx(), ui_cy() + 146);
    ui_present();
}

static void scan(void)
{
    ui_clear();
    ui_caption("WI-FI");
    ui_title("Scanning", UI_PAPER);
    ui_status("a few seconds", UI_MUTED);
    ui_present();
    net_count = wifi_scan(nets, sizeof nets / sizeof nets[0]);
    page = 0;
    ui_log("wifi: %d networks", net_count);
    st = ST_LIST;
    app_set_modal(true);
    draw_list();
}

static void start_join(const char *pass)
{
    strlcpy(pass_try, pass ? pass : "", sizeof pass_try);
    st = ST_JOINING;
    app_set_modal(true);
    ui_clear();
    ui_caption("WI-FI");
    ui_title("Joining", UI_PAPER);
    ui_status(nets[chosen].ssid, UI_MUTED);
    ui_hint("up to 15 s", UI_MUTED);
    ui_present();
    join_draw_us = esp_timer_get_time();
    wifi_join(nets[chosen].ssid, pass_try);
}

static void choose(int idx, const char *prefill)
{
    chosen = idx;
    if (!nets[idx].secure) {
        start_join("");
        return;
    }
    // Pre-fill the saved password if this is the saved network (re-joining after a drop).
    char sssid[33] = "", spass[65] = "";
    wifi_load(sssid, sizeof sssid, spass, sizeof spass);
    char prompt[48];
    snprintf(prompt, sizeof prompt, "password for %.28s", nets[idx].ssid);
    kb_begin("WI-FI", prompt, prefill ? prefill : (strcmp(sssid, nets[idx].ssid) == 0 ? spass : ""));
    st = ST_KEYBOARD;
    app_set_modal(true);
    kb_draw();
}

static void show_result(bool ok)
{
    joined_ok = ok;
    st = ST_RESULT;
    app_set_modal(true);
    ui_clear();
    ui_caption("WI-FI");
    if (ok) {
        wifi_save(nets[chosen].ssid, pass_try);
        char ip[24] = "", line[48];
        wifi_current(NULL, 0, NULL, ip, sizeof ip);
        ui_title("Connected", UI_LIVE);
        snprintf(line, sizeof line, "%.24s  %s", nets[chosen].ssid, ip);
        ui_status(line, UI_MUTED);
        ui_hint("tap to continue", UI_ACCENT);
        ui_log("wifi: joined '%s'", nets[chosen].ssid);
    } else {
        const char *why = wifi_why();
        char title[32];
        snprintf(title, sizeof title, "%c%s", why[0] >= 'a' && why[0] <= 'z' ? why[0] - 32 : why[0], why + 1);
        ui_title(title, UI_ERROR);
        ui_status(nets[chosen].ssid, UI_MUTED);
        ui_hint("tap to try again", UI_ACCENT);
        ui_log("wifi: '%s' failed: %s", nets[chosen].ssid, why);
        // Go back to the network that was saved before, so a typo doesn't leave the watch offline.
        char sssid[33], spass[65];
        if (wifi_load(sssid, sizeof sssid, spass, sizeof spass) && strcmp(sssid, nets[chosen].ssid) != 0)
            wifi_join(sssid, spass);
    }
    ui_present();
}

static void enter(void)
{
    st = ST_STATUS;
    draw_status();
}

static void event(const app_event_t *ev)
{
    switch (st) {
    case ST_STATUS:
        if (ev->kind == APP_POKE) scan();
        break;
    case ST_LIST:
        if (ev->kind == IN_B_UP) {
            int pages = (net_count + ROWS - 1) / ROWS;
            if (pages > 1) { page = (page + 1) % pages; draw_list(); }
            else { st = ST_STATUS; app_set_modal(false); draw_status(); }
        } else if (ev->kind == APP_POKE && ev->x < 0) {
            scan();  // yellow: rescan
        } else if (ev->kind == IN_TAP) {
            int i = (ev->y - (ui_cy() + ROW_DY0 - ROW_H / 2)) / ROW_H;
            int idx = page * ROWS + i;
            if (ev->y >= ui_cy() + ROW_DY0 - ROW_H / 2 && i >= 0 && i < ROWS && idx < net_count) choose(idx, NULL);
        }
        break;
    case ST_KEYBOARD: {
        kb_result_t r = kb_event(ev);
        if (r == KB_DONE) start_join(kb_text());
        else if (r == KB_CANCEL) { st = ST_LIST; draw_list(); }
        break;
    }
    case ST_RESULT:
        if (ev->kind == APP_POKE) {
            if (joined_ok) { st = ST_STATUS; app_set_modal(false); draw_status(); }
            else if (nets[chosen].secure) choose(chosen, pass_try);  // back to the keyboard with what was typed
            else { st = ST_LIST; draw_list(); }
        } else if (ev->kind == IN_B_UP) {
            st = ST_STATUS; app_set_modal(false); draw_status();
        }
        break;
    case ST_JOINING:
        break;
    }
}

static void tick(void)
{
    if (st != ST_JOINING) return;
    int r = wifi_join_poll();
    if (r == 0) return;
    ESP_LOGI(TAG, "WIFI join %s after %d ms", r > 0 ? "ok" : "failed",
             (int)((esp_timer_get_time() - join_draw_us) / 1000));
    show_result(r > 0);
}

static void leave(void)
{
    // Leaving mid-join: let it finish in the background (wifi.c gives up after 15 s on its own).
    st = ST_STATUS;
}

extern "C" const app_mode_t mode_wifi = { "Wi-Fi", "pick a network", enter, leave, event, tick };

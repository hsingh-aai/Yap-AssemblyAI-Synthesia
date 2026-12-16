// Wi-Fi mode: see the current network, or pick one from a scan and type its password on the watch.
//
//   STATUS --tap--> scan --> LIST --tap a row--> KEYBOARD (secured) --done--> JOINING --> RESULT
//                                \--open network-------------------------------/
// On the list, blue pages (or goes back) and yellow rescans. A failed join says why ("wrong password", "out of range")
// and keeps the network that was saved before; a successful one replaces it in NVS.

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "app.h"
#include "keyboard.h"
#include "ui.h"
#include "wifi.h"

static const char *TAG = "wifi_mode";

static enum { ST_STATUS, ST_LIST, ST_KEYBOARD, ST_JOINING, ST_RESULT } st;
static wifi_net_t nets[24];
static int net_count = 0, page = 0, chosen = -1;
static char pass_try[64];
static bool joined_ok;
static int64_t join_draw_us;

// Keenan's layout (Figma "YAP Setup Screens", 1620:2), in his 244 px coordinates (ui_fig maps them to the glass).
static const int ROWS = 6;
static const float ROW_Y0 = 48, ROW_PITCH = 22, ROW_H = 19;
static const float ROW_X[ROWS] = { 39, 24, 15, 11, 15, 23 }, ROW_W[ROWS] = { 166, 197, 215, 223, 215, 198 };

// The Wi-Fi glyph: three arcs and a dot around one centre (Figma 54 px icon, strokes 4.5 px, round caps).
static void wifi_icon(float top, uint32_t color)
{
    const float cx = ui_fig(122), cy = ui_fig(top + 47.2f), hw = ui_figs(4.5f) / 2.0f;
    ui_arc(cx, cy, ui_figs(36.0f), 228.6f, 311.4f, hw, color);
    ui_arc(cx, cy, ui_figs(24.7f), 230.1f, 309.9f, hw, color);
    ui_arc(cx, cy, ui_figs(13.5f), 234.5f, 305.5f, hw, color);
    ui_fill_circle(ui_fig(122), ui_fig(top + 45), (int)lroundf(hw), color);
}

// An outlined pill with spaced mono capitals ("TAP TO CHANGE"), its top at fig y.
static void pill_button(const char *label, float top)
{
    const float track = 0.48f * 466.0f / 244.0f;  // Figma letter-spacing 0.48 px
    const int tw = ui_text_width(UF_MONO_15, label, track), w = tw + 2 * ui_figs(15), h = ui_figs(24);
    const int x = ui_cx() - w / 2, y = ui_fig(top);
    ui_outline_rrect(x, y, w, h, h / 2, 2, UI_N400, UI_INK);
    ui_draw_text(UF_MONO_15, label, ui_cx(), y + h / 2, UI_N100, UI_CENTER, track);
}

static void draw_status(void)
{
    char ssid[33], ip[24], l1[40], l2[40], rssi_s[16];
    int rssi = 0;
    ui_clear();
    ui_caption("WI-FI");
    const bool on = wifi_current(ssid, sizeof ssid, &rssi, ip, sizeof ip);
    const char *name = on ? ssid : "Not connected";
    const int lines = ui_wrap2(UF_SERIF_36, name, ui_figs(168), l1, l2, sizeof l1);
    // Icon, name (21 px lines), meta, button: a 159 px block for two lines starting at 34, kept centred for one.
    const float top = lines == 2 ? 34 : 44.5f, name_y = top + 62, meta_y = name_y + 21 * lines + 7;
    wifi_icon(top, on ? 0xDAD7CBu : UI_B400);
    ui_draw_text(UF_SERIF_36, l1, ui_cx(), ui_fig(name_y + 10.5f), UI_PAPER, UI_CENTER, 0);
    if (lines == 2) ui_draw_text(UF_SERIF_36, l2, ui_cx(), ui_fig(name_y + 31.5f), UI_PAPER, UI_CENTER, 0);
    const int my = ui_fig(meta_y + 5.5f);
    if (on) {
        // "192.168.128.61 • -58 dBm"
        snprintf(rssi_s, sizeof rssi_s, "%d dBm", rssi);
        const int gap = ui_figs(7), dot = ui_figs(2.5f);
        const int wa = ui_text_width(UF_MONO_17, ip, 0), wb = ui_text_width(UF_MONO_17, rssi_s, 0);
        int x = ui_cx() - (wa + wb + 2 * gap + dot) / 2;
        ui_draw_text(UF_MONO_17, ip, x, my, UI_N300, UI_LEFT, 0);
        x += wa + gap;
        ui_fill_circle(x + dot / 2, my, dot / 2, UI_RING);
        ui_draw_text(UF_MONO_17, rssi_s, x + dot + gap, my, UI_N300, UI_LEFT, 0);
    } else {
        ui_draw_text(UF_MONO_17, wifi_why(), ui_cx(), my, UI_N300, UI_CENTER, 0);
    }
    pill_button(on ? "TAP TO CHANGE" : "TAP TO PICK", meta_y + 11 + 13);
    ui_hint(on ? "YELLOW: CHANGE   BLUE: NEXT PAGE" : "YELLOW: PICK   BLUE: NEXT PAGE", UI_MUTED);
    app_present();
}

// Figma's lock: a body and a shackle, 8 x 9 px.
static void lock(float x, float y)
{
    ui_fill_rrect(ui_fig(x), ui_fig(y + 4), ui_figs(8), ui_figs(5), ui_figs(1), UI_N300);
    ui_arc(ui_fig(x + 4), ui_fig(y + 3.5f), ui_figs(2.33f), 180, 360, ui_figs(1.35f) / 2.0f, UI_N300);
}

// Four bars (2 px wide, 3/5/7/9 px tall, 3 px apart); the ones above the signal are dark.
static void bars(float x, float y, int rssi)
{
    const int n = rssi >= -55 ? 4 : rssi >= -65 ? 3 : rssi >= -75 ? 2 : 1;
    for (int i = 0; i < 4; i++) {
        const float h = 3 + 2 * i;
        ui_fill_rrect(ui_fig(x + 3 * i), ui_fig(y + 9 - h), ui_figs(2), ui_figs(h), 1, i < n ? UI_N100 : UI_B400);
    }
}

static void draw_list(void)
{
    ui_clear();
    ui_caption("PICK A NETWORK");
    if (net_count == 0) {
        ui_title("No networks", UI_PAPER);
        ui_status("2.4 GHz only", UI_N300);
        ui_hint("YELLOW:SCAN AGAIN", UI_MUTED);
        ui_present();
        return;
    }
    char cur[33] = "";
    wifi_current(cur, sizeof cur, NULL, NULL, 0);
    const int pages = (net_count + ROWS - 1) / ROWS;
    for (int i = 0; i < ROWS; i++) {
        const int idx = page * ROWS + i;
        if (idx >= net_count) break;
        const float y = ROW_Y0 + i * ROW_PITCH, x0 = ROW_X[i], x1 = ROW_X[i] + ROW_W[i];
        const int px = ui_fig(x0), py = ui_fig(y), pw = ui_fig(x1) - px, ph = ui_figs(ROW_H);
        if (cur[0] && strcmp(cur, nets[idx].ssid) == 0) ui_outline_rrect(px, py, pw, ph, ph / 2, 2, UI_N100, UI_B400);
        else ui_fill_rrect(px, py, pw, ph, ph / 2, UI_B400);
        // From the right: 9 px padding, the bars (11), 6 px, the lock (8), 6 px, then the name.
        bars(x1 - 9 - 11, y + 5, nets[idx].rssi);
        float name_end = x1 - 9 - 11 - 6;
        if (nets[idx].secure) { lock(name_end - 8, y + 5); name_end -= 8 + 6; }
        const int avail = ui_fig(name_end) - ui_fig(x0 + 10);
        char name[36];
        strlcpy(name, nets[idx].ssid, sizeof name);
        size_t n = strlen(name);
        bool cut = false;
        while (n > 3 && ui_text_width(UF_SERIF_17, name, 0) > avail) { name[--n] = 0; cut = true; }
        if (cut) { name[n - 2] = '.'; name[n - 1] = '.'; }
        ui_draw_text(UF_SERIF_17, name, ui_fig(x0 + 10), py + ph / 2, UI_PAPER, UI_LEFT, 0);
    }
    char foot[48];
    if (pages > 1) snprintf(foot, sizeof foot, "page %d of %d  /  tap a network", page + 1, pages);
    else snprintf(foot, sizeof foot, "tap a network");
    ui_draw_text(UF_MONO_13, foot, ui_cx(), ui_fig(190), UI_N400, UI_CENTER, 0);
    ui_hint(pages > 1 ? "BLUE:MORE  YELLOW:RESCAN" : "BLUE:BACK  YELLOW:RESCAN", UI_MUTED);
    ui_present();
}

// The row under a tap, or -1.
static int row_at(int x, int y)
{
    for (int i = 0; i < ROWS; i++) {
        const float top = ROW_Y0 + i * ROW_PITCH - (ROW_PITCH - ROW_H) / 2;
        if (y >= ui_fig(top) && y < ui_fig(top + ROW_PITCH) && x >= ui_fig(ROW_X[i] - 4) && x < ui_fig(ROW_X[i] + ROW_W[i] + 4))
            return i;
    }
    return -1;
}

// Keenan's Scanning screen: two quiet rings, a bright sweep along the outer one, and the word.
static void draw_scanning(void)
{
    ui_clear();
    ui_caption("WI-FI");
    const int cx = ui_cx(), cy = ui_cy();
    ui_fill_circle(cx, cy, ui_figs(94), UI_B400);
    ui_fill_circle(cx, cy, ui_figs(94) - 2, UI_INK);
    ui_fill_circle(cx, cy, ui_figs(78), UI_B400);
    ui_fill_circle(cx, cy, ui_figs(78) - 2, UI_INK);
    ui_arc(cx, cy, ui_figs(94) - 1, -90, -36, ui_figs(1.41f) / 2.0f, UI_N100);
    ui_title("Scanning", UI_PAPER);
    ui_status("a few seconds", UI_N300);
}

static void scan(void)
{
    draw_scanning();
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
    ui_status(nets[chosen].ssid, UI_N300);
    ui_hint("UP TO 15 S", UI_MUTED);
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
    // Pre-fill the password if this is one of the saved networks (re-joining, or the office/hotspot ones).
    char spass[65] = "";
    wifi_known_pass(nets[idx].ssid, spass, sizeof spass);
    kb_begin(nets[idx].ssid, prefill ? prefill : spass);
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
        ui_title("Connected", UI_PAPER);
        snprintf(line, sizeof line, "%.24s / %s", nets[chosen].ssid, ip);
        ui_status(line, UI_N300);
        ui_hint("TAP TO CONTINUE", UI_MUTED);
        ui_log("wifi: joined '%s'", nets[chosen].ssid);
    } else {
        const char *why = wifi_why();
        char title[32];
        snprintf(title, sizeof title, "%c%s", why[0] >= 'a' && why[0] <= 'z' ? why[0] - 32 : why[0], why + 1);
        ui_title(title, UI_ERROR);
        ui_status(nets[chosen].ssid, UI_N300);
        ui_hint("TAP TO TRY AGAIN  BLUE:BACK", UI_MUTED);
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
            const int i = row_at(ev->x, ev->y), idx = page * ROWS + i;
            if (i >= 0 && idx < net_count) choose(idx, NULL);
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

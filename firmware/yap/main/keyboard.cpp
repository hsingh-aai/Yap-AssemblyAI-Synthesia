// On-screen keyboard (see keyboard.h), laid out as Keenan drew it (Figma "YAP Setup Screens": Password, Keyboard
// shift / numbers / symbols). Positions are his 244 px coordinates; ui_fig() maps them to the glass.

#include "keyboard.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "ui.h"

// Special keys (printable characters are their own codes).
enum : char { K_SHIFT = 1, K_DEL, K_NUM, K_SYM, K_ABC, K_SPACE, K_DONE };
enum { L_LOWER, L_UPPER, L_NUM, L_SYM, L_COUNT };

struct kb_key { char code; float x, w; };
#define MAXKEYS 11
struct kb_row { int n; kb_key k[MAXKEYS]; };

static const float ROW_Y[4] = { 72, 102, 132, 162 }, KEY_H = 27;
static kb_row layout[L_COUNT][4];
static const int MAXLEN = 63;

static char text[MAXLEN + 1];
static char caption_s[34];
static int layer = L_LOWER;

// A run of single-character keys, w wide and `step` apart from x0.
static void run(kb_row *r, const char *chars, float x0, float step, float w)
{
    for (const char *c = chars; *c && r->n < MAXKEYS; c++, x0 += step) r->k[r->n++] = { *c, x0, w };
}
static void key(kb_row *r, char code, float x, float w)
{
    if (r->n < MAXKEYS) r->k[r->n++] = { code, x, w };
}

static void build_layouts(void)
{
    static bool built;
    if (built) return;
    built = true;
    const char *letters[2][3] = { { "qwertyuiop", "asdfghjkl", "zxcvbnm" }, { "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM" } };
    for (int l = 0; l < 2; l++) {
        kb_row *r = layout[l];
        run(&r[0], letters[l][0], 23, 20, 18);
        run(&r[1], letters[l][1], 33, 20, 18);
        key(&r[2], K_SHIFT, 24, 27);
        run(&r[2], letters[l][2], 53, 20, 18);
        key(&r[2], K_DEL, 193, 27);
        key(&r[3], K_NUM, 41, 40);
    }
    kb_row *n = layout[L_NUM], *s = layout[L_SYM];
    run(&n[0], "1234567890", 23, 20, 18);
    run(&n[1], "-/:;()$&@\"", 23, 20, 18);
    key(&n[2], K_SYM, 26, 30);
    run(&n[2], ".,?!'", 58, 26, 24);
    key(&n[2], K_DEL, 188, 30);
    key(&n[3], K_ABC, 41, 40);
    run(&s[0], "[]{}#%^*+=", 23, 20, 18);
    run(&s[1], "_\\|~<>`.,", 33, 20, 18);
    key(&s[2], K_NUM, 26, 30);
    run(&s[2], "'\"?!/", 58, 26, 24);
    key(&s[2], K_DEL, 188, 30);
    key(&s[3], K_ABC, 41, 40);
    for (int l = 0; l < L_COUNT; l++) {
        key(&layout[l][3], K_SPACE, 83, 74);
        key(&layout[l][3], K_DONE, 159, 44);
    }
}

static const char *label(char k)
{
    static char one[2];
    switch (k) {
    case K_SHIFT: return "shift";
    case K_DEL: return "del";
    case K_NUM: return layer == L_SYM ? "123" : "?123";
    case K_SYM: return "#+=";
    case K_ABC: return "abc";
    case K_SPACE: return "space";
    case K_DONE: return "done";
    default: one[0] = k; one[1] = 0; return one;
    }
}

void kb_begin(const char *caption, const char *initial)
{
    build_layouts();
    strlcpy(caption_s, caption ? caption : "", sizeof caption_s);
    strlcpy(text, initial ? initial : "", sizeof text);
    layer = L_LOWER;
}

const char *kb_text(void) { return text; }

// The field: a pill with a dot per character and a caret. The last character shows in clear (as phones do), so a
// slip on the tiny keys can be seen and deleted.
static void draw_field(void)
{
    const int x = ui_fig(48), y = ui_fig(44), w = ui_figs(148), h = ui_figs(22);
    ui_outline_rrect(x, y, w, h, h / 2, 2, UI_PAPER, UI_INK);
    const int n = (int)strlen(text), cy = y + h / 2, pitch = ui_figs(10), r = ui_figs(2.5f);
    const int fit = 12;  // dots that fit; older ones scroll off the left
    int cx = ui_fig(48 + 16.5f);
    for (int i = n > fit ? n - fit : 0; i < n; i++, cx += pitch) {
        if (i == n - 1) {
            const char ch[2] = { text[i], 0 };
            ui_draw_text(UF_MONO_17, ch, cx, cy, UI_PAPER, UI_CENTER, 0);
        } else {
            ui_fill_circle(cx, cy, r, UI_PAPER);
        }
    }
    const int caret_x = n ? cx - pitch + r + 4 : ui_fig(48 + 14);
    ui_fill_rect(caret_x, cy - ui_figs(6), 2, ui_figs(12), UI_PAPER);
}

void kb_draw(void)
{
    ui_clear();
    ui_caption(caption_s);
    draw_field();
    for (int r = 0; r < 4; r++) {
        const kb_row &row = layout[layer][r];
        for (int i = 0; i < row.n; i++) {
            const kb_key &k = row.k[i];
            const int x = ui_fig(k.x), y = ui_fig(ROW_Y[r]), w = ui_fig(k.x + k.w) - x, h = ui_figs(KEY_H);
            const int rad = ui_figs(6);
            const bool letter = k.code > K_DONE;
            uint32_t ink = UI_N100;
            if (k.code == K_DONE || (k.code == K_SHIFT && layer == L_UPPER)) {
                ui_fill_rrect(x, y, w, h, rad, UI_PAPER);
                ink = UI_INK;
            } else if (letter || k.code == K_SPACE) {
                ui_fill_rrect(x, y, w, h, rad, UI_B400);
            } else {
                ui_outline_rrect(x, y, w, h, rad, 2, UI_RING, UI_INK);
            }
            ui_draw_text(letter ? UF_MONO_21 : UF_MONO_15, label(k.code), x + w / 2, y + h / 2, ink, UI_CENTER, 0);
        }
    }
    ui_hint("YELLOW:DONE  BLUE:BACK", UI_MUTED);
    ui_present();
}

// The key under (x, y), or 0. Each key owns half the gap around it.
static char hit(int x, int y)
{
    for (int r = 0; r < 4; r++) {
        if (y < ui_fig(ROW_Y[r] - 1.5f) || y >= ui_fig(ROW_Y[r] + KEY_H + 1.5f)) continue;
        const kb_row &row = layout[layer][r];
        for (int i = 0; i < row.n; i++) {
            const kb_key &k = row.k[i];
            if (x >= ui_fig(k.x - 1.5f) && x < ui_fig(k.x + k.w + 1.5f)) return k.code;
        }
    }
    return 0;
}

kb_result_t kb_event(const app_event_t *ev)
{
    if (ev->kind == IN_B_UP) return KB_CANCEL;
    if (ev->kind == APP_POKE && ev->x < 0) return KB_DONE;  // a yellow click
    if (ev->kind != IN_TAP) return KB_GOING;
    char k = hit(ev->x, ev->y);
    if (!k) return KB_GOING;
    size_t n = strlen(text);
    switch (k) {
    case K_DONE: return KB_DONE;
    case K_SHIFT: layer = layer == L_UPPER ? L_LOWER : L_UPPER; break;
    case K_NUM: layer = L_NUM; break;
    case K_SYM: layer = L_SYM; break;
    case K_ABC: layer = L_LOWER; break;
    case K_DEL: if (n) text[n - 1] = 0; break;
    case K_SPACE: if (n < (size_t)MAXLEN) { text[n] = ' '; text[n + 1] = 0; } break;
    default:
        if (n < (size_t)MAXLEN) { text[n] = k; text[n + 1] = 0; }
        if (layer == L_UPPER) layer = L_LOWER;  // shift is one-shot, like a phone
        break;
    }
    kb_draw();
    return KB_GOING;
}

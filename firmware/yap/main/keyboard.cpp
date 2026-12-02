// On-screen keyboard (see keyboard.h).

#include "keyboard.h"

#include <string.h>

#include "esp_log.h"
#include "ui.h"
#include "ui_canvas.hpp"

// Special keys inside the row strings.
#define K_SHIFT '\x01'
#define K_DEL   '\x02'
#define K_SYM   '\x03'  // ?123 / abc
#define K_SPACE '\x04'
#define K_DONE  '\x05'

static const char *const LAYERS[3][5] = {
    { "1234567890", "qwertyuiop", "asdfghjkl", "\x01zxcvbnm\x02", "\x03\x04\x05" },
    { "1234567890", "QWERTYUIOP", "ASDFGHJKL", "\x01ZXCVBNM\x02", "\x03\x04\x05" },
    { "1234567890", "!@#$%^&*()", "-_=+[]{}\\|", ";:'\",.<>/?\x02", "\x03`~\x04\x05" },
};
static const int ROW_DY[5] = { -78, -38, 2, 42, 82 };
static const int ROW_H = 36;
static const int FIELD_DY = -128;
static const int MAXLEN = 63;

static char text[MAXLEN + 1];
static char caption_s[24], prompt_s[48];
static int layer = 0;

static float weight(char k)
{
    switch (k) {
    case K_SPACE: return 3.0f;
    case K_SYM: case K_DONE: return 1.6f;
    case K_SHIFT: case K_DEL: return 1.4f;
    default: return 1.0f;
    }
}

static const char *label(char k)
{
    static char one[2];
    switch (k) {
    case K_SHIFT: return layer == 1 ? "ABC" : "abc";
    case K_DEL: return "del";
    case K_SYM: return layer == 2 ? "abc" : "?123";
    case K_SPACE: return "space";
    case K_DONE: return "done";
    default: one[0] = k; one[1] = 0; return one;
    }
}

// Row r spans [x0, x0 + w) and its keys share w by weight.
static void row_span(int r, float *x0, float *w)
{
    const int dy = ROW_DY[r];
    const int edge = (dy < 0 ? -dy : dy) + ROW_H / 2;  // the narrower edge of the row
    float half = ui_chord_half(edge, 10);
    *x0 = ui_cx() - half;
    *w = 2 * half;
}

void kb_begin(const char *caption, const char *prompt, const char *initial)
{
    strlcpy(caption_s, caption ? caption : "", sizeof caption_s);
    strlcpy(prompt_s, prompt ? prompt : "", sizeof prompt_s);
    strlcpy(text, initial ? initial : "", sizeof text);
    layer = 0;
}

const char *kb_text(void) { return text; }

void kb_draw(void)
{
    M5Canvas *cv = ui_canvas();
    ui_clear();
    ui_caption(caption_s);
    // Prompt and the text field (shown in clear: only the holder can read it, and a password you can't check gets
    // retyped three times).
    cv->setFont(&fonts::FreeSans9pt7b);
    cv->setTextDatum(middle_center);
    cv->setTextColor(UI_MUTED);
    cv->setTextSize(1.0f);
    cv->drawString(prompt_s, ui_cx(), ui_cy() + FIELD_DY - 30);
    float fh = ui_chord_half(-FIELD_DY + 16, 18);
    int fx = ui_cx() - (int)fh, fw = (int)(2 * fh), fy = ui_cy() + FIELD_DY - 16;
    cv->drawRoundRect(fx, fy, fw, 32, 8, UI_ACCENT2);
    cv->setFont(&fonts::FreeSans12pt7b);
    cv->setTextColor(UI_PAPER);
    // Show the end of the text if it's wider than the field.
    const char *shown = text;
    while (*shown && cv->textWidth(shown) > fw - 24) shown++;
    char withcaret[MAXLEN + 2];
    snprintf(withcaret, sizeof withcaret, "%s_", shown);
    cv->setTextDatum(middle_center);
    cv->drawString(withcaret, ui_cx(), ui_cy() + FIELD_DY);

    for (int r = 0; r < 5; r++) {
        const char *row = LAYERS[layer][r];
        float x0, w, total = 0;
        row_span(r, &x0, &w);
        for (const char *k = row; *k; k++) total += weight(*k);
        float x = x0;
        for (const char *k = row; *k; k++) {
            float kw = w * weight(*k) / total;
            int bx = (int)x + 2, by = ui_cy() + ROW_DY[r] - ROW_H / 2 + 2, bw = (int)kw - 4, bh = ROW_H - 4;
            bool special = (unsigned char)*k < 0x20;
            bool active = (*k == K_SHIFT && layer == 1);
            cv->fillRoundRect(bx, by, bw, bh, 7, active ? UI_ACCENT : (special ? 0x2B2A3Au : 0x22212Cu));
            cv->setFont(special ? &fonts::FreeSans9pt7b : &fonts::FreeSans12pt7b);
            cv->setTextColor(*k == K_DONE ? UI_ACCENT : UI_PAPER);
            cv->setTextDatum(middle_center);
            cv->drawString(label(*k), bx + bw / 2, by + bh / 2);
            x += kw;
        }
    }
    cv->setFont(&fonts::FreeSans9pt7b);
    cv->setTextColor(UI_MUTED);
    cv->drawString("yellow: done   blue: back", ui_cx(), ui_cy() + 132);
    ui_present();
}

// The key under (x, y), or 0.
static char hit(int x, int y)
{
    for (int r = 0; r < 5; r++) {
        int cy = ui_cy() + ROW_DY[r];
        if (y < cy - ROW_H / 2 || y >= cy + ROW_H / 2) continue;
        const char *row = LAYERS[layer][r];
        float x0, w, total = 0;
        row_span(r, &x0, &w);
        for (const char *k = row; *k; k++) total += weight(*k);
        float kx = x0;
        for (const char *k = row; *k; k++) {
            float kw = w * weight(*k) / total;
            if (x >= kx && x < kx + kw) return *k;
            kx += kw;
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
    case K_SHIFT: layer = layer == 1 ? 0 : 1; break;
    case K_SYM: layer = layer == 2 ? 0 : 2; break;
    case K_DEL: if (n) text[n - 1] = 0; break;
    case K_SPACE: if (n < MAXLEN) { text[n] = ' '; text[n + 1] = 0; } break;
    default:
        if (n < MAXLEN) { text[n] = k; text[n + 1] = 0; }
        if (layer == 1) layer = 0;  // shift is one-shot, like a phone
        break;
    }
    kb_draw();
    return KB_GOING;
}

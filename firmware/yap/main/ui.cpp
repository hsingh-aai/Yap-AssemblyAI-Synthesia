// Round-screen UI: a PSRAM canvas, text fitted to the circle, and a small log ring.
//
// The ideas come from Harnoor Singh's Pocket Voice firmware (AssemblyAI), written fresh for ESP-IDF + M5GFX:
// on a round face every line must fit the chord of the circle at its own height, not the full width.

#include "ui.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "keenan_fonts.h"
#include "video.h"
#include "video_lcd.hpp"
// M5GFX (via video_lcd.hpp) before JPEGDEC: see video.cpp.
#include "JPEGDEC.h"
#include <new>

static const char *TAG = "ui";

static const int SIDE = 468;        // panel
static const int GLASS_R = 233;     // visible circle (466 px)
static M5Canvas *cv;
// The canvas lives in PSRAM, which the panel's SPI DMA can't read reliably (the first build showed only a sliver of
// colour). So ui_present() copies it through two small internal-RAM bands. It borrows video.cpp's (idle while the UI
// draws) rather than allocating its own: the echo canceller needs that internal RAM when a room connects.
static int PBAND = 6;  // rows per band (even), set from the borrowed band size
static uint16_t *pband[2];
static size_t pband_bytes;

int ui_cx(void) { return SIDE / 2; }
int ui_cy(void) { return SIDE / 2; }
int ui_radius(void) { return GLASS_R; }

// Half the width of the circle at dy from the centre, with a margin.
static float chord_half(int dy, int margin)
{
    float r = GLASS_R - margin;
    if (fabsf((float)dy) >= r) return 0;
    return sqrtf(r * r - (float)dy * dy);
}

float ui_chord_half(int dy, int margin) { return chord_half(dy, margin); }

// Text keeps this far in from the glass edge: clear of the ring (its inner edge is 15 px in) with room to breathe.
static const int TEXT_MARGIN = 32;
M5Canvas *ui_canvas(void) { return cv; }

// Keenan's typefaces (tools/keenan_fonts.py), loaded on first use: M5GFX reads the glyphs straight from flash.
static const uint8_t *const KFONT_DATA[UF_COUNT] = {
    kf_serif_md_17, kf_serif_md_25, kf_serif_md_36, kf_serif_md_48, kf_serif_md_53, kf_serif_bk_65,
    kf_mono_md_12, kf_mono_md_13, kf_mono_md_15, kf_mono_md_17, kf_mono_md_21,
};
static const size_t KFONT_LEN[UF_COUNT] = {
    sizeof kf_serif_md_17, sizeof kf_serif_md_25, sizeof kf_serif_md_36, sizeof kf_serif_md_48, sizeof kf_serif_md_53,
    sizeof kf_serif_bk_65, sizeof kf_mono_md_12, sizeof kf_mono_md_13, sizeof kf_mono_md_15, sizeof kf_mono_md_17,
    sizeof kf_mono_md_21,
};

static const lgfx::IFont *kfont(ui_font_t f)
{
    static lgfx::VLWfont *loaded[UF_COUNT];
    if ((unsigned)f >= UF_COUNT) f = UF_MONO_17;
    if (!loaded[f]) {
        auto *data = new lgfx::PointerWrapper(KFONT_DATA[f], KFONT_LEN[f]);
        auto *font = new lgfx::VLWfont();
        if (!font->loadFont(data)) {
            ESP_LOGE(TAG, "font %d didn't load", (int)f);
            delete font;
            delete data;
            return &fonts::FreeSans9pt7b;
        }
        loaded[f] = font;
    }
    return loaded[f];
}

const lgfx::IFont *ui_font_ptr(ui_font_t f) { return kfont(f); }

int ui_fig(float v) { return (int)lroundf(1.0f + v * 466.0f / 244.0f); }
int ui_figs(float v) { return (int)lroundf(v * 466.0f / 244.0f); }

int ui_text_width(ui_font_t font, const char *s, float tracking)
{
    if (!s || !*s) return 0;
    cv->setFont(kfont(font));
    cv->setTextSize(1.0f);
    if (tracking == 0) return cv->textWidth(s);
    float w = 0;
    char ch[2] = { 0, 0 };
    for (const char *p = s; *p; p++) {
        ch[0] = *p;
        w += cv->textWidth(ch) + (p[1] ? tracking : 0);
    }
    return (int)lroundf(w);
}

int ui_draw_text(ui_font_t font, const char *s, int x, int y, uint32_t color, ui_align_t align, float tracking)
{
    if (!s || !*s) return 0;
    const int w = ui_text_width(font, s, tracking);  // also sets the font
    cv->setTextColor(color);
    if (tracking == 0) {
        cv->setTextDatum(align == UI_LEFT ? middle_left : align == UI_RIGHT ? middle_right : middle_center);
        cv->drawString(s, x, y);
    } else {
        float cx = align == UI_LEFT ? x : align == UI_RIGHT ? x - w : x - w / 2.0f;
        char ch[2] = { 0, 0 };
        cv->setTextDatum(middle_left);
        for (const char *p = s; *p; p++) {
            ch[0] = *p;
            cv->drawString(ch, (int)lroundf(cx), y);
            cx += cv->textWidth(ch) + tracking;
        }
    }
    cv->setTextDatum(middle_center);
    return w;
}

int ui_wrap2(ui_font_t font, const char *s, int max_w, char *l1, char *l2, size_t len)
{
    l1[0] = l2[0] = 0;
    if (!s || !*s) return 0;
    strlcpy(l1, s, len);
    if (ui_text_width(font, s, 0) <= max_w) return 1;
    // Try every break; keep the one whose wider line is narrowest (preferring real breaks over cutting a word).
    const int n = (int)strlen(s);
    int best = -1, best_w = 1 << 30;
    bool best_real = false;
    char a[64], b[64];
    for (int i = 1; i < n && i < (int)sizeof a; i++) {
        const bool space = s[i] == ' ', after = s[i - 1] == '-' || s[i - 1] == '_';
        const bool real = space || after;
        if (best_real && !real) continue;
        memcpy(a, s, i);
        a[i] = 0;
        strlcpy(b, s + i + (space ? 1 : 0), sizeof b);
        const int wa = ui_text_width(font, a, 0), wb = ui_text_width(font, b, 0), w = wa > wb ? wa : wb;
        if ((real && !best_real) || w < best_w) { best = i; best_w = w; best_real = real; }
    }
    if (best < 0) return 1;
    const size_t cut = (size_t)best < len - 1 ? (size_t)best : len - 1;
    memcpy(l1, s, cut);
    l1[cut] = 0;
    strlcpy(l2, s + best + (s[best] == ' ' ? 1 : 0), len);
    return 2;
}

void ui_fill_circle(int x, int y, int r, uint32_t color) { cv->fillSmoothCircle(x, y, r, color); }
void ui_fill_rrect(int x, int y, int w, int h, int r, uint32_t color) { cv->fillSmoothRoundRect(x, y, w, h, r, color); }
void ui_outline_rrect(int x, int y, int w, int h, int r, int stroke, uint32_t edge, uint32_t fill)
{
    cv->fillSmoothRoundRect(x, y, w, h, r, edge);
    cv->fillSmoothRoundRect(x + stroke, y + stroke, w - 2 * stroke, h - 2 * stroke, r > stroke ? r - stroke : 0, fill);
}
void ui_fill_rect(int x, int y, int w, int h, uint32_t color) { cv->fillRect(x, y, w, h, color); }
void ui_wide_line(int x0, int y0, int x1, int y1, float half_width, uint32_t color)
{
    cv->drawWideLine(x0, y0, x1, y1, half_width, color);
}
void ui_arc(float cx, float cy, float r, float a0, float a1, float half_width, uint32_t color)
{
    const int n = 2 + (int)(fabsf(a1 - a0) * r / 400.0f * 3.14159f);  // a segment every ~7 px of arc
    float px = cx + r * cosf(a0 * (float)M_PI / 180), py = cy + r * sinf(a0 * (float)M_PI / 180);
    for (int i = 1; i <= n; i++) {
        float a = (a0 + (a1 - a0) * i / n) * (float)M_PI / 180;
        float x = cx + r * cosf(a), y = cy + r * sinf(a);
        cv->drawWideLine((int)lroundf(px), (int)lroundf(py), (int)lroundf(x), (int)lroundf(y), half_width, color);
        px = x; py = y;
    }
}

void ui_init(void)
{
    cv = new M5Canvas(&video_lcd());
    cv->setColorDepth(16);
    cv->setPsram(true);
    if (!cv->createSprite(SIDE, SIDE)) ESP_LOGE(TAG, "canvas allocation failed");
    size_t bytes = 0;
    pband[0] = video_band(0, &bytes);
    pband_bytes = bytes;
    pband[1] = video_band(1, NULL);
    PBAND = (int)(bytes / (SIDE * 2)) & ~1;
    if (!pband[0] || !pband[1] || PBAND < 2) ESP_LOGE(TAG, "no band buffers to push the canvas through");
    for (int f = 0; f < UF_COUNT; f++) kfont((ui_font_t)f);  // load them all now: video.cpp uses them from other tasks
    ui_clear();
}

// Keenan's frames. Blurt's and Scrib's text screens wear their faces' ring: 5 px wide, centred 221 px out, in their
// colour. The setup screens (Figma 1620:2) wear a thin stone ring (1 px on his 244 px circle, r 115.5) with the title
// in spaced mono capitals over the top (r 104, 4.13 degrees a letter) and the hint along the bottom (r 105, 3.28).
static const int RING_OUT = 223, RING_IN = 218;
static uint32_t ring_color = UI_RING;
static bool tinted, rim_bottom_used;

void ui_clear_tint(uint32_t ring)
{
    ring_color = ring;
    tinted = ring != UI_RING;
    rim_bottom_used = false;
    cv->fillScreen(UI_INK);
    if (tinted) {
        cv->fillSmoothCircle(ui_cx(), ui_cy(), RING_OUT, ring);
        cv->fillSmoothCircle(ui_cx(), ui_cy(), RING_IN, UI_INK);
    } else {
        cv->fillSmoothCircle(ui_cx(), ui_cy(), 222, ring);
        cv->fillSmoothCircle(ui_cx(), ui_cy(), 220, UI_INK);
    }
}

void ui_clear(void) { ui_clear_tint(UI_RING); }

// Capitals along the rim, centred on the top or bottom, each letter turned to face the centre (top: reading over
// the arc; bottom: reading along the smile). Each glyph goes through a small sprite rotated with anti-aliasing:
// M5GFX can't draw turned text itself.
static void rim_text(const char *text, bool top, uint32_t color)
{
    static M5Canvas *glyph;
    if (!text || !*text) return;
    if (!glyph) {
        glyph = new M5Canvas(cv);
        glyph->setColorDepth(16);
        glyph->setPsram(true);
        if (!glyph->createSprite(28, 28)) return;
        glyph->setTextDatum(middle_center);
    }
    char up[64];
    int n = 0;
    for (const char *p = text; *p && n < (int)sizeof up - 1; p++) up[n++] = (*p >= 'a' && *p <= 'z') ? *p - 32 : *p;
    up[n] = 0;
    const float r = ui_figs(top ? 104.0f : 105.0f);
    float step = top ? 4.13f : 3.28f;  // degrees a letter
    if (n > 1 && step * (n - 1) > 150.0f) step = 150.0f / (n - 1);  // long hints stay within 150 degrees
    const float half = step * (n - 1) / 2.0f;
    glyph->setFont(kfont(top ? UF_MONO_17 : UF_MONO_15));
    glyph->setTextColor(color);
    for (int i = 0; i < n; i++) {
        if (up[i] == ' ') continue;
        const float a = top ? -90.0f - half + step * i : 90.0f + half - step * i;  // degrees, screen coordinates
        const float rad = a * (float)M_PI / 180.0f;
        const char ch[2] = { up[i], 0 };
        glyph->fillScreen(TFT_BLACK);
        glyph->drawString(ch, 14, 14);
        glyph->pushRotateZoomWithAA(cv, ui_cx() + r * cosf(rad), ui_cy() + r * sinf(rad), top ? a + 90.0f : a - 90.0f,
                                    1.0f, 1.0f, (uint32_t)TFT_BLACK);
    }
}

void ui_caption(const char *text) { rim_text(text, true, tinted ? ring_color : UI_N300); }

void ui_face_labels(const char *title, const char *hint, uint32_t color)
{
    // The faces' disc is #181810 (the JPEG's own black, a shade off UI_INK). Blank a band either side of the lettering
    // radius, clear of the ring (r 220) and of the eyes, then letter it.
    const uint32_t disc = 0x181810u;
    const float r = ui_figs(104.5f), hw = ui_figs(7.5f);
    ui_arc(ui_cx(), ui_cy(), r, 12.0f, 168.0f, hw, disc);
    ui_arc(ui_cx(), ui_cy(), r, 192.0f, 348.0f, hw, disc);
    rim_text(title, true, color);
    rim_text(hint, false, color);
}

// The largest of the fonts that fits the chord at dy.
static ui_font_t fit_font(const char *s, int dy, const ui_font_t *sizes, int n)
{
    const float avail = 2.0f * chord_half(dy, TEXT_MARGIN);
    for (int i = 0; i < n - 1; i++)
        if (ui_text_width(sizes[i], s, 0) <= avail) return sizes[i];
    return sizes[n - 1];
}

void ui_title(const char *text, uint32_t color)
{
    static const ui_font_t sizes[] = { UF_SERIF_53, UF_SERIF_48, UF_SERIF_36, UF_SERIF_25 };
    const int dy = -15;
    ui_draw_text(fit_font(text, dy, sizes, 4), text, ui_cx(), ui_cy() + dy, color, UI_CENTER, 0);
}

void ui_status(const char *text, uint32_t color)
{
    static const ui_font_t sizes[] = { UF_MONO_17, UF_MONO_15, UF_MONO_13 };
    const int dy = 33;
    ui_draw_text(fit_font(text, dy, sizes, 3), text, ui_cx(), ui_cy() + dy, color, UI_CENTER, 0);
}

void ui_hint(const char *text, uint32_t color)
{
    if (!text || !*text) return;
    rim_text(text, false, !tinted ? UI_N400 : color == UI_MUTED ? UI_MUTED : ring_color);
    rim_bottom_used = true;
}

int ui_text(const char *text, int y_top, uint32_t color, int small)
{
    const lgfx::IFont *font = small ? (const lgfx::IFont *)&fonts::FreeSans9pt7b : (const lgfx::IFont *)&fonts::FreeSans12pt7b;
    const int lh = small ? 24 : 30;
    cv->setFont(font);
    cv->setTextSize(1.0f);
    cv->setTextColor(color);
    cv->setTextDatum(middle_center);
    char line[96];
    const char *p = text ? text : "";
    int y = y_top;
    while (*p && y < ui_cy() + GLASS_R - 40) {
        while (*p == ' ') p++;
        float avail = 2.0f * chord_half(y + lh / 2 - ui_cy(), TEXT_MARGIN);
        // Take words while they fit.
        int n = 0, last_fit = 0;
        const char *q = p;
        while (*q && *q != '\n' && n < (int)sizeof line - 1) {
            line[n++] = *q++;
            line[n] = 0;
            if (*q == ' ' || *q == 0 || *q == '\n') {
                if (cv->textWidth(line) <= avail) last_fit = n;
                else break;
            }
        }
        if (last_fit == 0) last_fit = n;  // one long word: cut it
        line[last_fit] = 0;
        if (last_fit > 0) cv->drawString(line, ui_cx(), y + lh / 2);
        p += last_fit;
        if (*p == '\n') p++;
        y += lh;
    }
    return y;
}

// Text that scrolls like a chat: two runs (finished words, then live words in another colour) flow together, wrapped
// to the circle; if they don't fit between y_top and y_bottom, whole lines drop off the top so the newest words stay
// on screen. Only the last ~600 characters are laid out (that's more than the face holds).
typedef struct { const char *s; uint8_t len; uint8_t run; int16_t w; } tail_word_t;
#define TAIL_WORDS 160
#define TAIL_LINES 24

static int tail_tokens(const char *s, int run, tail_word_t *w, int n)
{
    while (*s && n < TAIL_WORDS) {
        while (*s == ' ' || *s == '\n') s++;
        if (!*s) break;
        const char *e = s;
        while (*e && *e != ' ' && *e != '\n') e++;
        int len = (int)(e - s);
        w[n].s = s; w[n].len = (uint8_t)(len > 63 ? 63 : len); w[n].run = (uint8_t)run;
        n++;
        s = e;
    }
    return n;
}

// Greedy lines from word `start`; fills line_start[] and returns the number of lines.
static int tail_lh = 30;
static float tail_size = 1.0f;
static int tail_box_w;  // > 0: lines are this wide (a text box), not the circle's chord

static int tail_layout(const tail_word_t *w, int nw, int start, int y_top, int lh, int sp, int *line_start)
{
    int lines = 0, i = start, y = y_top;
    while (i < nw && lines < TAIL_LINES) {
        int top = y - ui_cy(), bot = y + lh - ui_cy();
        int far = abs(top) > abs(bot) ? top : bot;  // the narrower edge of this line
        float avail = tail_box_w > 0 ? (float)tail_box_w : 2.0f * chord_half(far, TEXT_MARGIN);
        line_start[lines++] = i;
        int width = w[i++].w;
        while (i < nw && width + sp + w[i].w <= avail) width += sp + w[i++].w;
        y += lh;
    }
    return lines;
}

int ui_text_tail(const char *a, uint32_t color_a, const char *b, uint32_t color_b, int y_top, int y_bottom)
{
    static tail_word_t *w;
    if (!w) w = (tail_word_t *)heap_caps_malloc(sizeof(tail_word_t) * TAIL_WORDS, MALLOC_CAP_SPIRAM);
    if (!w) return y_top;
    a = a ? a : ""; b = b ? b : "";
    size_t la = strlen(a), lb = strlen(b);
    if (lb > 600) { b += lb - 600; lb = 600; }
    if (la + lb > 600) a += la - (600 - lb);
    int nw = tail_tokens(a, 0, w, 0);
    nw = tail_tokens(b, 1, w, nw);
    if (!nw) return y_top;

    const int lh = tail_lh;
    cv->setFont(&fonts::FreeSans12pt7b);
    cv->setTextSize(tail_size);
    char buf[64];
    for (int i = 0; i < nw; i++) {
        memcpy(buf, w[i].s, w[i].len); buf[w[i].len] = 0;
        w[i].w = (int16_t)cv->textWidth(buf);
    }
    const int sp = cv->textWidth("a b") - cv->textWidth("ab");

    int line_start[TAIL_LINES + 1], start = 0, lines;
    for (;;) {  // drop whole lines off the top until the rest fits
        lines = tail_layout(w, nw, start, y_top, lh, sp, line_start);
        if (y_top + lines * lh <= y_bottom || lines <= 1) break;
        start = line_start[1];
    }
    line_start[lines] = nw;
    cv->setTextDatum(middle_left);
    int y = y_top;
    for (int l = 0; l < lines; l++, y += lh) {
        int width = 0;
        for (int i = line_start[l]; i < line_start[l + 1]; i++) width += w[i].w + (i > line_start[l] ? sp : 0);
        int x = ui_cx() - width / 2;
        for (int i = line_start[l]; i < line_start[l + 1]; i++) {
            memcpy(buf, w[i].s, w[i].len); buf[w[i].len] = 0;
            cv->setTextColor(w[i].run ? color_b : color_a);
            cv->drawString(buf, x, y + lh / 2);
            x += w[i].w + sp;
        }
    }
    cv->setTextDatum(middle_center);
    cv->setTextSize(1.0f);
    return y;
}

int ui_text_tail_box(const char *a, uint32_t color_a, const char *b, uint32_t color_b, int y_top, int y_bottom,
                     int width, int line_h, float size)
{
    tail_box_w = width; tail_lh = line_h; tail_size = size;
    int y = ui_text_tail(a, color_a, b, color_b, y_top, y_bottom);
    tail_box_w = 0; tail_lh = 30; tail_size = 1.0f;
    return y;
}

// Text in pages, for results longer than the face: paragraphs (split at '\n') wrapped to the circle between y_top and
// y_bottom; when a page is full the next line starts page 2 at y_top again. A line that ends a paragraph with ':'
// (a heading like "To do:") is drawn in color_head. Draws page `page` and returns how many pages there are.
#define PAGE_WORDS 400
#define PAGE_LINES 96

int ui_text_page(const char *text, uint32_t color, uint32_t color_head, int y_top, int y_bottom, int page)
{
    static tail_word_t *w;
    if (!w) w = (tail_word_t *)heap_caps_malloc(sizeof(tail_word_t) * PAGE_WORDS, MALLOC_CAP_SPIRAM);
    if (!w || !text) return 0;
    int nw = 0;
    bool para = true;  // run = 1 marks the first word of a paragraph
    for (const char *s = text; *s && nw < PAGE_WORDS;) {
        if (*s == '\n') { para = true; s++; continue; }
        if (*s == ' ') { s++; continue; }
        const char *e = s;
        while (*e && *e != ' ' && *e != '\n') e++;
        int len = (int)(e - s);
        w[nw].s = s; w[nw].len = (uint8_t)(len > 63 ? 63 : len); w[nw].run = para;
        para = false;
        nw++;
        s = e;
    }
    if (!nw) return 0;

    const int lh = 30;
    cv->setFont(&fonts::FreeSans12pt7b);
    cv->setTextSize(1.0f);
    char buf[64];
    for (int i = 0; i < nw; i++) {
        memcpy(buf, w[i].s, w[i].len); buf[w[i].len] = 0;
        w[i].w = (int16_t)cv->textWidth(buf);
    }
    const int sp = cv->textWidth("a b") - cv->textWidth("ab");

    static struct { int16_t first, end, page, y; } ln[PAGE_LINES];  // app task only
    int nl = 0, pg = 0, y = y_top, i = 0;
    while (i < nw && nl < PAGE_LINES) {
        if (y + lh > y_bottom && y > y_top) { pg++; y = y_top; }
        int top = y - ui_cy(), bot = y + lh - ui_cy();
        float avail = 2.0f * chord_half(abs(top) > abs(bot) ? top : bot, TEXT_MARGIN);
        ln[nl].first = (int16_t)i;
        int width = w[i++].w;
        while (i < nw && !w[i].run && width + sp + w[i].w <= avail) width += sp + w[i++].w;
        ln[nl].end = (int16_t)i; ln[nl].page = (int16_t)pg; ln[nl].y = (int16_t)y;
        nl++;
        y += lh;
    }
    cv->setTextDatum(middle_left);
    for (int l = 0; l < nl; l++) {
        if (ln[l].page != page) continue;
        const tail_word_t *last = &w[ln[l].end - 1];
        bool head = last->s[last->len - 1] == ':' && (ln[l].end == nw || w[ln[l].end].run);
        cv->setTextColor(head ? color_head : color);
        int width = 0;
        for (int k = ln[l].first; k < ln[l].end; k++) width += w[k].w + (k > ln[l].first ? sp : 0);
        int x = ui_cx() - width / 2;
        for (int k = ln[l].first; k < ln[l].end; k++) {
            memcpy(buf, w[k].s, w[k].len); buf[w[k].len] = 0;
            cv->drawString(buf, x, ln[l].y + lh / 2);
            x += w[k].w + sp;
        }
    }
    cv->setTextDatum(middle_center);
    return pg + 1;
}

// Keenan's faces (face.c). A face is a 466 px JPEG centred on the 468 px panel (offset FACE_O); its in-between
// frames are small JPEG patches of just the part that moves. JPEGDEC hands over 16-bit blocks in panel byte order,
// the canvas's own order, so drawing is row copies. Its state (~18 KB) lives in PSRAM: internal RAM is for the echo
// canceller.
//
// Decoding costs: a whole face ~95 ms on the watch, a patch 5-25 ms. So decoded pixels are cached in PSRAM: the
// face on screen (and the one before it) as whole canvases (438 KB each), and the patches of the state on screen
// (6 slots, each as big as the largest patch it has held, up to ~200 KB): about 2 MB at worst, freed on leaving. A frame step is
// then a copy and a push of the patch's rectangle.
static const int FACE_O = (SIDE - 466) / 2;
struct DecodeTarget { uint16_t *px; int stride, w, h; };

static int decode_block(JPEGDRAW *d)
{
    auto *t = (DecodeTarget *)d->pUser;
    for (int r = 0; r < d->iHeight; r++) {
        int y = d->y + r;
        if (y >= t->h) break;
        int n = d->iWidthUsed;
        if (d->x + n > t->w) n = t->w - d->x;
        if (n > 0) memcpy(t->px + y * t->stride + d->x, d->pPixels + r * d->iWidth, n * 2);
    }
    return 1;
}

// Decode into px (stride in pixels), clipped to w x h. Returns false if it won't decode.
static bool face_decode(const uint8_t *jpg, size_t len, uint16_t *px, int stride, int w, int h, int *iw, int *ih)
{
    static JPEGDEC *dec;
    if (!dec) {
        void *mem = heap_caps_malloc(sizeof(JPEGDEC), MALLOC_CAP_SPIRAM);
        if (!mem) return false;
        dec = new (mem) JPEGDEC();
    }
    if (!px || !dec->openRAM((uint8_t *)jpg, (int)len, decode_block)) return false;
    if (iw) *iw = dec->getWidth();
    if (ih) *ih = dec->getHeight();
    DecodeTarget t = { px, stride, w < dec->getWidth() ? w : dec->getWidth(), h < dec->getHeight() ? h : dec->getHeight() };
    dec->setUserPointer(&t);
    dec->setPixelType(RGB565_BIG_ENDIAN);
    bool ok = dec->decode(0, 0, 0) == 1;
    dec->close();
    return ok;
}

static struct { const uint8_t *jpg; uint16_t *px; } face_cache[2];
static int face_cache_next;
static const uint16_t *face_base;  // the whole face under the patches (for ui_face_restore)

bool ui_face(const uint8_t *jpg, size_t len)
{
    const size_t bytes = (size_t)SIDE * SIDE * 2;
    uint16_t *canvas = (uint16_t *)cv->getBuffer();
    if (!canvas) return false;
    for (auto &c : face_cache)
        if (c.jpg == jpg && c.px) {
            memcpy(canvas, c.px, bytes);
            face_base = c.px;
            return true;
        }
    if (!face_decode(jpg, len, canvas + FACE_O * SIDE + FACE_O, SIDE, 466, 466, NULL, NULL)) return false;
    auto &c = face_cache[face_cache_next];
    face_cache_next ^= 1;
    if (!c.px) c.px = (uint16_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (c.px) {
        memcpy(c.px, canvas, bytes);
        c.jpg = jpg;
    }
    face_base = c.px;
    return true;
}

// A baseline JPEG's size, from its SOF0 header.
static bool jpeg_size(const uint8_t *p, size_t len, int *w, int *h)
{
    for (size_t i = 2; i + 9 < len;) {
        if (p[i] != 0xFF) return false;
        uint8_t m = p[i + 1];
        size_t seg = ((size_t)p[i + 2] << 8) | p[i + 3];
        if (m == 0xC0 || m == 0xC1 || m == 0xC2) {
            *h = (p[i + 5] << 8) | p[i + 6];
            *w = (p[i + 7] << 8) | p[i + 8];
            return true;
        }
        i += 2 + seg;
    }
    return false;
}

#define PATCH_CACHE 6
static struct { const uint8_t *jpg; uint16_t *px; int w, h; size_t cap; uint32_t used; } patch_cache[PATCH_CACHE];
static uint32_t patch_clock;

bool ui_face_patch(const uint8_t *jpg, size_t len, int x, int y, int *w_out, int *h_out)
{
    uint16_t *canvas = (uint16_t *)cv->getBuffer();
    if (!canvas) return false;
    int slot = -1;
    for (int i = 0; i < PATCH_CACHE; i++)
        if (patch_cache[i].jpg == jpg && patch_cache[i].px) { slot = i; break; }
    if (slot < 0) {  // decode into the least recently used slot
        slot = 0;
        for (int i = 1; i < PATCH_CACHE; i++)
            if (patch_cache[i].used < patch_cache[slot].used) slot = i;
        auto &c = patch_cache[slot];
        c.jpg = NULL;
        int iw = 0, ih = 0;
        if (!jpeg_size(jpg, len, &iw, &ih) || iw > 466 || ih > 466) return false;
        size_t need = (size_t)iw * ih * 2;
        if (c.cap < need) {  // slots grow to the biggest patch they've held (the largest is ~200 KB)
            heap_caps_free(c.px);
            c.px = (uint16_t *)heap_caps_malloc(need, MALLOC_CAP_SPIRAM);
            c.cap = c.px ? need : 0;
            if (!c.px) return false;
        }
        if (!face_decode(jpg, len, c.px, iw, iw, ih, NULL, NULL)) return false;
        c.jpg = jpg; c.w = iw; c.h = ih;
    }
    auto &c = patch_cache[slot];
    c.used = ++patch_clock;
    for (int r = 0; r < c.h && y + r < 466; r++) {
        int n = c.w;
        if (x + n > 466) n = 466 - x;
        if (n <= 0 || x < 0 || y < 0) break;
        memcpy(canvas + (FACE_O + y + r) * SIDE + FACE_O + x, c.px + r * c.w, n * 2);
    }
    if (w_out) *w_out = c.w;
    if (h_out) *h_out = c.h;
    return true;
}

bool ui_face_restore(int x, int y, int w, int h)
{
    uint16_t *canvas = (uint16_t *)cv->getBuffer();
    if (!canvas || !face_base) return false;  // no cached base (PSRAM was short): the caller redraws in full
    if (x < 0 || y < 0) return false;
    for (int r = 0; r < h && y + r < 466; r++) {
        int n = w;
        if (x + n > 466) n = 466 - x;
        if (n <= 0) break;
        size_t at = (size_t)(FACE_O + y + r) * SIDE + FACE_O + x;
        memcpy(canvas + at, face_base + at, n * 2);
    }
    return true;
}

void ui_face_present(int x, int y, int w, int h) { ui_present_rect(FACE_O + x, FACE_O + y, w, h); }
bool ui_face_patch_size(const uint8_t *jpg, size_t len, int *w, int *h) { return jpeg_size(jpg, len, w, h); }

// The overlay's pixels inside the patch rectangle, as canvas offsets and colours: a few thousand for the rim labels.
// Redrawing the labels themselves on every step costs ~600 ms (the blanking band is hundreds of anti-aliased lines).
static struct { uint32_t at; uint16_t c; } *ov_px;
static int ov_n, ov_cap;

void ui_face_overlay_grab(int x, int y, int w, int h)
{
    ov_n = 0;
    const uint16_t *canvas = (const uint16_t *)cv->getBuffer();
    if (!canvas || !face_base || x < 0 || y < 0) return;
    if (x + w > 466) w = 466 - x;
    if (y + h > 466) h = 466 - y;
    for (int pass = 0; pass < 2; pass++) {  // count, then fill
        int n = 0;
        for (int r = 0; r < h; r++) {
            const size_t row = (size_t)(FACE_O + y + r) * SIDE + FACE_O + x;
            for (int i = 0; i < w; i++)
                if (canvas[row + i] != face_base[row + i]) {
                    if (pass) { ov_px[n].at = (uint32_t)(row + i); ov_px[n].c = canvas[row + i]; }
                    n++;
                }
        }
        if (pass) { ov_n = n; break; }
        if (n > ov_cap) {
            heap_caps_free(ov_px);
            ov_px = (decltype(ov_px))heap_caps_malloc((size_t)n * sizeof *ov_px, MALLOC_CAP_SPIRAM);
            ov_cap = ov_px ? n : 0;
        }
        if (!n || !ov_px) return;
    }
}

void ui_face_overlay_put(void)
{
    uint16_t *canvas = (uint16_t *)cv->getBuffer();
    if (!canvas) return;
    for (int i = 0; i < ov_n; i++) canvas[ov_px[i].at] = ov_px[i].c;
}

void ui_face_bars(const float *h_fig, int n, float x0_fig, float pitch_fig, float w_fig, float cy_fig, uint32_t color,
                  int rx, int ry, int rw, int rh)
{
    const float k = 466.0f / 122.0f;
    if (!ui_face_restore(rx, ry, rw, rh)) return;
    const int w = (int)lroundf(w_fig * k);
    for (int i = 0; i < n; i++) {
        int h = (int)lroundf(h_fig[i] * k);
        if (h < w) h = w;
        int x = FACE_O + (int)lroundf((x0_fig + i * pitch_fig - w_fig / 2) * k);  // x0 is the first bar's centre
        int y = FACE_O + (int)lroundf(cy_fig * k) - h / 2;
        cv->fillRoundRect(x, y, w, h, w / 2, color);
    }
    ui_face_present(rx, ry, rw, rh);
}

void ui_face_forget(void)
{
    for (auto &c : patch_cache) { heap_caps_free(c.px); c = {}; }
    for (auto &c : face_cache) { heap_caps_free(c.px); c = {}; }
    face_base = NULL;
}

void ui_mode_dots(int index, int count)
{
    if (!rim_bottom_used) ui_hint(UI_HINT_NEXT, UI_MUTED);
    // On an arc 90 px (Figma) out, 6.59 degrees apart, centred on the bottom.
    const float r = ui_figs(90.0f), step = 6.59f;
    for (int i = 0; i < count; i++) {
        const float a = (90.0f + step * ((count - 1) / 2.0f - i)) * (float)M_PI / 180.0f;
        const int x = (int)lroundf(ui_cx() + r * cosf(a)), y = (int)lroundf(ui_cy() + r * sinf(a));
        if (i == index) cv->fillSmoothCircle(x, y, ui_figs(3.0f), UI_PAPER);
        else cv->fillSmoothCircle(x, y, ui_figs(2.2f), UI_B400);
    }
}

void ui_present(void)
{
    const uint16_t *src = (const uint16_t *)cv->getBuffer();  // 16-bit sprite pixels are already in panel byte order
    if (!src || !pband[0] || !pband[1]) return;
    lgfx::LGFX_Device &lcd = video_lcd();
    video_lock();
    lcd.startWrite();
    int bi = 0;
    bool pending = false;
    for (int y = 0; y < SIDE; y += PBAND) {  // even rows, even width: windows the CO5300 accepts
        const int rows = SIDE - y < PBAND ? SIDE - y : PBAND;
        memcpy(pband[bi], src + y * SIDE, SIDE * rows * 2);
        if (pending) lcd.waitDMA();
        lcd.pushImageDMA(0, y, SIDE, rows, (const lgfx::swap565_t *)pband[bi]);
        pending = true;
        bi ^= 1;
    }
    lcd.waitDMA();
    lcd.endWrite();
    video_unlock();
}

void ui_present_rect(int x, int y, int w, int h)
{
    const uint16_t *src = (const uint16_t *)cv->getBuffer();
    if (!src || !pband[0] || !pband[1]) return;
    int x0 = x & ~1, y0 = y & ~1, x1 = (x + w + 1) & ~1, y1 = (y + h + 1) & ~1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > SIDE) x1 = SIDE;
    if (y1 > SIDE) y1 = SIDE;
    const int rw = x1 - x0;
    if (rw <= 0 || y1 <= y0) return;
    int per = (int)(pband_bytes / (rw * 2)) & ~1;  // rows that fit one band
    if (per < 2) return;
    lgfx::LGFX_Device &lcd = video_lcd();
    video_lock();
    lcd.startWrite();
    int bi = 0;
    bool pending = false;
    for (int yy = y0; yy < y1; yy += per) {
        const int rows = y1 - yy < per ? y1 - yy : per;
        for (int r = 0; r < rows; r++) memcpy(pband[bi] + r * rw, src + (yy + r) * SIDE + x0, rw * 2);
        if (pending) lcd.waitDMA();
        lcd.pushImageDMA(x0, yy, rw, rows, (const lgfx::swap565_t *)pband[bi]);
        pending = true;
        bi ^= 1;
    }
    lcd.waitDMA();
    lcd.endWrite();
    video_unlock();
}

void ui_level(float level, int dy, uint32_t color)
{
    if (level < 0) level = 0;
    if (level > 1) level = 1;
    const int w = 220, h = 14, x = ui_cx() - w / 2, y = ui_cy() + dy - h / 2;
    cv->fillRect(x - 2, y - 2, w + 4, h + 4, UI_INK);
    cv->drawRoundRect(x, y, w, h, h / 2, UI_ACCENT2);
    int fill = (int)(level * (w - 4));
    if (fill > 0) cv->fillRoundRect(x + 2, y + 2, fill, h - 4, (h - 4) / 2, color);
    ui_present_rect(x - 2, y - 2, w + 4, h + 4);
}

// ---------------------------------------------------------------------------------------------------------------
// Log ring
// ---------------------------------------------------------------------------------------------------------------
#define LOG_LINES 11
#define LOG_W 52
static char ring[LOG_LINES][LOG_W];
static int ring_next = 0;
static portMUX_TYPE ring_lock = portMUX_INITIALIZER_UNLOCKED;

void ui_log(const char *fmt, ...)
{
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ESP_LOGI("app", "%s", buf);
    taskENTER_CRITICAL(&ring_lock);
    strlcpy(ring[ring_next], buf, LOG_W);
    ring_next = (ring_next + 1) % LOG_LINES;
    taskEXIT_CRITICAL(&ring_lock);
}

int ui_log_lines(char (*out)[LOG_W], int max)
{
    char copy[LOG_LINES][LOG_W];
    int start;
    taskENTER_CRITICAL(&ring_lock);
    memcpy(copy, ring, sizeof copy);
    start = ring_next;
    taskEXIT_CRITICAL(&ring_lock);
    int n = 0;
    for (int i = 0; i < LOG_LINES; i++) {
        const char *s = copy[(start + i) % LOG_LINES];
        if (*s) n++;
    }
    int skip = n > max ? n - max : 0, k = 0;
    for (int i = 0; i < LOG_LINES && k < max; i++) {
        const char *s = copy[(start + i) % LOG_LINES];
        if (!*s) continue;
        if (skip) { skip--; continue; }
        strlcpy(out[k++], s, LOG_W);
    }
    return k;
}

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
M5Canvas *ui_canvas(void) { return cv; }

// Scale (<= cap) at which text fits the chord at dy. Leaves text size at the result.
static float fit_scale(const char *s, int dy, float cap)
{
    cv->setTextSize(1.0f);
    int w = cv->textWidth(s);
    float avail = 2.0f * chord_half(dy, 18);
    float k = (w > 0 && avail > 0) ? avail / w : cap;
    if (k > cap) k = cap;
    if (k < 0.45f) k = 0.45f;
    cv->setTextSize(k);
    return k;
}

static void line_at(const char *s, int dy, const lgfx::IFont *font, uint32_t color, float cap)
{
    cv->setFont(font);
    cv->setTextDatum(middle_center);
    cv->setTextColor(color);
    fit_scale(s ? s : "", dy, cap);
    cv->drawString(s ? s : "", ui_cx(), ui_cy() + dy);
    cv->setTextSize(1.0f);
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
    ui_clear();
}

void ui_clear(void) { cv->fillScreen(UI_INK); }

void ui_caption(const char *text) { line_at(text, -GLASS_R + 52, &fonts::FreeSans9pt7b, UI_MUTED, 1.0f); }
void ui_title(const char *text, uint32_t color) { line_at(text, -24, &fonts::FreeSansBold18pt7b, color, 1.0f); }
void ui_status(const char *text, uint32_t color) { line_at(text, 34, &fonts::FreeSans12pt7b, color, 1.0f); }
void ui_hint(const char *text, uint32_t color) { line_at(text, GLASS_R - 100, &fonts::FreeSans12pt7b, color, 1.0f); }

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
        float avail = 2.0f * chord_half(y + lh / 2 - ui_cy(), 22);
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
        float avail = tail_box_w > 0 ? (float)tail_box_w : 2.0f * chord_half(far, 22);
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
        float avail = 2.0f * chord_half(abs(top) > abs(bot) ? top : bot, 22);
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
    line_at("blue: next", GLASS_R - 58, &fonts::FreeSans9pt7b, UI_MUTED, 1.0f);
    const int gap = 16, y = ui_cy() + GLASS_R - 32;
    int x = ui_cx() - ((count - 1) * gap) / 2;
    for (int i = 0; i < count; i++, x += gap) {
        if (i == index) cv->fillCircle(x, y, 4, UI_ACCENT);
        else cv->drawCircle(x, y, 4, UI_ACCENT2);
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

void ui_draw_log(void)
{
    char copy[LOG_LINES][LOG_W];
    int start;
    taskENTER_CRITICAL(&ring_lock);
    memcpy(copy, ring, sizeof copy);
    start = ring_next;
    taskEXIT_CRITICAL(&ring_lock);
    cv->setFont(&fonts::FreeSans9pt7b);
    cv->setTextColor(UI_PAPER);
    cv->setTextDatum(middle_center);
    const int lh = 26, y0 = ui_cy() - 5 * lh - 20;
    for (int i = 0; i < LOG_LINES; i++) {
        const char *s = copy[(start + i) % LOG_LINES];
        int dy = y0 + i * lh - ui_cy();
        fit_scale(s, dy, 0.9f);
        cv->drawString(s, ui_cx(), ui_cy() + dy);
    }
    cv->setTextSize(1.0f);
}

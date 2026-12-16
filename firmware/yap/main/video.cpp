// Avatar video on the StopWatch's round AMOLED (ESP-IDF port of firmware/avatar's display pipeline).
//
//   SDK data callback -> video_on_frame (copy into a JPEG slot) -> decode task (JPEGDEC, panel byte order)
//   -> display task (even pacing, then smooth 2x into a 310 px circle with a soft edge, DMA bands).
//
// The panel is set up explicitly (no M5GFX auto-detect, so M5GFX never touches the I2C bus the codec driver owns):
// CO5300, 468x468, offset_x 6, QSPI on SPI2 at 80 MHz: SCLK 40, IO0-3 = 41/42/46/45, CS 39. Display power comes from
// the M5IOE1 IO expander (board_init).

#include "video.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

// M5GFX before JPEGDEC: M5GFX's pgmspace.h defines PROGMEM, so JPEGDEC doesn't #define memcpy_P (which would clash).
#define LGFX_USE_V1
#include <M5GFX.h>
#include <lgfx/v1/panel/Panel_CO5300.hpp>
#include "JPEGDEC.h"
#include "ui_canvas.hpp"

static const char *TAG = "video";

// ---------------------------------------------------------------------------------------------------------------
// Display device
// ---------------------------------------------------------------------------------------------------------------
class LGFX_StopWatch : public lgfx::LGFX_Device {
    lgfx::Panel_CO5300 _panel;
    lgfx::Bus_SPI _bus;

  public:
    LGFX_StopWatch()
    {
        auto b = _bus.config();
        b.spi_host = SPI2_HOST;
        b.spi_mode = 0;
        b.freq_write = 80000000;
        b.freq_read = 1000000;
        b.spi_3wire = true;
        b.use_lock = true;
        b.dma_channel = SPI_DMA_CH_AUTO;
        b.pin_sclk = 40;
        b.pin_mosi = -1;
        b.pin_miso = -1;
        b.pin_dc = -1;
        b.pin_io0 = 41;
        b.pin_io1 = 42;
        b.pin_io2 = 46;
        b.pin_io3 = 45;
        _bus.config(b);
        _panel.setBus(&_bus);

        auto p = _panel.config();
        p.pin_cs = 39;
        p.pin_rst = -1;
        p.pin_busy = -1;
        p.panel_width = 468;
        p.panel_height = 468;
        p.memory_width = 468;
        p.memory_height = 468;
        p.offset_x = 6;
        p.offset_y = 0;
        p.readable = false;
        p.invert = false;
        p.bus_shared = false;
        _panel.config(p);
        setPanel(&_panel);
    }
};

static LGFX_StopWatch lcd;
static SemaphoreHandle_t lcd_mtx;
// Off while another carousel mode owns the screen (app.c): incoming frames are dropped and nothing is drawn.
static volatile bool video_active = false;

static inline uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

// ---------------------------------------------------------------------------------------------------------------
// Drawing: smooth 2x (or nearest-neighbour) into a circle of diameter D, exact per-row mask with a 1 px soft edge
// ---------------------------------------------------------------------------------------------------------------
static const int OUT = 466;
static const int BAND = 8;  // rows per DMA band (2 x 466 x 8 x 2 B = 15 KB of internal RAM)
static const int MAX_SRC = 320;
static const int FB_SIDE = MAX_SRC + 16;  // MCU padding

static int viewD = 466;  // circle diameter on the 468 px panel (466 = full screen)
static int drawnD = 0;
// State ring drawn over the outer edge of the avatar (0 = none). Stored byte-swapped, like the band pixels.
static volatile uint16_t ringSwapped = 0;
static const int RING_W = 10;
static uint16_t *band_buf[2];
static uint16_t xmap[OUT];
static uint16_t xi[OUT];  // bilinear: left source column for each output column
static uint8_t xw[OUT];   // ... and the weight (0..32) of the column to its right
static int mapW = 0, mapD = 0;
static uint16_t *rowA, *rowB;
static int rowAIdx = -1, rowBIdx = -1;

static inline uint16_t bs16(uint16_t v) { return __builtin_bswap16(v); }
static inline uint16_t avg565(uint16_t a, uint16_t b) { return (uint16_t)((((a ^ b) & 0xF7DE) >> 1) + (a & b)); }
static inline uint16_t dim565(uint16_t v, int k)
{
    return (uint16_t)(((((v >> 11) & 31) * k >> 8) << 11) | (((((v >> 5) & 63) * k) >> 8) << 5) | (((v & 31) * k) >> 8));
}

// Fast RGB565 blend: spread the channels into one 32-bit word (G in the top half, R and B below, with gaps) so all
// three are weighted with two multiplies. w = 0..32 (weight of b).
static inline uint16_t lerp565(uint16_t a, uint16_t b, uint32_t w)
{
    uint32_t a32 = (a | ((uint32_t)a << 16)) & 0x07E0F81Fu;
    uint32_t b32 = (b | ((uint32_t)b << 16)) & 0x07E0F81Fu;
    uint32_t r = ((a32 * (32 - w) + b32 * w) >> 5) & 0x07E0F81Fu;
    return (uint16_t)(r | (r >> 16));
}

// Any-ratio smooth enlargement. Each source row is interpolated horizontally to D columns and kept in the "spread"
// 32-bit form (0x07E0F81F layout), so the vertical blend per output pixel is just two multiplies and a mask.
static inline uint32_t spread565(uint16_t v) { return (v | ((uint32_t)v << 16)) & 0x07E0F81Fu; }
static uint32_t *row32A, *row32B;
static int row32AIdx = -1, row32BIdx = -1;

static void hrowN(const uint16_t *src, int sw, int sy, int D, uint32_t *out)
{
    const uint16_t *s = src + sy * sw;
    for (int x = 0; x < D; x++) {
        int i = xi[x];
        uint32_t a = spread565(bs16(s[i])), b = spread565(bs16(s[i + 1 < sw ? i + 1 : i]));
        uint32_t w = xw[x];
        out[x] = ((a * (32 - w) + b * w) >> 5) & 0x07E0F81Fu;
    }
}

static const uint32_t *srcRowN(const uint16_t *src, int sw, int sh, int sy, int D)
{
    if (sy >= sh) sy = sh - 1;
    if (sy == row32AIdx) return row32A;
    if (sy == row32BIdx) return row32B;
    if (row32AIdx < row32BIdx) { hrowN(src, sw, sy, D, row32A); row32AIdx = sy; return row32A; }
    hrowN(src, sw, sy, D, row32B); row32BIdx = sy; return row32B;
}

static inline uint16_t vblend(uint32_t a, uint32_t b, uint32_t wa, uint32_t wb)  // returns panel byte order
{
    uint32_t r = ((a * wa + b * wb) >> 5) & 0x07E0F81Fu;
    return bs16((uint16_t)(r | (r >> 16)));
}

static void hrow2x(const uint16_t *src, int sw, int sy, uint16_t *out)
{
    const uint16_t *s = src + sy * sw;
    uint16_t a = bs16(s[0]);
    for (int x = 0; x < sw; x++) {
        uint16_t b = (x + 1 < sw) ? bs16(s[x + 1]) : a;
        out[2 * x] = a;
        out[2 * x + 1] = avg565(a, b);
        a = b;
    }
}

// Smooth 3x with averages only (cheap): pixels a, 3/4a+1/4b, 1/4a+3/4b. Used for 155 px -> 466 px (465 + 1 repeat).
static void hrow3x(const uint16_t *src, int sw, int sy, uint16_t *out)
{
    const uint16_t *s = src + sy * sw;
    uint16_t a = bs16(s[0]);
    for (int x = 0; x < sw; x++) {
        uint16_t b = (x + 1 < sw) ? bs16(s[x + 1]) : a;
        uint16_t m = avg565(a, b);
        out[3 * x] = a;
        out[3 * x + 1] = avg565(a, m);
        out[3 * x + 2] = avg565(m, b);
        a = b;
    }
    out[3 * sw] = out[3 * sw - 1];
}

static const uint16_t *srcRow3x(const uint16_t *src, int sw, int sh, int sy)
{
    if (sy >= sh) sy = sh - 1;
    if (sy == rowAIdx) return rowA;
    if (sy == rowBIdx) return rowB;
    if (rowAIdx < rowBIdx) { hrow3x(src, sw, sy, rowA); rowAIdx = sy; return rowA; }
    hrow3x(src, sw, sy, rowB); rowBIdx = sy; return rowB;
}

static const uint16_t *srcRow2x(const uint16_t *src, int sw, int sh, int sy)
{
    if (sy >= sh) sy = sh - 1;
    if (sy == rowAIdx) return rowA;
    if (sy == rowBIdx) return rowB;
    if (rowAIdx < rowBIdx) { hrow2x(src, sw, sy, rowA); rowAIdx = sy; return rowA; }
    hrow2x(src, sw, sy, rowB); rowBIdx = sy; return rowB;
}

static void push_scaled(const uint16_t *src, int sw, int sh)
{
    const int D = viewD;
    if (D != drawnD) {
        lcd.fillScreen(TFT_BLACK);
        drawnD = D;
    }
    if (sw != mapW || D != mapD) {
        for (int x = 0; x < D; x++) {
            xmap[x] = x * sw / D;
            float fx = (x + 0.5f) * sw / D - 0.5f;  // centre-aligned source position
            if (fx < 0) fx = 0;
            int i = (int)fx;
            if (i > sw - 1) i = sw - 1;
            xi[x] = i;
            xw[x] = (uint8_t)((fx - i) * 32.0f + 0.5f);
        }
        mapW = sw;
        mapD = D;
    }
    const bool twoX = D == 2 * sw && D == 2 * sh;
    const bool threeX = !twoX && sw == sh && (D == 3 * sw || D == 3 * sw + 1) && 3 * sw + 1 <= MAX_SRC * 2 + 2;
    rowAIdx = rowBIdx = -1;
    row32AIdx = row32BIdx = -1;
    // The CO5300 needs every write window to start on an even column/row and be an even size; odd windows render as
    // broken lines. So: even origin, and each band's span widened to even bounds (the extra pixels are drawn black).
    const int ox = ((lcd.width() - D) / 2) & ~1, oy = ((lcd.height() - D) / 2) & ~1;
    const float c = (D - 1) / 2.0f, R = D / 2.0f;
    lcd.startWrite();
    int bi = 0;
    bool pending = false;
    for (int y0 = 0; y0 < D; y0 += BAND) {
        int rows = D - y0 < BAND ? D - y0 : BAND;
        float yTop = y0, yBot = y0 + rows - 1;
        float dyb = (yTop <= c && yBot >= c) ? 0 : fminf(fabsf(yTop - c), fabsf(yBot - c));
        float hwb = dyb >= R ? 0 : sqrtf(R * R - dyb * dyb);
        int x0 = (int)floorf(c - hwb) - 1, x1 = (int)ceilf(c + hwb) + 2;
        if (x0 < 0) x0 = 0;
        if (x1 > D) x1 = D;
        x0 &= ~1;
        if (x1 & 1) x1 = (x1 + 1 <= D) ? x1 + 1 : x1 - 1;
        int w = x1 - x0;
        uint16_t *b = band_buf[bi];
        for (int r = 0; r < rows; r++) {
            const int y = y0 + r;
            uint16_t *dst = b + r * w;
            const float dy = y - c;
            const float hw = fabsf(dy) >= R ? -1.0f : sqrtf(R * R - dy * dy);
            if (hw < 0.0f) { memset(dst, 0, w * 2); continue; }
            const uint16_t *r0 = nullptr, *r1 = nullptr;
            const uint32_t *q0 = nullptr, *q1 = nullptr;
            uint32_t wy = 0;
            int k3 = 0;
            if (twoX) {
                r0 = srcRow2x(src, sw, sh, y >> 1);
                if (y & 1) r1 = srcRow2x(src, sw, sh, (y >> 1) + 1);
            } else if (threeX) {
                int j = y / 3;
                if (j > sh - 1) j = sh - 1;
                k3 = y - 3 * j;  // 0, 1, 2 (3 only for the repeated last row)
                if (k3 > 2) k3 = 0;
                r0 = srcRow3x(src, sw, sh, j);
                if (k3) r1 = srcRow3x(src, sw, sh, j + 1);
            } else {  // smooth any-ratio (e.g. 155 px -> 466 px circle, 3x)
                float fy = (y + 0.5f) * sh / D - 0.5f;
                if (fy < 0) fy = 0;
                int j = (int)fy;
                if (j > sh - 1) j = sh - 1;
                wy = (int)((fy - j) * 32.0f + 0.5f);
                q0 = srcRowN(src, sw, sh, j, D);
                q1 = srcRowN(src, sw, sh, j + 1, D);
            }
            int in0 = (int)ceilf(c - hw + 0.5f), in1 = (int)floorf(c + hw - 0.5f);
            if (in0 < x0) in0 = x0;
            if (in1 > x1 - 1) in1 = x1 - 1;
            const int e0 = in0 - 1, e1 = in1 + 1;
            for (int x = x0; x < e0 && x < x1; x++) dst[x - x0] = 0;
            for (int x = (e1 + 1 > x0 ? e1 + 1 : x0); x < x1; x++) dst[x - x0] = 0;
            if (twoX) {
                if (r1) for (int x = in0; x <= in1; x++) dst[x - x0] = bs16(avg565(r0[x], r1[x]));
                else    for (int x = in0; x <= in1; x++) dst[x - x0] = bs16(r0[x]);
            } else if (threeX) {
                if (k3 == 0)      for (int x = in0; x <= in1; x++) dst[x - x0] = bs16(r0[x]);
                else if (k3 == 1) for (int x = in0; x <= in1; x++) { uint16_t m = avg565(r0[x], r1[x]); dst[x - x0] = bs16(avg565(r0[x], m)); }
                else              for (int x = in0; x <= in1; x++) { uint16_t m = avg565(r0[x], r1[x]); dst[x - x0] = bs16(avg565(m, r1[x])); }
            } else {
                const uint32_t wb = wy, wa = 32 - wy;
                for (int x = in0; x <= in1; x++) dst[x - x0] = vblend(q0[x], q1[x], wa, wb);
            }
            const uint16_t ring = ringSwapped;
            if (ring) {  // listening / thinking: a coloured band just inside the circle edge
                const float Ri = R - RING_W;
                const float hwi = fabsf(dy) >= Ri ? -1.0f : sqrtf(Ri * Ri - dy * dy);
                int a1 = hwi < 0.0f ? in1 : (int)floorf(c - hwi);  // left band: in0..a1
                int b0 = hwi < 0.0f ? in1 + 1 : (int)ceilf(c + hwi);  // right band: b0..in1
                for (int x = in0; x <= a1 && x <= in1; x++) dst[x - x0] = ring;
                for (int x = (b0 > a1 + 1 ? b0 : a1 + 1); x <= in1; x++) dst[x - x0] = ring;
            }
            const int edges[2] = {e0, e1};
            for (int k = 0; k < 2; k++) {
                int x = edges[k];
                if (x < x0 || x >= x1) continue;
                float cov = hw - fabsf(x - c) + 0.5f;
                if (cov <= 0.0f) { dst[x - x0] = 0; continue; }
                uint16_t v;
                if (twoX) v = r1 ? avg565(r0[x], r1[x]) : r0[x];
                else if (threeX) {
                    uint16_t m = r1 ? avg565(r0[x], r1[x]) : r0[x];
                    v = k3 == 0 ? r0[x] : (k3 == 1 ? avg565(r0[x], m) : avg565(m, r1[x]));
                } else v = bs16(vblend(q0[x], q1[x], 32 - wy, wy));
                if (ring) v = bs16(ring);
                dst[x - x0] = bs16(cov < 1.0f ? dim565(v, (int)(cov * 256)) : v);
            }
        }
        if (pending) lcd.waitDMA();
        lcd.pushImageDMA(ox + x0, oy + y0, w, rows, (const lgfx::swap565_t *)b);
        pending = true;
        bi ^= 1;
    }
    lcd.waitDMA();
    lcd.endWrite();
}

// ---------------------------------------------------------------------------------------------------------------
// Pipeline: JPEG slots -> decode task -> frame buffers -> display task
// ---------------------------------------------------------------------------------------------------------------
// The lip-sync delay is applied to the compressed JPEGs (about 4 KB each), not to decoded frames: a 400 ms delay at
// 15 fps keeps ~6 JPEGs waiting, which a deep slot ring handles, whereas holding decoded frames in the only two
// frame buffers capped the display at ~6 fps and made the real delay erratic.
static const int JPEG_SLOTS = 24;
static const size_t JPEG_MAX = 32 * 1024;
static const int DECODE_LEAD_MS = 30;  // start decoding this long before a frame's show time (decode is ~15-20 ms)
struct JpegSlot { uint8_t *data; size_t len; uint32_t seq, tms, arr; };
struct FbSlot { uint16_t *px; int w, h; uint32_t seq, tms, show; };
static JpegSlot jslots[JPEG_SLOTS];
static FbSlot fbs[2];
static QueueHandle_t jFree, jFull, fFree, fFull;
static JPEGDEC jpeg;
static volatile int playoutMs = 200;
static volatile bool reanchor = false;

static volatile uint32_t cntShown, cntDrop, cntLost, cntPushUs, cntDecUs, cntDecoded;
static volatile uint32_t lastFrameMs = 0;
static volatile uint32_t lastSeqIn = 0;
static volatile bool haveSeq = false;

static int noDraw(JPEGDRAW *) { return 1; }

extern "C" void video_on_frame(const uint8_t *p, size_t n)
{
    if (!video_active) return;
    if (n <= 12 || n - 12 > JPEG_MAX) return;
    uint32_t seq, tms;
    memcpy(&seq, p, 4);
    memcpy(&tms, p + 4, 4);
    if (haveSeq) {
        int32_t d = (int32_t)(seq - lastSeqIn);
        if (d < -30) {
            // Far behind: the agent restarted its numbering (e.g. we reconnected after a Wi-Fi drop). Follow it,
            // otherwise every new frame would look "old" and be dropped forever.
            reanchor = true;
        } else if (d <= 0) {
            cntDrop++;  // a late duplicate / out-of-order frame: skip
            return;
        } else {
            cntLost += d - 1;
        }
    }
    lastSeqIn = seq;
    haveSeq = true;
    int ji;
    if (xQueueReceive(jFree, &ji, 0) != pdTRUE) {
        if (xQueueReceive(jFull, &ji, 0) != pdTRUE) { cntDrop++; return; }  // decoder far behind: drop the oldest
        cntDrop++;
    }
    JpegSlot &s = jslots[ji];
    memcpy(s.data, p + 12, n - 12);
    s.len = n - 12;
    s.seq = seq;
    s.tms = tms;
    s.arr = now_ms();
    xQueueSend(jFull, &ji, 0);
}

// Show time for each frame = (its agent-side timestamp mapped onto our clock at arrival) + playout delay.
// The mapping is anchored on arrival: re-anchored after a gap (new reply), when the delay is changed, when frames start
// arriving clearly sooner than the anchor predicts (the anchor was set on a late frame), or when they arrive so late
// that they'd be shown way past their slot (network jitter bigger than the delay).
static void decode_task(void *)
{
    int ji, fi;
    bool based = false;
    uint32_t baseLocal = 0, baseRemote = 0, lastArr = 0;
    for (;;) {
        xQueueReceive(jFull, &ji, portMAX_DELAY);
        JpegSlot &j = jslots[ji];
        if (reanchor) { reanchor = false; based = false; }
        if (!based || (int32_t)(j.tms - baseRemote) < 0 || j.arr - lastArr > 1000) based = false;
        lastArr = j.arr;
        int32_t target = (int32_t)playoutMs;
        if (based) {
            int32_t slack = (int32_t)(baseLocal + (j.tms - baseRemote) - j.arr);  // how long after arrival it shows
            if (slack > target + 30 || slack < target - 250) based = false;
        }
        if (!based) {
            based = true;
            baseLocal = j.arr + target;
            baseRemote = j.tms;
        }
        uint32_t show = baseLocal + (j.tms - baseRemote);
        int32_t wait = (int32_t)(show - DECODE_LEAD_MS - now_ms());
        if (wait > 0) vTaskDelay(pdMS_TO_TICKS(wait < 1000 ? wait : 1000));
        // Already late and a newer frame is waiting: skip without decoding.
        if ((int32_t)(now_ms() - show) > 80 && uxQueueMessagesWaiting(jFull) > 0) {
            cntDrop++;
            xQueueSend(jFree, &ji, portMAX_DELAY);
            continue;
        }
        xQueueReceive(fFree, &fi, portMAX_DELAY);
        FbSlot &f = fbs[fi];
        bool ok = false;
        if (jpeg.openRAM(j.data, (int)j.len, noDraw)) {
            int w = jpeg.getWidth(), h = jpeg.getHeight();
            if (w <= MAX_SRC && h <= MAX_SRC) {
                jpeg.setPixelType(RGB565_BIG_ENDIAN);
                jpeg.setFramebuffer(f.px);
                int64_t t0 = esp_timer_get_time();
                ok = jpeg.decode(0, 0, 0) == 1;
                cntDecUs += (uint32_t)(esp_timer_get_time() - t0);
                cntDecoded++;
                f.w = w; f.h = h; f.seq = j.seq; f.tms = j.tms; f.show = show;
            }
            jpeg.close();
        }
        xQueueSend(jFree, &ji, portMAX_DELAY);
        if (ok) xQueueSend(fFull, &fi, portMAX_DELAY);
        else { cntDrop++; xQueueSend(fFree, &fi, portMAX_DELAY); }
    }
}

static void display_task(void *)
{
    int fi;
    for (;;) {
        xQueueReceive(fFull, &fi, portMAX_DELAY);
        FbSlot &f = fbs[fi];
        int32_t wait = (int32_t)(f.show - now_ms());
        if (wait > 0) vTaskDelay(pdMS_TO_TICKS(wait < 200 ? wait : 200));
        xSemaphoreTake(lcd_mtx, portMAX_DELAY);
        if (!video_active) {  // another mode has the screen: hand the buffer back without drawing
            xSemaphoreGive(lcd_mtx);
            xQueueSend(fFree, &fi, portMAX_DELAY);
            continue;
        }
        int64_t t0 = esp_timer_get_time();
        push_scaled(f.px, f.w, f.h);
        cntPushUs += (uint32_t)(esp_timer_get_time() - t0);
        xSemaphoreGive(lcd_mtx);
        xQueueSend(fFree, &fi, portMAX_DELAY);
        cntShown++;
        lastFrameMs = now_ms();
    }
}

// The avatar's status between frames, in Keenan's setup style: the disc, the thin ring, a serif headline and a mono
// line. It draws straight to the panel (callers include LiveKit's tasks, and ui_present() needs this lock), so text
// is drawn over an explicit background colour: the panel can't be read back for blending.
extern "C" void video_status(const char *line1, const char *line2, int force)
{
    if (!video_active) return;  // another carousel mode owns the screen
    if (!force && now_ms() - lastFrameMs < 1500) return;  // the avatar is on screen: don't cover it
    char head[40];
    snprintf(head, sizeof head, "%s", line1 ? line1 : "");
    if (head[0] >= 'a' && head[0] <= 'z') head[0] -= 32;
    const int cx = lcd.width() / 2, cy = lcd.height() / 2;
    xSemaphoreTake(lcd_mtx, portMAX_DELAY);
    lcd.startWrite();
    lcd.fillScreen(UI_INK);
    lcd.drawCircle(cx, cy, 221, UI_RING);
    lcd.drawCircle(cx, cy, 220, UI_RING);
    drawnD = 0;
    lcd.setTextDatum(middle_center);
    lcd.setTextSize(1);
    static const ui_font_t heads[] = { UF_SERIF_53, UF_SERIF_48, UF_SERIF_36 };
    for (ui_font_t f : heads) {  // the biggest headline that fits inside the ring
        lcd.setFont(ui_font_ptr(f));
        if (lcd.textWidth(head) <= 360 || f == UF_SERIF_36) break;
    }
    lcd.setTextColor(UI_PAPER, UI_INK);
    lcd.drawString(head, cx, cy - 15);
    lcd.setFont(ui_font_ptr(UF_MONO_17));
    lcd.setTextColor(UI_N300, UI_INK);
    if (line2 && *line2) lcd.drawString(line2, cx, cy + 33);
    lcd.endWrite();
    xSemaphoreGive(lcd_mtx);
}

extern "C" void video_set_ring(int mode)
{
    static const uint16_t colors[] = { 0, 0x07E8 /* green: listening */, 0xFD20 /* amber: thinking */ };
    ringSwapped = (mode > 0 && mode < 3) ? bs16(colors[mode]) : 0;
}

extern "C" int video_showing(void) { return now_ms() - lastFrameMs < 1500; }

extern "C" void video_reset_stream(void)
{
    haveSeq = false;
    reanchor = true;
}

extern "C" void video_set_playout(int ms)
{
    playoutMs = ms;
    reanchor = true;
}

extern "C" void video_take_stats(uint32_t *shown, uint32_t *dropped, uint32_t *lost, float *draw_ms, float *dec_ms)
{
    uint32_t s = cntShown, d = cntDecoded;
    *shown = s;
    *dropped = cntDrop;
    *lost = cntLost;
    *draw_ms = s ? cntPushUs / 1000.0f / s : 0;
    *dec_ms = d ? cntDecUs / 1000.0f / d : 0;
    cntShown = cntDrop = cntLost = cntPushUs = cntDecUs = cntDecoded = 0;
}

extern "C" void video_init(int playout_ms, int view_px)
{
    playoutMs = playout_ms;
    viewD = (view_px > OUT ? OUT : (view_px < 120 ? 120 : view_px)) & ~1;
    lcd_mtx = xSemaphoreCreateMutex();
    if (!lcd.init()) ESP_LOGE(TAG, "display init failed");
    lcd.setBrightness(200);
    lcd.fillScreen(TFT_BLACK);

    band_buf[0] = (uint16_t *)heap_caps_malloc(OUT * BAND * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    band_buf[1] = (uint16_t *)heap_caps_malloc(OUT * BAND * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    rowA = (uint16_t *)heap_caps_malloc((MAX_SRC * 2 + 2) * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    rowB = (uint16_t *)heap_caps_malloc((MAX_SRC * 2 + 2) * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    row32A = (uint32_t *)heap_caps_malloc(OUT * 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    row32B = (uint32_t *)heap_caps_malloc(OUT * 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    for (auto &j : jslots) j.data = (uint8_t *)heap_caps_malloc(JPEG_MAX, MALLOC_CAP_SPIRAM);
    for (auto &f : fbs) f.px = (uint16_t *)heap_caps_malloc(FB_SIDE * FB_SIDE * 2, MALLOC_CAP_SPIRAM);
    jFree = xQueueCreate(JPEG_SLOTS, sizeof(int));
    jFull = xQueueCreate(JPEG_SLOTS, sizeof(int));
    fFree = xQueueCreate(2, sizeof(int));
    fFull = xQueueCreate(2, sizeof(int));
    for (int i = 0; i < JPEG_SLOTS; i++) xQueueSend(jFree, &i, 0);
    for (int i = 0; i < 2; i++) xQueueSend(fFree, &i, 0);
    // Priorities above LiveKit's mic encoder (aenc_0: 10, pinned to core 1) but below its network tasks (15-18) and Wi-Fi.
    // At 3/4 the encoder pre-empted every draw: 41-59 ms per frame instead of ~30, so the mouth landed late (11 Nov 2026).
    // Both tasks sleep until a frame is due, so they can't starve the encoder for long.
    xTaskCreatePinnedToCore(decode_task, "jpgdec", 8192, nullptr, 11, nullptr, 0);  // decode on core 0, draw on core 1
    xTaskCreatePinnedToCore(display_task, "display", 6144, nullptr, 12, nullptr, 1);
    ESP_LOGI(TAG, "display %dx%d ready, circle %d px, playout %d ms", (int)lcd.width(), (int)lcd.height(), viewD,
             playoutMs);
    video_status("StopWatch", "connecting...", 1);
}

// ---------------------------------------------------------------------------------------------------------------
// Sharing the screen with the carousel UI (ui.cpp, app.c)
// ---------------------------------------------------------------------------------------------------------------
extern "C" void video_set_active(int on)
{
    xSemaphoreTake(lcd_mtx, portMAX_DELAY);  // waits for a frame being drawn to finish
    video_active = on != 0;
    drawnD = 0;          // the next frame clears the screen first
    lastFrameMs = 0;     // status text may show until the first frame arrives
    ringSwapped = 0;
    xSemaphoreGive(lcd_mtx);
}

extern "C" int video_is_active(void) { return video_active; }
extern "C" void video_lock(void) { xSemaphoreTake(lcd_mtx, portMAX_DELAY); }
extern "C" void video_unlock(void) { xSemaphoreGive(lcd_mtx); }
lgfx::LGFX_Device &video_lcd(void) { return lcd; }

// The display task's two internal DMA bands (OUT x BAND x 2 B each). ui.cpp borrows them to push its canvas: it only
// draws while video is inactive and holds lcd_mtx, and the display task only touches them under the same mutex.
extern "C" uint16_t *video_band(int i, size_t *bytes)
{
    if (bytes) *bytes = OUT * BAND * 2;
    return (i == 0 || i == 1) ? band_buf[i] : nullptr;
}

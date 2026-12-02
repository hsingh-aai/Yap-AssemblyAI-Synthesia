// The simulated glass: the SDL panel video.cpp draws on (see include/lgfx/v1/panel/Panel_CO5300.hpp), a round watch
// face around it in the window, and reading the screen back for PNGs.

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vector>

#include "lgfx/v1/panel/Panel_CO5300.hpp"
#include "video.h"
#include "video_lcd.hpp"

#include "sim.h"

static const int SIDE = 468;        // panel
static const float GLASS_R = 233;   // visible circle (466 px), as ui.cpp
static const float GLASS_C = 234;   // its centre (ui_cx / ui_cy)

// ---------------------------------------------------------------------------------------------------------------
// Window frame: a watch face drawn over the panel, transparent inside the glass (Panel_sdl's frame image: RGBA,
// one uint32 per pixel as R<<24 | G<<16 | B<<8 | A)
// ---------------------------------------------------------------------------------------------------------------
static const int FRAME = 540, INNER = (FRAME - SIDE) / 2;
static uint32_t frame_px[FRAME * FRAME];

static uint32_t rgba(int r, int g, int b, int a) { return (uint32_t)r << 24 | (uint32_t)g << 16 | (uint32_t)b << 8 | (uint32_t)a; }

static void build_frame(void)
{
    const float c = INNER + GLASS_C;  // glass centre in frame pixels
    for (int y = 0; y < FRAME; y++) {
        for (int x = 0; x < FRAME; x++) {
            float d = hypotf(x + 0.5f - c, y + 0.5f - c);
            uint32_t v;
            if (d < GLASS_R - 0.5f) v = 0;                                   // the glass: show the panel
            else if (d < GLASS_R + 0.5f) v = rgba(8, 8, 9, (int)((d - GLASS_R + 0.5f) * 255));  // soft edge
            else if (d < GLASS_R + 14) v = rgba(8, 8, 9, 255);                // black bezel
            else if (d < GLASS_R + 24) {                                      // case ring, lit from the top
                float k = 0.5f + 0.5f * (c - (y + 0.5f)) / d;
                int g = 52 + (int)(40 * k);
                v = rgba(g, g, g + 6, 255);
            } else v = rgba(26, 26, 30, 255);                                 // desk
            frame_px[y * FRAME + x] = v;
        }
    }
}

lgfx::sim::Panel_CO5300_sim *lgfx::sim::Panel_CO5300_sim::instance = nullptr;

lgfx::sim::Panel_CO5300_sim::Panel_CO5300_sim(void)
{
    instance = this;
    build_frame();
    setWindowTitle("Yap watch sim");
    setFrameImage(frame_px, FRAME, FRAME, INNER, INNER);
    setScaling(2, 2);  // Panel_sdl maps one panel pixel to one device pixel; 2 makes it 540 pt on a Retina screen
}

// ---------------------------------------------------------------------------------------------------------------
// Reading the screen
// ---------------------------------------------------------------------------------------------------------------
extern "C" void sim_screen_rgb(uint8_t *rgb)
{
    std::vector<lgfx::rgb888_t> px(SIDE * SIDE);
    video_lock();  // whole pushes only: ui_present() and the video task hold this while they write the panel
    video_lcd().readRect(0, 0, SIDE, SIDE, px.data());
    video_unlock();
    for (int y = 0; y < SIDE; y++) {
        for (int x = 0; x < SIDE; x++) {
            const lgfx::rgb888_t &p = px[y * SIDE + x];
            float d = hypotf(x + 0.5f - GLASS_C, y + 0.5f - GLASS_C);
            float k = d <= GLASS_R - 0.5f ? 1.0f : d >= GLASS_R + 0.5f ? 0.0f : GLASS_R + 0.5f - d;  // the round glass
            uint8_t *o = rgb + (y * SIDE + x) * 3;
            o[0] = (uint8_t)(p.r * k);
            o[1] = (uint8_t)(p.g * k);
            o[2] = (uint8_t)(p.b * k);
        }
    }
}

extern "C" bool sim_screen_png(const char *path)
{
    std::vector<uint8_t> rgb(SIDE * SIDE * 3);
    sim_screen_rgb(rgb.data());
    M5Canvas cv;
    cv.setColorDepth(24);
    if (!cv.createSprite(SIDE, SIDE)) return false;
    for (int y = 0; y < SIDE; y++)
        for (int x = 0; x < SIDE; x++) {
            const uint8_t *p = &rgb[(y * SIDE + x) * 3];
            cv.drawPixel(x, y, lgfx::color888(p[0], p[1], p[2]));
        }
    size_t len = 0;
    void *png = cv.createPng(&len, 0, 0, SIDE, SIDE);
    if (!png) return false;
    FILE *f = fopen(path, "wb");
    bool ok = f && fwrite(png, 1, len, f) == len;
    if (f) fclose(f);
    free(png);
    return ok;
}

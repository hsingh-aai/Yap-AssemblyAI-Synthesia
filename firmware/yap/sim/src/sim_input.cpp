// input.h for the simulator: the same events input.c posts (buttons, taps, power), from the keyboard and mouse in
// the window, or from a scenario when headless.

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "input.h"

#include "lgfx/v1/panel/Panel_CO5300.hpp"
#include "sim.h"

static const char *TAG = "sim_input";
static QueueHandle_t q;
static volatile bool a_held, b_held;

extern "C" void sim_input_post(int kind, int x, int y)
{
    if (!q) return;
    if (kind == IN_A_DOWN) a_held = true;
    if (kind == IN_A_UP) a_held = false;
    if (kind == IN_B_DOWN) b_held = true;
    if (kind == IN_B_UP) b_held = false;
    input_event_t ev = { (input_kind_t)kind, (int16_t)x, (int16_t)y };
    if (xQueueSend(q, &ev, 0) != pdTRUE) ESP_LOGW(TAG, "event queue full, dropped %d", kind);
}

extern "C" void input_init(void)
{
    if (!q) q = xQueueCreate(16, sizeof(input_event_t));
}

extern "C" bool input_next(input_event_t *ev, uint32_t timeout_ms)
{
    return q && xQueueReceive(q, ev, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

extern "C" const char *input_touch_chip(void) { return "mouse"; }
extern "C" bool input_both_held(void) { return a_held && b_held; }

// ---------------------------------------------------------------------------------------------------------------
// Window: keys arrive as emulated GPIOs (Panel_sdl maps key codes to pins, sim_main.cpp sets the map), the mouse as
// the SDL panel's touch point. Polled every 10 ms, like input.c polls the real buttons.
// ---------------------------------------------------------------------------------------------------------------
enum { PIN_B = 1, PIN_A = 2, PIN_HOME = 3, PIN_SHOT = 4, PIN_FAIL = 5, PIN_POWER = 6 };

extern "C" void sim_input_poll_sdl(void)
{
    bool was[8] = {};
    bool t_down = false;
    int t_x0 = 0, t_y0 = 0, t_x = 0, t_y = 0, shots = 0;
    int64_t t_start = 0;
    for (;;) {
        usleep(10000);
        bool now[8];
        for (int p = 1; p <= PIN_POWER; p++) now[p] = !lgfx::gpio_in(p);  // a held key pulls its pin low
        if (now[PIN_A] != was[PIN_A]) sim_input_post(now[PIN_A] ? IN_A_DOWN : IN_A_UP, 0, 0);
        if (now[PIN_B] != was[PIN_B]) sim_input_post(now[PIN_B] ? IN_B_DOWN : IN_B_UP, 0, 0);
        if (now[PIN_HOME] != was[PIN_HOME]) {  // both buttons at once
            sim_input_post(now[PIN_HOME] ? IN_A_DOWN : IN_A_UP, 0, 0);
            sim_input_post(now[PIN_HOME] ? IN_B_DOWN : IN_B_UP, 0, 0);
        }
        if (now[PIN_POWER] && !was[PIN_POWER]) sim_input_post(IN_POWER_OFF, 0, 0);
        if (now[PIN_FAIL] && !was[PIN_FAIL]) {
            sim_knobs.fail_next = true;
            ESP_LOGW(TAG, "the next service started will fail (F)");
        }
        if (now[PIN_SHOT] && !was[PIN_SHOT]) {
            char path[1024];
            snprintf(path, sizeof path, "%s/shot_%02d.png", SIM_OUT_DIR, ++shots);
            bool ok = sim_screen_png(path);
            ESP_LOGI(TAG, "screenshot %s%s", path, ok ? "" : " FAILED");
        }
        for (int p = 1; p <= PIN_POWER; p++) was[p] = now[p];

        // Mouse: a tap is down and up within 600 ms, moved less than 40 px (input.c's rule)
        lgfx::touch_point_t tp;
        bool down = lgfx::sim::Panel_CO5300_sim::instance &&
                    lgfx::sim::Panel_CO5300_sim::instance->getTouchRaw(&tp, 1) && tp.x >= 0 && tp.y >= 0 &&
                    tp.x < 468 && tp.y < 468;
        if (down) {
            if (!t_down) {
                t_down = true;
                t_start = esp_timer_get_time();
                t_x0 = tp.x;
                t_y0 = tp.y;
            }
            t_x = tp.x;
            t_y = tp.y;
        } else if (t_down) {
            t_down = false;
            int64_t held_ms = (esp_timer_get_time() - t_start) / 1000;
            if (held_ms < 600 && abs(t_x - t_x0) < 40 && abs(t_y - t_y0) < 40) {
                ESP_LOGI(TAG, "INPUT tap x=%d y=%d", t_x0, t_y0);
                sim_input_post(IN_TAP, t_x0, t_y0);
            }
        }
    }
}

// The carousel. One task owns the UI: it turns raw input into mode changes and pokes, and ticks the current mode.

#include "app.h"
#include "board.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ui.h"

static const char *TAG = "app";

static const app_mode_t *const modes[MODE_COUNT] = {
    [MODE_BLURT] = &mode_blurt, [MODE_NOTES] = &mode_notes, [MODE_AVATAR] = &mode_avatar,
    [MODE_WIFI] = &mode_wifi,   [MODE_STATUS] = &mode_status, [MODE_LOG] = &mode_log,
};
static int cur = 0;
static bool modal = false;

void app_set_modal(bool on) { modal = on; }

void app_present(void)
{
    ui_mode_dots(cur, MODE_COUNT);
    ui_present();
}

static void log_mem(const char *what)
{
    // On the Log screen: "enter Dictation" with the free internal RAM in its own column (the summary has the rest).
    ui_log("%s %s\t%uK", what, modes[cur]->name, (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    ESP_LOGI(TAG, "APP mem int %uK min %uK, psram %uK", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    ESP_LOGI(TAG, "APP mem largest internal block %u B, app stack free %u B",
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

static void switch_to(int next)
{
    int64_t t0 = esp_timer_get_time();
    if (modes[cur]->leave) modes[cur]->leave();
    int left_ms = (int)((esp_timer_get_time() - t0) / 1000);
    if (left_ms > 50) ESP_LOGI(TAG, "APP leave %s took %d ms", modes[cur]->name, left_ms);
    cur = next;
    modal = false;
    log_mem("enter");
    modes[cur]->enter();
}

// Power button double-clicked: stop the mode (leaves an avatar room, stops audio), say goodbye, cut the power.
static void power_off(void)
{
    if (modes[cur]->leave) modes[cur]->leave();
    ui_clear();
    ui_caption("POWER");
    ui_title("Turning off", UI_PAPER);
    ui_status("click the power button to turn on", UI_N300);
    ui_present();
    vTaskDelay(pdMS_TO_TICKS(600));
    board_power_off();
    vTaskDelay(pdMS_TO_TICKS(2000));
    // Still here: the power chip didn't cut the power.
    ESP_LOGW(TAG, "POWER still on 2 s after the shutdown command");
    ui_log("power: shutdown didn't take");
    modal = false;
    modes[cur]->enter();
}

static void app_task(void *arg)
{
    modes[cur]->enter();
    bool chord = false;          // both buttons went down together: swallow the releases
    bool a_down = false, b_down = false;
    for (;;) {
        input_event_t in;
        if (input_next(&in, 20)) {
            static const char *names[] = { "A down", "A up", "B down", "B up", "tap", "power off" };
            ESP_LOGI(TAG, "APP input %s (mode %s)", in.kind <= IN_POWER_OFF ? names[in.kind] : "?", modes[cur]->name);
            if (in.kind == IN_POWER_OFF) {
                power_off();
                continue;
            }
            app_event_t ev = { .kind = in.kind, .x = in.x, .y = in.y };
            if (in.kind == IN_A_DOWN) a_down = true;
            if (in.kind == IN_B_DOWN) b_down = true;
            if (in.kind == IN_A_UP) a_down = false;
            if (in.kind == IN_B_UP) b_down = false;

            if (!chord && a_down && b_down) {
                chord = true;
                ui_log("home");
                switch_to(0);
                continue;
            }
            if (chord) {
                if (!a_down && !b_down) chord = false;  // both released: back to normal
                continue;
            }
            // Raw events first (the avatar mode needs yellow down/up for push-to-talk).
            if ((in.kind != IN_B_UP || modal) && modes[cur]->event) modes[cur]->event(&ev);
            if (in.kind == IN_B_UP && !modal) {
                switch_to((cur + 1) % MODE_COUNT);
            } else if (in.kind == IN_A_UP || in.kind == IN_TAP) {
                app_event_t poke = { .kind = APP_POKE, .x = in.kind == IN_TAP ? in.x : -1, .y = in.kind == IN_TAP ? in.y : -1 };
                if (modes[cur]->event) modes[cur]->event(&poke);
            }
        }
        if (modes[cur]->tick) modes[cur]->tick();
    }
}

void app_run(app_mode_id_t start_mode)
{
    cur = start_mode < MODE_COUNT ? start_mode : 0;
    // Internal-RAM stack: modes write NVS (flash), which a PSRAM stack can't do.
    xTaskCreatePinnedToCore(app_task, "app", 8192, NULL, 5, NULL, 1);
}

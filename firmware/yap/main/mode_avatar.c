// Avatar mode: the live Synthesia avatar in the builder's LiveKit room (example.c + video.cpp).
//
// Resting face: "tap to start". Starting joins a fresh room (one room pass) and hands the screen to video.cpp.
// While live: hold yellow to talk (push-to-talk); yellow or a tap wakes a room that went to sleep. Leaving the mode
// (blue, or yellow + blue for home) closes the room, so the agent and avatar stop and the mic is free for other modes.
// Starting only on a tap (not on arrival) means walking past this mode in the carousel doesn't use up a room pass.

#include "esp_log.h"
#include "esp_timer.h"

#include "app.h"
#include "audio.h"
#include "media.h"
#include "board.h"
#include "example.h"
#include "ui.h"
#include "video.h"

static enum { IDLE, LIVE } state = IDLE;

// Keenan's Avatar screen (Figma 1621:337): the invitation in two lines, a waveform, how to talk.
static void draw_idle(void)
{
    ui_clear();
    ui_caption("AVATAR");
    if (!example_configured()) {
        ui_title("Not set up", UI_PAPER);
        ui_status("run setup on the Mac", UI_N300);
        app_present();
        return;
    }
    ui_draw_text(UF_SERIF_48, "Talk to the", ui_cx(), ui_fig(75.5f), UI_PAPER, UI_CENTER, 0);
    ui_draw_text(UF_SERIF_48, "avatar", ui_cx(), ui_fig(102.5f), UI_PAPER, UI_CENTER, 0);
    static const uint8_t bars[15] = { 4, 7, 11, 16, 9, 6, 13, 19, 12, 7, 15, 10, 5, 8, 4 };
    for (int i = 0; i < 15; i++) {
        const float x = 86 + 5 * i, h = bars[i];
        ui_fill_rrect(ui_fig(x), ui_fig(137.5f - h / 2), ui_figs(2), ui_figs(h), 2, i % 2 ? UI_N300 : UI_N100);
    }
    ui_draw_text(UF_MONO_17, "hold yellow to talk", ui_cx(), ui_fig(164.4f), UI_N300, UI_CENTER, 0);
    ui_hint(UI_HINT_SELECT, UI_MUTED);
    app_present();
}

static void start(void)
{
    if (!example_configured()) return;
    ui_log("avatar: starting");
    audio_stop();  // the room's pipelines need the codec (other modes stop it on leave; this is a safety net)
    video_set_active(1);  // video.cpp owns the screen from here (status text, then frames)
    board_set_speaker_amp(true);
    state = LIVE;
    if (!example_join()) ui_log("avatar: join failed");
}

static void enter(void)
{
    state = IDLE;
    draw_idle();
}

static void leave(void)
{
    if (state != LIVE) return;
    int64_t t0 = esp_timer_get_time();
    leave_room();
    // LiveKit closes the mic when the room ends but leaves the renderer's playback device marked open, and re-opening an
    // "open" device doesn't re-enable the shared codec. Reset it so the next owner (audio.c, or the next room) starts clean.
    av_render_reset(media_get_renderer());
    board_set_speaker_amp(false);  // no hiss from the idle codec in the other modes
    video_set_active(0);
    state = IDLE;
    ui_log("avatar leave %d ms", (int)((esp_timer_get_time() - t0) / 1000));
}

static void event(const app_event_t *ev)
{
    if (state == IDLE) {
        if (ev->kind == APP_POKE) start();
        return;
    }
    if (ev->kind == IN_A_DOWN) example_ptt(true);
    else if (ev->kind == IN_A_UP) example_ptt(false);
    else if (ev->kind == IN_TAP && !example_room_open()) example_ptt(true);  // a tap wakes a sleeping room too
}

static void tick(void)
{
    if (state == LIVE) example_service();
}

const app_mode_t mode_avatar = { "Avatar", "talk to a live Synthesia avatar", enter, leave, event, tick };

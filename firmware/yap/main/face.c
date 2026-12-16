// Keenan's character faces: find a state's frames, draw them, and play the in-betweens back and forth.

#include "face.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "ui.h"

static const char *TAG = "face";

static const char *const WHO[] = { "blurt", "scrib" };
static const char *const STATE[] = { "idle", "listening", "writing", "ready", "nothing" };

// How each state moves: the pause on each key frame, and the time per in-between (5 of them: ~0.2 s a sweep).
// Scrib's "summarizing" slider barely pauses: it's a loader.
static const struct { int hold_ms, step_ms; } TIMING[] = {
    [FACE_IDLE]      = { 1400, 45 },
    [FACE_LISTENING] = {  600, 45 },
    [FACE_WRITING]   = {  160, 60 },
    [FACE_READY]     = { 1200, 45 },
    [FACE_NOTHING]   = { 1000, 50 },
};

static const face_jpg_t *find(face_who_t who, face_state_t state, int k)
{
    char name[40];
    snprintf(name, sizeof name, "%s_%s_%d", WHO[who], STATE[state], k);
    for (const face_jpg_t *f = face_jpgs; f->name; f++)
        if (!strcmp(f->name, name)) return f;
    return NULL;
}

static void timed(const char *what, int64_t t0)
{
    static int n;  // the first few draws report their cost in the log
    if (n < 8) {
        n++;
        ESP_LOGI(TAG, "FACE %s in %d ms", what, (int)((esp_timer_get_time() - t0) / 1000));
    }
}

// The whole face at the current step: base, the step's patch, the overlay; pushed in full.
static void draw_full(face_anim_t *a)
{
    int64_t t0 = esp_timer_get_time();
    if (!a->frame[0] || !ui_face(a->frame[0]->data, a->frame[0]->len)) {  // the face covers the canvas; else clear
        ui_clear();
        ESP_LOGW(TAG, "no face for this state");
    }
    const face_jpg_t *p = a->step > 0 ? a->frame[a->step] : NULL;
    if (p) ui_face_patch(p->data, p->len, p->x, p->y, &a->pw, &a->ph);
    if (a->overlay) a->overlay();
    if (a->overlay_steps && a->step == 0 && a->pw) ui_face_overlay_grab(a->px, a->py, a->pw, a->ph);
    ui_present();  // no carousel dots: they'd sit on the rim lettering
    timed(a->frame[0] ? a->frame[0]->name : "?", t0);
}

static void start(face_anim_t *a, face_who_t who, face_state_t state, void (*overlay)(void), bool steps, bool still)
{
    memset(a, 0, sizeof *a);
    a->who = who;
    a->state = state;
    a->overlay = overlay;
    a->overlay_steps = overlay && steps;
    a->still = still;
    a->steps = 1;
    a->frame[0] = find(who, state, 0);
    if (!a->frame[0]) ESP_LOGE(TAG, "no face %s_%s", WHO[who], STATE[state]);
    bool all = true;
    for (int k = 1; k < FACE_STEPS; k++) all &= (a->frame[k] = find(who, state, k)) != NULL;
    if (all) {  // every patch of a state shares one rectangle (the tool makes them so); its size comes on first draw
        a->steps = FACE_STEPS;
        a->px = a->frame[1]->x;
        a->py = a->frame[1]->y;
        if (a->overlay_steps && !ui_face_patch_size(a->frame[1]->data, a->frame[1]->len, &a->pw, &a->ph))
            a->pw = a->ph = 0;
    }
    a->dir = 1;
    a->hold_ms = TIMING[state].hold_ms;
    a->step_ms = TIMING[state].step_ms;
    a->next_us = esp_timer_get_time() + (int64_t)a->hold_ms * 1000;
    a->on = true;
    draw_full(a);
}

void face_show(face_anim_t *a, face_who_t who, face_state_t state, void (*overlay)(void))
{
    start(a, who, state, overlay, false, false);
}

void face_show_labeled(face_anim_t *a, face_who_t who, face_state_t state, void (*overlay)(void))
{
    start(a, who, state, overlay, true, false);
}

void face_show_still(face_anim_t *a, face_who_t who, face_state_t state) { start(a, who, state, NULL, false, true); }

bool face_tick(face_anim_t *a, int64_t now_us)
{
    if (!a->on || a->still || a->steps < 2 || now_us < a->next_us) return false;
    int64_t t0 = esp_timer_get_time();
    a->step += a->dir;
    if (a->step == 0) {  // back on the first key frame: the base itself
        if (a->pw && !ui_face_restore(a->px, a->py, a->pw, a->ph)) {
            draw_full(a);  // no cached base to copy from: draw it all
            a->dir = 1;
            a->next_us = now_us + (int64_t)a->hold_ms * 1000;
            return true;
        }
    } else {
        const face_jpg_t *p = a->frame[a->step];
        ui_face_patch(p->data, p->len, p->x, p->y, &a->pw, &a->ph);
    }
    if (a->pw && a->overlay_steps) ui_face_overlay_put();  // the step covered part of the overlay: put it back
    if (a->pw) ui_face_present(a->px, a->py, a->pw, a->ph);
    bool at_key = a->step == 0 || a->step == a->steps - 1;
    if (at_key) a->dir = -a->dir;
    a->next_us = now_us + (int64_t)(at_key ? a->hold_ms : a->step_ms) * 1000;
    timed(a->frame[a->step] ? a->frame[a->step]->name : "step", t0);
    return true;
}

void face_redraw(face_anim_t *a)
{
    if (a->on) draw_full(a);
}

void face_off(face_anim_t *a) { a->on = false; }

void face_leave(face_anim_t *a)
{
    a->on = false;
    ui_face_forget();
}

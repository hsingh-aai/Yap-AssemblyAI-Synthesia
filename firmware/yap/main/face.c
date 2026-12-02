// Keenan's character faces: pick the JPEG for (who, state, frame), draw it full screen, flip frames on a timer.

#include "face.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "ui.h"

static const char *TAG = "face";

static const char *const WHO[] = { "blurt", "scrib" };
static const char *const STATE[] = { "idle", "listening", "writing", "ready", "nothing" };

static const face_jpg_t *find(face_who_t who, face_state_t state, int frame)
{
    char name[32];
    snprintf(name, sizeof name, "%s_%s_%d", WHO[who], STATE[state], frame & 1);
    for (const face_jpg_t *f = face_jpgs; f->name; f++)
        if (!strcmp(f->name, name)) return f;
    ESP_LOGE(TAG, "no face %s", name);
    return NULL;
}

static void draw(face_anim_t *a)
{
    static int timed;  // the first few draws report their cost (decode + overlay + push) in the log
    int64_t t0 = esp_timer_get_time();
    const face_jpg_t *f = find(a->who, a->state, a->frame);
    ui_clear();
    if (f && !ui_face(f->data, f->len)) ESP_LOGW(TAG, "couldn't decode %s", f->name);
    if (a->overlay) a->overlay();
    ui_present();  // no carousel dots: they'd sit on the rim lettering
    if (timed < 4) {
        timed++;
        ESP_LOGI(TAG, "FACE %s drawn in %d ms", f ? f->name : "?", (int)((esp_timer_get_time() - t0) / 1000));
    }
}

void face_show(face_anim_t *a, face_who_t who, face_state_t state, int period_ms, void (*overlay)(void))
{
    a->who = who;
    a->state = state;
    a->frame = 0;
    a->period_ms = period_ms;
    a->overlay = overlay;
    a->on = true;
    a->flipped_us = esp_timer_get_time();
    draw(a);
}

bool face_tick(face_anim_t *a, int64_t now_us)
{
    if (!a->on || a->period_ms <= 0 || now_us - a->flipped_us < (int64_t)a->period_ms * 1000) return false;
    a->frame ^= 1;
    a->flipped_us = now_us;
    draw(a);
    return true;
}

void face_set_frame(face_anim_t *a, int frame)
{
    if (!a->on || a->frame == (frame & 1)) return;
    a->frame = frame & 1;
    a->flipped_us = esp_timer_get_time();
    draw(a);
}

void face_redraw(face_anim_t *a)
{
    if (a->on) draw(a);
}

void face_off(face_anim_t *a) { a->on = false; }

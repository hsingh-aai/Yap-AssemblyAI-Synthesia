// Blurt: tap, talk, tap. Live transcription from AssemblyAI's streaming API, straight from the watch, sent to the
// computer: the result goes over USB as one "[say] ..." line, which Blurt on the Mac types where the cursor is.
//
//   IDLE --tap--> LISTEN (connecting, then streaming 50 ms chunks; the mic buffers up to 4 s meanwhile)
//        --tap or 60 s--> FINISH (Terminate: the server sends the last punctuated turn) --> RESULT --tap--> LISTEN
//
// The screen is Keenan's green Blurt character (face.h), one face per state, as in the Figma "YAP" page:
//   IDLE  "tap-talk-tap"    LISTEN "sending to CPU" (the mouth opens when you talk)    FINISH "sent" (waveform)
//   RESULT "start again"    nothing heard / no network: "no connection"
// Only setup problems (no key, mic busy) are shown as text.

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "app.h"
#include "audio.h"
#include "face.h"
#include "stt.h"
#include "ui.h"

static const char *TAG = "blurt";

#define CHUNK        800                  // 50 ms at 16 kHz
#define MAX_US       (60 * 1000000LL)     // one blurt is at most a minute
#define CONNECT_US   (8 * 1000000LL)
#define FINISH_US    (3 * 1000000LL)
#define TALK_OPEN    0.42f                // meter level (0..1) at which the listening mouth opens...
#define TALK_SHUT    0.32f                // ...and below which it closes again (no flicker at the edge)

static enum { IDLE, LISTEN, FINISH, RESULT, FAIL } state;
static int16_t chunk[CHUNK];
static size_t chunk_n;
static int64_t listen_us, finish_us, last_meter_us;
static face_anim_t anim;
static char fin[2048], part[512];

static float meter(uint16_t rms)
{
    if (rms < 1) return 0;
    float db = 20.0f * log10f(rms / 32768.0f);  // about -60 dB (quiet room) .. 0 dB
    return (db + 60.0f) / 60.0f;
}

// Setup problems only: everything else is a face.
static void face(const char *title, const char *status, uint32_t status_color, const char *hint, uint32_t hint_color)
{
    face_off(&anim);
    ui_clear();
    ui_caption("BLURT");
    ui_title(title, UI_PAPER);
    if (status) ui_status(status, status_color);
    if (hint) ui_hint(hint, hint_color);
    app_present();
}

static void idle_face(void)
{
    if (!stt_has_key()) face("Blurt", "no AssemblyAI key on this watch", UI_ERROR, "provision with --aai", UI_MUTED);
    else face_show(&anim, FACE_BLURT, FACE_IDLE, 900, NULL);
}

static void nothing_face(const char *why)
{
    ui_log("blurt: %s", why);
    face_show(&anim, FACE_BLURT, FACE_NOTHING, 700, NULL);
}

static void start_listening(void)
{
    audio_mic_flush();  // start from the tap, not from whatever the idle mic heard
    chunk_n = 0;
    fin[0] = part[0] = 0;
    if (!stt_start()) {
        state = FAIL;
        nothing_face(stt_why());
        return;
    }
    state = LISTEN;
    listen_us = esp_timer_get_time();
    face_show(&anim, FACE_BLURT, FACE_IDLE, 0, NULL);  // held still until AssemblyAI is up: then "sending to CPU"
}

static void finish(void)
{
    if (chunk_n >= CHUNK / 2) stt_send(chunk, chunk_n);  // the last 25..50 ms (shorter than 20 ms is refused)
    chunk_n = 0;
    stt_finish();
    state = FINISH;
    finish_us = esp_timer_get_time();
    face_show(&anim, FACE_BLURT, FACE_WRITING, 260, NULL);
}

static void show_result(void)
{
    stt_text(fin, sizeof fin, part, sizeof part);
    if (part[0]) {  // the server ended before formatting the last turn: keep what it heard
        size_t n = strlen(fin);
        snprintf(fin + n, sizeof fin - n, "%s%s", n ? " " : "", part);
        part[0] = 0;
    }
    bool failed = stt_failed();
    const char *why = stt_why();
    stt_stop();
    int secs = (int)((finish_us - listen_us) / 1000000);
    ESP_LOGI(TAG, "BLURT %d s, %u chars%s%s", secs, (unsigned)strlen(fin), failed ? ", failed: " : "", failed ? why : "");
    if (fin[0]) {
        printf("[say] %s\n", fin);  // USB relay: one line per blurt
        fflush(stdout);
    }
    state = RESULT;
    if (fin[0]) face_show(&anim, FACE_BLURT, FACE_READY, 800, NULL);
    else nothing_face(failed ? why : "heard nothing");
}

static void enter(void)
{
    if (!audio_start()) {
        state = FAIL;
        face("Blurt", "the mic is busy", UI_ERROR, NULL, 0);
        return;
    }
    state = IDLE;
    idle_face();
}

static void leave(void)
{
    stt_stop();
    audio_stop();
    face_off(&anim);
    state = IDLE;
}

static void event(const app_event_t *ev)
{
    if (ev->kind != APP_POKE) return;
    switch (state) {
    case IDLE: case RESULT: case FAIL:
        if (stt_has_key() && audio_running()) start_listening();
        break;
    case LISTEN:
        finish();
        break;
    case FINISH:
        break;
    }
}

static void tick(void)
{
    int64_t now = esp_timer_get_time();
    face_tick(&anim, now);
    if (state == IDLE || state == RESULT || state == FAIL) {
        int16_t scratch[320];
        while (audio_mic_read(scratch, 320, 0) > 0) {}  // keep the mic ring empty while nobody listens
        return;
    }
    if (state == LISTEN) {
        if (stt_failed()) { finish_us = now; show_result(); return; }
        if (!stt_ready()) {
            if (now - listen_us > CONNECT_US) { stt_stop(); state = FAIL; nothing_face("AssemblyAI didn't answer"); }
            return;  // the mic keeps buffering (4 s) until the session is up
        }
        if (anim.state != FACE_LISTENING) face_show(&anim, FACE_BLURT, FACE_LISTENING, 0, NULL);  // frames follow the voice
        // Stream whatever the mic has, in 50 ms messages.
        for (;;) {
            size_t n = audio_mic_read(chunk + chunk_n, CHUNK - chunk_n, 0);
            if (!n) break;
            chunk_n += n;
            if (chunk_n == CHUNK) {
                if (!stt_send(chunk, CHUNK)) ESP_LOGW(TAG, "BLURT send failed");
                chunk_n = 0;
            }
        }
        if (now - listen_us > MAX_US) { finish(); return; }
        // The mouth: open while you're talking (the mic level, read every 250 ms).
        if (now - last_meter_us > 250000) {  // a flip is a full-screen decode + push: no more than 4 a second
            uint16_t peak, rms;
            audio_mic_level(&peak, &rms);
            float lvl = meter(rms);
            face_set_frame(&anim, anim.frame ? lvl > TALK_SHUT : lvl > TALK_OPEN);
            last_meter_us = now;
        }
    }
    if (state == FINISH && (stt_done() || now - finish_us > FINISH_US)) {
        if (!stt_done()) ESP_LOGW(TAG, "BLURT no Termination after %d ms", (int)(FINISH_US / 1000));
        show_result();
        return;
    }
}

const app_mode_t mode_blurt = { "Blurt", "say it, send it", enter, leave, event, tick };

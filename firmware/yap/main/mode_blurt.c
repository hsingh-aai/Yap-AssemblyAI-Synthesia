// Blurt: tap, talk, tap. Live transcription from AssemblyAI's streaming API, straight from the watch, sent to the
// computer: the result goes over USB as one "[say] ..." line, which Blurt on the Mac types where the cursor is.
//
//   IDLE --tap--> LISTEN (connecting, then streaming 50 ms chunks; the mic buffers up to 4 s meanwhile)
//        --tap or 60 s--> FINISH (Terminate: the server sends the last punctuated turn) --> RESULT --tap--> LISTEN
//
// The screen is Keenan's green Blurt character (face.h), as in the Figma "YAP" page:
//   IDLE "tap-talk-tap"   connecting: "sending to CPU"   talking: "sent", its waveform mouth drawn live from the
//   mic (flat until you speak)   FINISH (the last words coming back): "sending to CPU"   RESULT "start again"
//   nothing heard / no network: "no connection"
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
// The waveform mouth, from Keenan's "sent" face (Figma units, 122 px face): 27 bars 1 px wide, 2 px apart; flat bars
// are 3 px (his first key frame), the loudest 13 px (his second). His two frames sit 1 px apart; this centres the
// row on the face (x 61) and between his two heights (y 92). Pushed as one small rectangle.
#define WAVE_BARS    27
#define WAVE_X0      35.0f                    // first bar's centre: 35 + 13 x 2 = 61, the face's centre
#define WAVE_PITCH   2.0f
#define WAVE_W       1.0f
#define WAVE_CY      92.0f
#define WAVE_FLAT    3.0f
#define WAVE_MAX     13.0f
#define WAVE_RECT    126, 318, 216, 68        // face px: the bars span 132..336 and at most 50 px high
#define WAVE_US      50000                    // a new level every 50 ms
#define WAVE_GREEN   0x67AD82u

static enum { IDLE, LISTEN, FINISH, RESULT, FAIL } state;
static int16_t chunk[CHUNK];
static size_t chunk_n;
static int64_t listen_us, finish_us, last_wave_us;
static face_anim_t anim;
static float wave[WAVE_BARS / 2 + 1];  // recent levels, newest first: the centre bar is now, the edges are older
static char fin[2048], part[512];

static float meter(uint16_t rms)
{
    if (rms < 1) return 0;
    float db = 20.0f * log10f(rms / 32768.0f);  // about -60 dB (quiet room) .. 0 dB
    return (db + 60.0f) / 60.0f;
}

// Keenan's waveform: bar i takes the level from |i - centre| steps ago, so speech ripples out from the middle; a little
// fixed per-bar variation keeps it from looking like a plain V. Silence is his flat line.
static void draw_wave(void)
{
    static const float jitter[WAVE_BARS] = { .80f, .95f, .70f, 1.0f, .85f, .60f, .90f, 1.0f, .75f, .95f, .85f, 1.0f, .70f,
                                             1.0f, .80f, .95f, .65f, 1.0f, .90f, .75f, 1.0f, .85f, .60f, .95f, .80f, .90f, .70f };
    float h[WAVE_BARS];
    for (int i = 0; i < WAVE_BARS; i++) {
        int d = i - WAVE_BARS / 2;
        // The meter is 0 at -60 dBFS and 1 at full scale; a room is about 0.2-0.3 and speech 0.5-0.8 (the sim's
        // fake mic; the real mic is untested). Below 0.32 (about -41 dBFS) the line stays flat.
        float lvl = (wave[d < 0 ? -d : d] - 0.32f) / 0.46f;
        lvl = lvl < 0 ? 0 : lvl > 1 ? 1 : lvl;
        h[i] = WAVE_FLAT + (WAVE_MAX - WAVE_FLAT) * lvl * jitter[i];
    }
    ui_face_bars(h, WAVE_BARS, WAVE_X0, WAVE_PITCH, WAVE_W, WAVE_CY, WAVE_GREEN, WAVE_RECT);
}

// Setup problems only: everything else is a face.
static void face(const char *title, const char *status, uint32_t status_color, const char *hint, uint32_t hint_color)
{
    face_off(&anim);
    ui_clear_tint(UI_BLURT);
    ui_caption("DICTATION");
    ui_title(title, UI_PAPER);
    if (status) ui_status(status, status_color);
    if (hint) ui_hint(hint, hint_color);
    app_present();
}

static void idle_labels(void) { ui_face_labels("DICTATION", UI_HINT_SELECT, UI_BLURT); }

static void idle_face(void)
{
    if (!stt_has_key()) face("Dictation", "no AssemblyAI key on this watch", UI_ERROR, "provision with --aai", UI_MUTED);
    else face_show_labeled(&anim, FACE_BLURT, FACE_IDLE, idle_labels);
}

static void nothing_face(const char *why)
{
    ui_log("blurt: %s", why);
    face_show(&anim, FACE_BLURT, FACE_NOTHING, NULL);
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
    face_show(&anim, FACE_BLURT, FACE_LISTENING, NULL);  // "sending to CPU" while it connects; "sent" once it's up
}

static void finish(void)
{
    if (chunk_n >= CHUNK / 2) stt_send(chunk, chunk_n);  // the last 25..50 ms (shorter than 20 ms is refused)
    chunk_n = 0;
    stt_finish();
    state = FINISH;
    finish_us = esp_timer_get_time();
    face_show(&anim, FACE_BLURT, FACE_LISTENING, NULL);  // the last words are on their way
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
    if (fin[0]) face_show(&anim, FACE_BLURT, FACE_READY, NULL);
    else nothing_face(failed ? why : "heard nothing");
}

static void enter(void)
{
    if (!audio_start()) {
        state = FAIL;
        face("Dictation", "the mic is busy", UI_ERROR, NULL, 0);
        return;
    }
    state = IDLE;
    idle_face();
}

static void leave(void)
{
    stt_stop();
    audio_stop();
    face_leave(&anim);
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
        if (anim.state != FACE_WRITING) {  // connected: the "sent" face, its mouth a live waveform
            memset(wave, 0, sizeof wave);
            face_show_still(&anim, FACE_BLURT, FACE_WRITING);
            draw_wave();
        }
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
        // The mouth follows your voice: a new level every 50 ms enters at the centre and moves outwards.
        if (now - last_wave_us >= WAVE_US) {
            uint16_t peak, rms;
            audio_mic_level(&peak, &rms);
            memmove(wave + 1, wave, sizeof wave - sizeof wave[0]);
            // Fast attack, slow release: a syllable lifts the centre at once, a pause lets it settle.
            float m = meter(rms);
            wave[0] = m > wave[1] ? m : wave[1] * 0.7f + m * 0.3f;
            last_wave_us = now;
            draw_wave();
        }
    }
    if (state == FINISH && (stt_done() || now - finish_us > FINISH_US)) {
        if (!stt_done()) ESP_LOGW(TAG, "BLURT no Termination after %d ms", (int)(FINISH_US / 1000));
        show_result();
        return;
    }
}

const app_mode_t mode_blurt = { "Dictation", "say it, send it", enter, leave, event, tick };

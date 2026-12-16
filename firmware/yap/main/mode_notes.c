// Scrib, the notetaker: tap, talk, tap; the watch turns what you said into a one-line summary and a short to-do list.
//
//   IDLE --tap--> LISTEN (live transcript) --tap or 90 s--> FINISH (last turn) --> THINK (LLM Gateway)
//        --> RESULT ("ready" face for a moment, then the notes in pages: tap for more, tap on the last page for a new
//            note)
//
// The screen is Keenan's purple Scrib character (face.h), as in the Figma "YAP" page:
//   IDLE "tap to start listening"   LISTEN "tap to finish", the live words in a box under the eyes
//   FINISH/THINK "summarizing" (the slider runs)   RESULT "ready for action"   nothing heard: "do not hear that"
// Only setup problems (no key, mic busy) and the notes themselves are text.
// If the summary fails (no network, key not allowed, timeout) it shows what you said instead, so nothing is lost.
// The prompt is ours (not Pocket Voice's). The result also goes over USB as one "[notes] ..." line, and to the
// dashboard on Vercel (notes_sync.h) when the watch has its URL and token.

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "app.h"
#include "audio.h"
#include "face.h"
#include "llm.h"
#include "notes_sync.h"
#include "stt.h"
#include "ui.h"

static const char *TAG = "notes";

#define CHUNK        800                  // 50 ms at 16 kHz
#define MAX_US       (90 * 1000000LL)
#define CONNECT_US   (8 * 1000000LL)
#define FINISH_US    (3 * 1000000LL)
#define THINK_US     (35 * 1000000LL)     // the HTTP client gives up at 30 s; this is the backstop
#define MAX_TOKENS   700
#define READY_US     (2400 * 1000LL)      // the "ready for action" face, before the notes
#define TEXT_TOP     78
#define TEXT_BOTTOM  (ui_cy() + ui_radius() - 118)
// Scrib's colours and its transcript box, from the Figma frame (122 px face -> 466 px: x3.82): a 75 x 34 box at
// 23,72 in the face -> 287 px wide, y 276..406 on the panel; 5.75 px type on 6 px lines -> ~22 px on 24 px lines.
#define SCRIB_TEXT   0xD7D3F4u
#define SCRIB_ACCENT 0x887BDDu
#define BOX_W        287
#define BOX_TOP      276
#define BOX_BOTTOM   406

// Written for a 4B-31B model on a small screen: short, plain, ASCII, and no invented tasks (the small models add
// some unless told twice and shown an example with none).
static const char *SYSTEM_PROMPT =
    "You turn a short spoken voice note into notes for a small round watch screen.\n"
    "Rules:\n"
    "- Plain text only: no markdown, no bold, no emoji. ASCII characters only.\n"
    "- First line: one summary sentence of at most 20 words.\n"
    "- Then the line 'To do:' and only the tasks the speaker actually said someone should do, one per line starting "
    "with '- ', at most 8 words each, at most 4 tasks.\n"
    "- If the speaker did not ask for anything to be done, the last line is exactly 'To do: nothing'. Never make up "
    "tasks.\n"
    "- Keep names, dates and numbers exactly as spoken.\n"
    "Example note: 'Met the design team, they liked the new logo, I need to send Priya the files on Monday.'\n"
    "Example reply:\n"
    "Design team liked the new logo.\n"
    "To do:\n"
    "- Send Priya the logo files on Monday\n"
    "Example note: 'Lovely sunny walk by the river this morning, saw two herons.'\n"
    "Example reply:\n"
    "A sunny morning walk by the river, with two herons.\n"
    "To do: nothing";

static enum { IDLE, LISTEN, FINISH, THINK, RESULT, FAIL } state;
static int16_t chunk[CHUNK];
static size_t chunk_n;
static int64_t listen_us, finish_us, think_us, ready_us, last_draw_us;
static uint32_t shown_version;
static face_anim_t anim;
static char fin[2048], part[512];
static char notes[2600];  // the summary, or the fallback message plus the transcript
static int page, pages;

// Setup problems only: everything else is a face (or the notes).
static void face(const char *title, const char *status, uint32_t status_color, const char *hint, uint32_t hint_color)
{
    face_off(&anim);
    ui_clear_tint(UI_SCRIB);
    ui_caption("NOTETAKER");
    ui_title(title, UI_PAPER);
    if (status) ui_status(status, status_color);
    if (hint) ui_hint(hint, hint_color);
    app_present();
}

static void idle_labels(void) { ui_face_labels("NOTETAKER", UI_HINT_SELECT, UI_SCRIB); }

static void idle_face(void)
{
    if (!stt_has_key()) face("Notetaker", "no AssemblyAI key on this watch", UI_ERROR, "provision with --aai", UI_MUTED);
    else face_show_labeled(&anim, FACE_SCRIB, FACE_IDLE, idle_labels);
}

static void nothing_face(const char *why)
{
    ui_log("scrib: %s", why);
    face_show(&anim, FACE_SCRIB, FACE_NOTHING, NULL);
}

// Drawn over the listening face: finished words in Scrib's pale lilac, the turn still being spoken in its purple; the
// newest lines stay in the box.
static void transcript_overlay(void)
{
    if (fin[0] || part[0])
        ui_text_tail_box(fin, SCRIB_TEXT, part, SCRIB_ACCENT, BOX_TOP, BOX_BOTTOM, BOX_W, 24, 0.92f);
}

static void notes_face(void)
{
    char hint[40];
    face_off(&anim);
    ui_clear_tint(UI_SCRIB);
    ui_caption("NOTETAKER");
    pages = ui_text_page(notes, SCRIB_TEXT, SCRIB_ACCENT, TEXT_TOP, TEXT_BOTTOM, page);
    if (pages > 1 && page < pages - 1) snprintf(hint, sizeof hint, "tap for more  %d/%d", page + 1, pages);
    else strlcpy(hint, "tap for a new note", sizeof hint);
    ui_hint(hint, SCRIB_ACCENT);
    app_present();
}

static void start_listening(void)
{
    llm_cancel();
    ready_us = 0;
    audio_mic_flush();
    chunk_n = 0;
    shown_version = 0;
    fin[0] = part[0] = 0;
    if (!stt_start()) {
        state = FAIL;
        nothing_face(stt_why());
        return;
    }
    state = LISTEN;
    listen_us = esp_timer_get_time();
    last_draw_us = 0;
    face_show_still(&anim, FACE_SCRIB, FACE_IDLE);  // held still until AssemblyAI is up: then "tap to finish"
}

static void finish(void)
{
    if (chunk_n >= CHUNK / 2) stt_send(chunk, chunk_n);
    chunk_n = 0;
    stt_finish();
    state = FINISH;
    finish_us = esp_timer_get_time();
    face_show(&anim, FACE_SCRIB, FACE_WRITING, NULL);  // "summarizing" from the tap on: the last turn, then the LLM
}

static void show_notes(bool ready_face)
{
    notes_sync_save(notes, fin, ready_face);  // to the dashboard, in the background (ready_face: it's a real summary)
    state = RESULT;
    page = 0;
    if (ready_face) {  // a moment of "ready for action" first; a tap skips it
        ready_us = esp_timer_get_time();
        face_show(&anim, FACE_SCRIB, FACE_READY, NULL);
    } else {
        ready_us = 0;
        notes_face();
    }
    // USB relay: one line per note, line breaks as " | ".
    printf("[notes] ");
    for (const char *p = notes; *p; p++) {
        if (*p == '\n') fputs(" | ", stdout);
        else putchar(*p);
    }
    putchar('\n');
    fflush(stdout);
}

// The summary didn't come: keep what was said.
static void show_fallback(const char *why)
{
    ui_log("notes: no summary (%s)", why);
    snprintf(notes, sizeof notes, "No summary: %s.\nWhat you said:\n%s", why, fin);
    show_notes(false);
}

// Transcript is complete: stop streaming and ask for the summary.
static void summarise(void)
{
    stt_text(fin, sizeof fin, part, sizeof part);
    if (part[0]) {
        size_t n = strlen(fin);
        snprintf(fin + n, sizeof fin - n, "%s%s", n ? " " : "", part);
        part[0] = 0;
    }
    bool failed = stt_failed();
    const char *why = stt_why();
    char why_copy[64];
    strlcpy(why_copy, why, sizeof why_copy);
    stt_stop();
    int secs = (int)((finish_us - listen_us) / 1000000);
    ESP_LOGI(TAG, "NOTES heard %d s, %u chars%s%s", secs, (unsigned)strlen(fin), failed ? ", failed: " : "",
             failed ? why_copy : "");
    if (!fin[0]) {
        state = RESULT;
        pages = 1;
        notes[0] = 0;
        nothing_face(failed ? why_copy : "heard nothing");
        return;
    }
    if (!llm_start(SYSTEM_PROMPT, fin, MAX_TOKENS)) {
        show_fallback(llm_why());
        return;
    }
    state = THINK;
    think_us = esp_timer_get_time();  // the "summarizing" face from finish() keeps running
}

static void enter(void)
{
    if (!audio_start()) {
        state = FAIL;
        face("Notetaker", "the mic is busy", UI_ERROR, NULL, 0);
        return;
    }
    state = IDLE;
    idle_face();
}

static void leave(void)
{
    llm_cancel();
    stt_stop();
    audio_stop();
    face_leave(&anim);
    ready_us = 0;
    state = IDLE;
}

static void event(const app_event_t *ev)
{
    if (ev->kind != APP_POKE) return;
    switch (state) {
    case RESULT:
        if (ready_us) {  // still on the "ready" face: straight to the notes
            ready_us = 0;
            notes_face();
            break;
        }
        if (notes[0] && page < pages - 1) {
            page++;
            notes_face();
            break;
        }
        __attribute__((fallthrough));  // last page: start a new note
    case IDLE: case FAIL:
        if (stt_has_key() && audio_running()) start_listening();
        break;
    case LISTEN:
        finish();
        break;
    case FINISH: case THINK:
        break;
    }
}

static void tick(void)
{
    int64_t now = esp_timer_get_time();
    face_tick(&anim, now);  // a frame step pushes only the eyes; the transcript below is untouched
    if (state == RESULT && ready_us && now - ready_us > READY_US) {
        ready_us = 0;
        notes_face();
    }
    if (state == IDLE || state == THINK || state == RESULT || state == FAIL) {
        // Nobody is listening: keep the mic ring empty.
        int16_t scratch[320];
        while (audio_mic_read(scratch, 320, 0) > 0) {}
    }
    if (state == THINK) {
        if (llm_done()) {
            int ms = (int)((now - think_us) / 1000);
            if (llm_failed()) {
                ESP_LOGW(TAG, "NOTES summary failed after %d ms: %s", ms, llm_why());
                show_fallback(llm_why());
            } else {
                llm_result(notes, sizeof notes);
                ESP_LOGI(TAG, "NOTES summary in %d ms, %u chars", ms, (unsigned)strlen(notes));
                show_notes(true);
            }
        } else if (now - think_us > THINK_US) {
            llm_cancel();
            show_fallback("no answer in time");
        }
        return;
    }
    if (state == LISTEN) {
        if (stt_failed()) { finish_us = now; summarise(); return; }
        if (!stt_ready()) {
            if (now - listen_us > CONNECT_US) { stt_stop(); state = FAIL; nothing_face("AssemblyAI didn't answer"); }
            return;
        }
        if (anim.state != FACE_LISTENING) face_show(&anim, FACE_SCRIB, FACE_LISTENING, transcript_overlay);
        for (;;) {
            size_t n = audio_mic_read(chunk + chunk_n, CHUNK - chunk_n, 0);
            if (!n) break;
            chunk_n += n;
            if (chunk_n == CHUNK) {
                if (!stt_send(chunk, CHUNK)) ESP_LOGW(TAG, "NOTES send failed");
                chunk_n = 0;
            }
        }
        if (now - listen_us > MAX_US) { finish(); return; }
    }
    if (state == FINISH && (stt_done() || now - finish_us > FINISH_US)) {
        if (!stt_done()) ESP_LOGW(TAG, "NOTES no Termination after %d ms", (int)(FINISH_US / 1000));
        summarise();
        return;
    }
    // New words: redraw the listening face with them, at most 3 times a second (a redraw is a cached face, the text
    // and a full-screen push).
    if (state == LISTEN && now - last_draw_us > 330000) {
        uint32_t v = stt_text(fin, sizeof fin, part, sizeof part);
        if (v != shown_version) {
            shown_version = v;
            last_draw_us = now;
            face_redraw(&anim);
        }
    }
}

const app_mode_t mode_notes = { "Notetaker", "talk, get notes", enter, leave, event, tick };

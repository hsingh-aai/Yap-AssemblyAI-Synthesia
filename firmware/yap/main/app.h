#pragma once
// The carousel: one mode owns the screen at a time (the same interface as Harnoor Singh's Pocket Voice firmware).
//   blue (KEYB) click  -> next mode
//   tap, or yellow click -> "do what the face says" (APP_POKE)
//   yellow + blue together -> home (the first mode), from anywhere
// Order (Merv, 11 Nov 2026, minus Jack): Blurt, Scrib (notetaker), Avatar (Juno), Wi-Fi, Status, Log.

#include <stdbool.h>
#include "input.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_POKE = 100,  // a tap, or a yellow click that wasn't part of the home chord
} app_event_kind_t;

typedef struct {
    int kind;        // input_kind_t (raw button/tap events) or APP_POKE
    int16_t x, y;    // for IN_TAP / APP_POKE from a tap
} app_event_t;

typedef struct {
    const char *name;   // caption
    const char *blurb;  // one line about it
    void (*enter)(void);                  // got the screen: draw the resting face (call app_present_idle())
    void (*leave)(void);                  // losing the screen: stop whatever is running
    void (*event)(const app_event_t *ev); // raw events plus APP_POKE (may be NULL)
    void (*tick)(void);                   // about every 20 ms while on screen (may be NULL)
} app_mode_t;

// Jack (AssemblyAI's Voice Agent API, straight from the watch) was removed on 1 Dec 2026: the live avatar in
// MODE_AVATAR is the talking agent now (Juno), with AssemblyAI STT, LLM Gateway and TTS behind a Synthesia face.
typedef enum { MODE_BLURT, MODE_NOTES, MODE_AVATAR, MODE_WIFI, MODE_STATUS, MODE_LOG, MODE_COUNT } app_mode_id_t;

/// Run the carousel (starts its own task) on start_mode.
void app_run(app_mode_id_t start_mode);

/// Draw the footer (hint for the mode dots) and push the canvas: modes call this at the end of drawing their face.
void app_present(void);

/// While on, blue (B) goes to the mode as raw IN_B_DOWN/IN_B_UP instead of switching modes (a list pages with it, a
/// keyboard backs out with it). Yellow + blue still goes home. Cleared whenever the mode changes.
void app_set_modal(bool on);

extern const app_mode_t mode_blurt, mode_notes, mode_avatar, mode_wifi, mode_status, mode_log;

#ifdef __cplusplus
}
#endif

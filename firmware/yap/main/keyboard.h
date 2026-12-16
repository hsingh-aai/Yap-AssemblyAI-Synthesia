#pragma once
// On-screen keyboard for the round face (event-driven: the mode feeds it taps and draws it).
// Keenan's layout: a password field and four rows of keys; four layers (letters, shift, ?123, #+=) cover every
// character a WPA2 passphrase can hold. Idea from Harnoor Singh's Pocket Voice.

#include <stdbool.h>
#include "app.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { KB_GOING, KB_DONE, KB_CANCEL } kb_result_t;

/// Start editing: caption (curved over the top: the network's name), initial text (may be "").
void kb_begin(const char *caption, const char *initial);
/// Draw the keyboard and push it to the screen.
void kb_draw(void);
/// Feed an event: taps type, yellow = done, blue = cancel. Redraws itself when something changed.
kb_result_t kb_event(const app_event_t *ev);
/// The text typed so far.
const char *kb_text(void);

#ifdef __cplusplus
}
#endif

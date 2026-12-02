#pragma once
// Simulator internals shared by the fakes, the input layer and the two front ends (window, headless).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- What the scripted backend should do next (set by scenario commands or keys; see README "Backend knobs") ----
typedef enum {
    SIM_OK = 0,      // everything works
    SIM_FAIL,        // the service fails (connection drops, server error, ...)
    SIM_SILENT,      // STT only: the session works but hears no words
} sim_outcome_t;

typedef struct {
    sim_outcome_t stt;      // Blurt / Notetaker streaming
    sim_outcome_t llm;      // Notetaker summary
    sim_outcome_t room;     // Avatar: LiveKit room (FAIL = room passes rejected)
    sim_outcome_t wifi;     // Wi-Fi join (FAIL = out of range; a wrong password fails on its own)
    bool fail_next;         // window key F: the next service started fails, whichever it is
    const char *stt_script; // transcript name for the next STT session, NULL = take turns (sim/src/script.cpp)
    float mic_level;        // < 0: a talking-ish level that moves; 0..1: fixed (headless uses a fixed level)
} sim_knobs_t;

extern sim_knobs_t sim_knobs;

/// True if the service should fail now (its own knob, or the one-shot fail_next, which this consumes).
bool sim_should_fail(sim_outcome_t knob);

/// Start the fake agent's next reply in the avatar room, or make the agent leave (scenario: "agent leave").
void sim_agent_leave(void);

// ---- Input (sim/src/sim_input.cpp): the same events input.c posts on the watch ----
void sim_input_post(int kind, int x, int y);
void sim_input_poll_sdl(void);  // window mode: read the keys and the mouse from the SDL panel (own thread)

// ---- Screen (sim/src/sim_panel.cpp) ----
/// Copy the panel (what the glass shows) into rgb (468*468*3 bytes), round mask applied. Consistent: taken under the
/// display mutex, so it never catches half a frame.
void sim_screen_rgb(uint8_t *rgb);
/// Write the screen as a PNG. False on failure.
bool sim_screen_png(const char *path);

// ---- Logging ----
void sim_log_to(const char *path);  // NULL = stderr, "-" = stdout
extern volatile int sim_log_errors;

// ---- Paths ----
extern const char *sim_assets_dir;  // the avatar JPEG frames

#ifdef __cplusplus
}
#endif

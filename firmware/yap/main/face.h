#pragma once
// Keenan's character faces (Figma: Keenan's Workspace, page YAP): Blurt is green, Scrib (the notetaker) is purple.
// Each has five states. Keenan drew two key frames per state; tools/keenan_faces.py tweens between them, so a state
// is FACE_STEPS frames: frame 0 is a whole 466 px JPEG and frames 1.. are small patches of the part that moves.
// The curved words on each rim are part of the picture.
//
// A face_anim_t shows one state and plays it back and forth: a pause on each key frame, then the in-betweens.
// An optional overlay draws on top whenever the whole face is redrawn (Scrib's live transcript, which sits below the
// moving part, so frame steps don't touch it). An overlay the moving part crosses (the rim labels on the idle faces)
// is shown with face_show_labeled: what it drew over the moving part is kept, and put back after every step.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_STEPS 6

typedef enum { FACE_BLURT, FACE_SCRIB } face_who_t;
typedef enum { FACE_IDLE, FACE_LISTENING, FACE_WRITING, FACE_READY, FACE_NOTHING } face_state_t;

typedef struct { const char *name; const uint8_t *data; size_t len; int16_t x, y; } face_jpg_t;
extern const face_jpg_t face_jpgs[];  // generated (faces.cmake): "blurt_idle_0" ... then { 0 }

typedef struct {
    face_who_t who;
    face_state_t state;
    const face_jpg_t *frame[FACE_STEPS];  // [0] whole face, [1..] patches; NULLs if the state doesn't move
    int steps;                             // 1 (still) or FACE_STEPS
    int step, dir;
    int hold_ms, step_ms;
    int64_t next_us;
    int px, py, pw, ph;                    // the patches' rectangle (face px)
    void (*overlay)(void);
    bool overlay_steps;                    // the overlay crosses the patches: redraw it over each step
    bool on;
    bool still;                            // hold frame 0 (the mode draws on it, e.g. Blurt's live waveform)
} face_anim_t;

/// Show `state` from its first key frame and start playing it.
void face_show(face_anim_t *a, face_who_t who, face_state_t state, void (*overlay)(void));
/// As face_show, for an overlay the moving part crosses: each frame step puts its pixels back.
void face_show_labeled(face_anim_t *a, face_who_t who, face_state_t state, void (*overlay)(void));
/// As face_show, but hold the first key frame: the mode animates it itself.
void face_show_still(face_anim_t *a, face_who_t who, face_state_t state);
/// Call from the mode's tick: steps the animation when it's due. Returns true if it drew.
bool face_tick(face_anim_t *a, int64_t now_us);
/// Redraw the whole face at its current frame, with the overlay (after the overlay's content changed).
void face_redraw(face_anim_t *a);
/// The mode put up a text screen: stop animating.
void face_off(face_anim_t *a);
/// The mode is leaving: stop, and free the decoded faces.
void face_leave(face_anim_t *a);

#ifdef __cplusplus
}
#endif

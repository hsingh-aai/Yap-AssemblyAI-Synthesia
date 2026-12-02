#pragma once
// Keenan's character faces (Figma: Keenan's Workspace, page YAP): Blurt is green, Scrib (the notetaker) is purple.
// Each has five states with two animation frames. The faces are 466 px JPEGs compiled into the firmware
// (main/faces, made by tools/keenan_faces.py); the curved words on each rim are part of the picture.
//
// A face_anim_t shows one state full screen and flips between its two frames on a timer, or when the mode says so
// (Blurt's mouth follows your voice). An optional overlay draws on top of every frame before it is pushed (Scrib's
// live transcript).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { FACE_BLURT, FACE_SCRIB } face_who_t;
typedef enum { FACE_IDLE, FACE_LISTENING, FACE_WRITING, FACE_READY, FACE_NOTHING } face_state_t;

typedef struct { const char *name; const uint8_t *data; size_t len; } face_jpg_t;
extern const face_jpg_t face_jpgs[];  // generated: "blurt_idle_0" ... "scrib_nothing_1", then { 0 }

typedef struct {
    face_who_t who;
    face_state_t state;
    int frame;
    int period_ms;           // 0: the mode flips frames itself (face_set_frame)
    int64_t flipped_us;
    void (*overlay)(void);   // drawn over each frame, or NULL
    bool on;                 // a face is on screen (false while a text screen is up)
} face_anim_t;

/// Show `state` from frame 0 and flip frames every period_ms (0 = never by itself).
void face_show(face_anim_t *a, face_who_t who, face_state_t state, int period_ms, void (*overlay)(void));
/// Call from the mode's tick: flips the frame when the period is up. Returns true if it redrew.
bool face_tick(face_anim_t *a, int64_t now_us);
/// Show frame 0 or 1 now (no-op if it's already up).
void face_set_frame(face_anim_t *a, int frame);
/// Redraw the current frame (after the overlay changed).
void face_redraw(face_anim_t *a);
/// The mode put up a text screen: stop animating.
void face_off(face_anim_t *a);

#ifdef __cplusplus
}
#endif

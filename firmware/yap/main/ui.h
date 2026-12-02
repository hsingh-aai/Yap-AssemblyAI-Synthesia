#pragma once
// Round-screen UI for the carousel modes. Everything draws into one 468x468 canvas in PSRAM; ui_present() pushes it
// to the panel in one even-aligned window (the CO5300 rejects odd windows), under the display mutex from video.cpp.
// Only the app task draws with these (one thread), except ui_log(), which any task may call.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Palette (RGB888).
#define UI_INK     0x111110u  // background
#define UI_PAPER   0xF2EEE6u  // main text
#define UI_MUTED   0xA8A29Au  // secondary text
#define UI_ACCENT  0xA99CFFu  // hints, active dot
#define UI_ACCENT2 0x4A3AC4u  // inactive dots
#define UI_ERROR   0xE86A5Cu
#define UI_LIVE    0x5CD08Au

void ui_init(void);

/// Clear the canvas to the background colour.
void ui_clear(void);

/// Small capitals near the top: the mode's name.
void ui_caption(const char *text);
/// Big line just above the centre.
void ui_title(const char *text, uint32_t color);
/// Line below the centre (status / detail).
void ui_status(const char *text, uint32_t color);
/// Line near the bottom: what a tap or yellow does here.
void ui_hint(const char *text, uint32_t color);

/// Word-wrapped text from y_top down, each line fitted to the circle's width at its height. Returns the y after it.
int ui_text(const char *text, int y_top, uint32_t color, int small);

/// Two runs of text (e.g. finished words, then live words) flowing together, wrapped to the circle between y_top and
/// y_bottom. When it doesn't fit, whole lines drop off the top so the newest words stay visible. Returns the y after it.
int ui_text_tail(const char *a, uint32_t color_a, const char *b, uint32_t color_b, int y_top, int y_bottom);

/// ui_text_tail in a box: lines `width` px wide (centred), line_h apart, the 12 pt font at `size`. Scrib's transcript.
int ui_text_tail_box(const char *a, uint32_t color_a, const char *b, uint32_t color_b, int y_top, int y_bottom,
                     int width, int line_h, float size);

/// Paragraphs (split at '\n') wrapped to the circle in pages between y_top and y_bottom; a line ending a paragraph
/// with ':' is a heading in color_head. Draws page `page` (0-based) and returns the number of pages.
int ui_text_page(const char *text, uint32_t color, uint32_t color_head, int y_top, int y_bottom, int page);

/// The carousel footer: "blue: next" and one dot per mode.
void ui_mode_dots(int index, int count);

/// Keenan's faces (face.c). Coordinates are in face pixels (0..465; the face sits centred on the 468 px panel).
/// Draw a whole 466 px face JPEG into the canvas; it becomes the base that ui_face_restore() copies from.
bool ui_face(const uint8_t *jpg, size_t len);
/// Draw a patch JPEG (an in-between frame's moving part) at x,y. Returns its size.
bool ui_face_patch(const uint8_t *jpg, size_t len, int x, int y, int *w, int *h);
/// Put the base face back over a rectangle (undo a patch or live drawing). False if there is no cached base.
bool ui_face_restore(int x, int y, int w, int h);
/// Push a rectangle of the face to the screen.
void ui_face_present(int x, int y, int w, int h);
/// Live bars (Blurt's waveform), in Figma units (122 px face): n bars of height h_fig[i], the first centred at
/// x0_fig, pitch_fig apart, w_fig wide, centred on cy_fig. Restores and pushes the rectangle rx,ry,rw,rh (face px).
void ui_face_bars(const float *h_fig, int n, float x0_fig, float pitch_fig, float w_fig, float cy_fig, uint32_t color,
                  int rx, int ry, int rw, int rh);
/// Free the decoded faces (up to ~2 MB of PSRAM) when no face mode is on screen.
void ui_face_forget(void);

/// Push the canvas to the screen.
void ui_present(void);

/// Push only a rectangle of the canvas (rounded out to even bounds for the CO5300). For small live updates.
void ui_present_rect(int x, int y, int w, int h);

/// Draw a level meter (0..1) at dy below the centre and push just that strip. For the mic meter.
void ui_level(float level, int dy, uint32_t color);

/// Append a line to the on-screen log (and the serial log). Safe from any task.
void ui_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/// Draw the log ring (newest last) into the canvas, below the caption.
void ui_draw_log(void);

/// Half the width of the visible circle at dy from the centre, minus margin px. For laying out rows on the round face.
float ui_chord_half(int dy, int margin);

/// Screen geometry: centre and the visible radius (the glass is a 466 px circle on a 468 px panel).
int ui_cx(void);
int ui_cy(void);
int ui_radius(void);

#ifdef __cplusplus
}
#endif

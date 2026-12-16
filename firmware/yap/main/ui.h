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

// Palette (RGB888), from Keenan's Figma (Keenan's Workspace: page YAP for the faces, frame "YAP Setup Screens"
// 1620:2 for the watch's own screens). The setup screens are his warm near-black disc with a thin stone ring, titles
// in spaced mono capitals curved along the top of the rim, hints along the bottom, headlines in Oceanic Text and
// labels in Modern Gothic Mono. Blurt's text screens ring in green, Scrib's in purple, as their faces do.
#define UI_INK     0x1C1B16u  // background: the disc (Figma black/500)
#define UI_RING    0xA29B7Eu  // the setup screens' ring (neutral/500)
#define UI_N100    0xECEBE5u  // key and row labels (neutral/100)
#define UI_N300    0xC7C3B2u  // rim titles, meta lines (neutral/300)
#define UI_N400    0xB5AF98u  // rim hints, quiet labels (neutral/400)
#define UI_B400    0x4A4945u  // rows, keys, inactive dots (black/400)
#define UI_BLURT   0x67AD82u  // Figma green/300
#define UI_SCRIB   0x887BDDu  // Figma purple
#define UI_TILE    UI_B400
#define UI_TILE2   0x3B3830u
#define UI_PAPER   0xFDFCF8u  // main text (white/200)
#define UI_MUTED   UI_N400    // secondary text
#define UI_ACCENT  0xA99CFFu  // legacy accent (Blurt/Scrib hints take the ring colour instead)
#define UI_ACCENT2 0x4A3AC4u
#define UI_ERROR   0xE86A5Cu
#define UI_LIVE    0x5CD08Au

// Keenan's typefaces, baked in by tools/keenan_fonts.py. The number is the size in device px (Figma px x 1.91).
typedef enum {
    UF_SERIF_17, UF_SERIF_25, UF_SERIF_36, UF_SERIF_48, UF_SERIF_53, UF_SERIF_BOOK_65,
    UF_MONO_12, UF_MONO_13, UF_MONO_15, UF_MONO_17, UF_MONO_21,
    UF_COUNT
} ui_font_t;
typedef enum { UI_LEFT, UI_CENTER, UI_RIGHT } ui_align_t;

void ui_init(void);

/// Clear to the disc with the neutral ring (the watch's own screens).
void ui_clear(void);
/// Clear to the disc with a ring in `ring` (UI_BLURT, UI_SCRIB): the rim lettering and dots take that colour too.
void ui_clear_tint(uint32_t ring);

/// The screen's name, in spaced capitals curved along the top of the rim.
void ui_caption(const char *text);
/// Headline just above the centre, in Oceanic Text (the largest size that fits).
void ui_title(const char *text, uint32_t color);
/// Line below the headline (status / detail), in Modern Gothic Mono.
void ui_status(const char *text, uint32_t color);
/// What the buttons do here, in spaced capitals curved along the bottom of the rim ("BLUE:NEXT", "TAP TO START").
/// On the setup screens it is neutral/400; on Blurt's and Scrib's it takes their ring colour, and UI_MUTED (a "wait"
/// note, not an action) stays muted. "" draws nothing.
void ui_hint(const char *text, uint32_t color);
/// On one of Keenan's face JPEGs (the carousel's resting faces): cover the hint baked into its rim and letter the
/// mode's name over the top and what the buttons do along the bottom, in `color`. For a face_show() overlay.
void ui_face_labels(const char *title, const char *hint, uint32_t color);
/// What every carousel screen says along the bottom when it has nothing of its own.
#define UI_HINT_NEXT "BLUE: NEXT PAGE"
/// ... and with something to start: the yellow button (or a tap) picks it.
#define UI_HINT_SELECT "YELLOW: SELECT   BLUE: NEXT PAGE"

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

/// The carousel footer: one dot per mode along an arc above the rim lettering (the current one bigger and white),
/// and "BLUE:NEXT" on the rim unless ui_hint() took it.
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
/// A patch JPEG's size, without decoding it.
bool ui_face_patch_size(const uint8_t *jpg, size_t len, int *w, int *h);
/// Remember what an overlay drew inside a face rectangle (face px): the pixels that differ from the face's base. Call
/// on the first key frame, after the overlay. ui_face_overlay_put() writes them back over a patch, without redrawing.
void ui_face_overlay_grab(int x, int y, int w, int h);
void ui_face_overlay_put(void);
/// Live bars (Blurt's waveform), in Figma units (122 px face): n bars of height h_fig[i], the first centred at
/// x0_fig, pitch_fig apart, w_fig wide, centred on cy_fig. Restores and pushes the rectangle rx,ry,rw,rh (face px).
void ui_face_bars(const float *h_fig, int n, float x0_fig, float pitch_fig, float w_fig, float cy_fig, uint32_t color,
                  int rx, int ry, int rw, int rh);
/// Free the decoded faces (up to ~2 MB of PSRAM) when no face mode is on screen.
void ui_face_forget(void);

/// Keenan's setup frames are drawn on a 244 px circle: ui_fig() maps one of their coordinates onto the canvas, ui_figs()
/// one of their sizes.
int ui_fig(float v);
int ui_figs(float v);

/// Text in one of Keenan's fonts, its vertical middle at y; `tracking` px between letters (0 for none). Returns the
/// width drawn.
int ui_draw_text(ui_font_t font, const char *s, int x, int y, uint32_t color, ui_align_t align, float tracking);
/// Width of s in that font, with tracking px between letters.
int ui_text_width(ui_font_t font, const char *s, float tracking);
/// Split s into at most two lines no wider than max_w in that font, breaking at a space or after '-' or '_' (or
/// anywhere, for one long word), as evenly as it can. Returns the number of lines (0 for empty).
int ui_wrap2(ui_font_t font, const char *s, int max_w, char *l1, char *l2, size_t len);
/// Anti-aliased shapes.
void ui_fill_circle(int x, int y, int r, uint32_t color);
void ui_fill_rrect(int x, int y, int w, int h, int r, uint32_t color);
/// A rounded rectangle outlined `stroke` px in `edge`, filled with `fill` (UI_INK for an outline on the disc).
void ui_outline_rrect(int x, int y, int w, int h, int r, int stroke, uint32_t edge, uint32_t fill);
void ui_fill_rect(int x, int y, int w, int h, uint32_t color);
void ui_wide_line(int x0, int y0, int x1, int y1, float half_width, uint32_t color);
/// An arc of the circle (cx, cy, r) from angle a0 to a1 (degrees, 0 = 3 o'clock, clockwise), half_width px thick,
/// round ends.
void ui_arc(float cx, float cy, float r, float a0, float a1, float half_width, uint32_t color);

/// Push the canvas to the screen.
void ui_present(void);

/// Push only a rectangle of the canvas (rounded out to even bounds for the CO5300). For small live updates.
void ui_present_rect(int x, int y, int w, int h);

/// Draw a level meter (0..1) at dy below the centre and push just that strip. For the mic meter.
void ui_level(float level, int dy, uint32_t color);

/// Append a line to the on-screen log (and the serial log). Safe from any task.
void ui_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/// Copy out the log ring, oldest first: up to max lines of up to len bytes each. A line may carry a value after a tab
/// ("enter Dictation\t33K"), which the Log screen sets in its own column. Returns the number of lines.
int ui_log_lines(char (*out)[52], int max);

/// Half the width of the visible circle at dy from the centre, minus margin px. For laying out rows on the round face.
float ui_chord_half(int dy, int margin);

/// Screen geometry: centre and the visible radius (the glass is a 466 px circle on a 468 px panel).
int ui_cx(void);
int ui_cy(void);
int ui_radius(void);

#ifdef __cplusplus
}
#endif

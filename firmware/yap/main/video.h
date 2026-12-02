#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Start the display (CO5300 QSPI AMOLED via M5GFX), the JPEG decode task and the display task.
/// view_px = circle diameter (466 = full screen). Exact 2x uses pixel averaging; other ratios use bilinear.
void video_init(int playout_ms, int view_px);

/// A "stopwatch.frame" data packet: seq u32 LE | t_ms u32 LE | w u16 | h u16 | baseline JPEG.
/// Called from the SDK's data callback: copies the packet and returns quickly. Older-than-shown frames are dropped.
void video_on_frame(const uint8_t *p, size_t n);

/// Two lines of status text, drawn only while no video is showing (or always when force != 0).
void video_status(const char *line1, const char *line2, int force);

/// State ring over the avatar's edge: 0 none, 1 listening (green), 2 thinking (amber). Shows on the next frame.
void video_set_ring(int mode);

/// 1 while avatar frames are on screen (one arrived in the last 1.5 s).
int video_showing(void);

/// Forget the frame sequence (a new agent restarts its numbering) and re-anchor the timing. Call before joining a new room.
void video_reset_stream(void);

/// Change the lip-sync delay (ms each frame is held behind its timestamp) while running.
void video_set_playout(int ms);

/// Frames shown / dropped / lost since the last call (for the 5 s stats line), plus draw and decode time.
void video_take_stats(uint32_t *shown, uint32_t *dropped, uint32_t *lost, float *draw_ms, float *dec_ms);

/// Give the screen to the avatar (1) or to another carousel mode (0). While off, frames are dropped, nothing is drawn
/// and video_status() does nothing. Waits for a frame being drawn to finish. Starts off.
void video_set_active(int on);
int video_is_active(void);

/// The display mutex, for ui.cpp to push its canvas without racing the display task.
void video_lock(void);
void video_unlock(void);

/// One of the display task's two internal DMA band buffers (i = 0 or 1) and its size, for ui.cpp to borrow under
/// video_lock() while video is inactive (saves ui.cpp its own internal RAM).
uint16_t *video_band(int i, size_t *bytes);

#ifdef __cplusplus
}
#endif

#pragma once
// Simulator: opaque handle and the one call mode_avatar.c makes (sim/src/fake_board.c).
typedef void *av_render_handle_t;
#ifdef __cplusplus
extern "C" {
#endif
int av_render_reset(av_render_handle_t h);
#ifdef __cplusplus
}
#endif

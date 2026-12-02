#pragma once

#include <stdbool.h>
#include <stddef.h>

/// Remember the server URL and where room passes come from (next_token), and start the stats log. No room yet: the
/// avatar mode (mode_avatar.c) joins one with example_join() when the guest starts it.
void room_init(const char *server_url, bool (*next_token)(char *out, size_t len));

/// Join a fresh room with the next room pass, publishing the mic and playing the avatar's audio.
bool example_join(void);

/// Leave the room (cancels a held push-to-talk and tells the agent to stop sending frames first).
void leave_room(void);

/// True while a room exists (connecting, connected, or reconnecting).
bool example_room_open(void);

/// True when a server URL and room passes were provisioned (tools/yap_provision.py).
bool example_configured(void);

/// Yellow button down/up in the avatar mode: push-to-talk, or wake a room that went to sleep.
void example_ptt(bool down);

/// Room housekeeping (hello retries, the "no agent" check, agent-ended rooms). Call every ~20 ms in the avatar mode.
void example_service(void);

/// Frame size (px) to ask the agent for in the hello (default 155).
void example_set_frame_size(int px);

/// Frame rate, JPEG quality and channel to ask the agent for in the hello (default 15 fps, quality 60, lossy).
void example_set_stream(int fps, int quality, bool reliable);

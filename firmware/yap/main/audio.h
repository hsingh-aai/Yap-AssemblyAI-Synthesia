#pragma once
// Mic and speaker for the carousel modes that don't use LiveKit (Blurt, Scrib).
//
// The ES8311 does both directions on one full-duplex I2S port at 16 kHz stereo (left = mic, right = DAC reference).
// Only one owner at a time: LiveKit's capture/render pipelines while the avatar mode is live, or this module.
// audio_start() opens both directions and runs a reader task (mic -> mono ring) and a writer task (ring -> speaker).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_RATE 16000

/// Take the codec (fails while an avatar room is open). Mic capture starts at once; the speaker amp stays off.
bool audio_start(void);
/// Stop both tasks, close the codec, amp off. Safe to call when not started.
void audio_stop(void);
bool audio_running(void);

/// Up to max_samples of 16 kHz mono mic audio, waiting up to timeout_ms for the first. Returns samples read.
size_t audio_mic_read(int16_t *out, size_t max_samples, uint32_t timeout_ms);
/// Drop everything the mic has buffered (e.g. just before a recording starts).
void audio_mic_flush(void);
/// Peak and RMS (0..32767) of the latest 20 ms mic block.
void audio_mic_level(uint16_t *peak, uint16_t *rms);
/// Mic blocks dropped because nobody read them in time (since audio_start).
uint32_t audio_mic_overruns(void);

/// Queue 16 kHz mono samples for the speaker, waiting up to timeout_ms for room. Returns samples queued.
size_t audio_play(const int16_t *pcm, size_t samples, uint32_t timeout_ms);
/// Samples queued but not yet handed to the codec.
size_t audio_play_queued(void);
/// Drop queued playback (barge-in).
void audio_play_flush(void);

/// Speaker amplifier on/off (off when idle: an idle amp hisses).
void audio_speaker(bool on);

#ifdef __cplusplus
}
#endif

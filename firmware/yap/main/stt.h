#pragma once
// AssemblyAI Universal Streaming (v3) from the watch: 16 kHz mono PCM over a TLS WebSocket, transcripts back as JSON.
// Written from AssemblyAI's API reference (wss://streaming.assemblyai.com/v3/ws), not copied from other firmware.
//
// One session at a time. The API key comes from NVS (namespace "aai", key "key", written by
// tools/yap_provision.py --aai); it is never compiled in or logged.
//
//   stt_start()  -> connects in the background (the mic keeps buffering meanwhile)
//   stt_ready()  -> the server said Begin: send audio with stt_send()
//   stt_text()   -> finished turns so far + the turn still being spoken
//   stt_finish() -> asks the server to flush the last turn and end; poll stt_done()
//   stt_stop()   -> closes and frees everything (call from the mode's leave too)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// True if an AssemblyAI key is stored on the watch.
bool stt_has_key(void);

/// Open a session. False if there's no key or the client couldn't be created.
bool stt_start(void);
/// The server has accepted the session (Begin received).
bool stt_ready(void);
/// Something went wrong (connection, auth, server close). why() says what, in words.
bool stt_failed(void);
const char *stt_why(void);

/// Send 16 kHz mono PCM. AssemblyAI wants 20..1000 ms per message (50 ms = 800 samples is the sweet spot).
bool stt_send(const int16_t *pcm, size_t samples);

/// Copy out the transcript: finished turns (formatted) and the turn in progress. Returns a counter that changes
/// whenever either changes, so callers can skip redraws.
uint32_t stt_text(char *final, size_t final_len, char *partial, size_t partial_len);

/// Ask the server to finish (Terminate). It sends the last formatted turn, then Termination.
void stt_finish(void);
/// Termination received (or the connection ended).
bool stt_done(void);

/// Close the session and free the client. Safe to call any time.
void stt_stop(void);

#ifdef __cplusplus
}
#endif

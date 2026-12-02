#pragma once
// The scripted backend's canned content: what "the user" says to Blurt and Notetaker, what the LLM answers, which
// Wi-Fi networks are around. Edit sim/src/script.cpp to change or add them (README explains).

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;        // "stt <name>" in a scenario picks it
    const char *turns[8];    // formatted final turns, in order; partials are built from them word by word
    const char *summary;     // the LLM Gateway's answer when Notetaker summarises it (NULL: a generic one)
} sim_transcript_t;

typedef struct {
    const char *ssid;
    int8_t rssi;
    const char *password;    // NULL = open network
    bool out_of_range;       // joining it fails with "out of range"
} sim_network_t;

extern const sim_transcript_t sim_transcripts[];
extern const int sim_transcript_count;
extern const sim_network_t sim_networks[];
extern const int sim_network_count;

/// Find a transcript by name (NULL if none).
const sim_transcript_t *sim_transcript_find(const char *name);

/// The unformatted partial of a turn after `words` words ("Okay, so this" -> "okay so this"). Returns the word count
/// of the whole turn.
int sim_partial(const char *turn, int words, char *out, int out_len);

// Timing of the scripted services, in ms (short enough for a brisk demo, long enough to see each state).
#define SIM_STT_READY_MS     450   // Begin arrives
#define SIM_STT_FIRST_MS     700   // after Begin, before the first word (time to see "listening...")
#define SIM_STT_WORD_MS      170   // one more partial word
#define SIM_STT_TURN_GAP_MS  450   // after a final, before the next turn starts
#define SIM_STT_TERM_MS      350   // Terminate -> Termination
#define SIM_LLM_MS           1400  // summary answer
#define SIM_LLM_FAIL_MS      700
#define SIM_WIFI_SCAN_MS     900
#define SIM_WIFI_JOIN_MS     1300

#ifdef __cplusplus
}
#endif

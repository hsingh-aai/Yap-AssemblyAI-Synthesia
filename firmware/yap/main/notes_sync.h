#pragma once
// Notetaker notes saved to the dashboard (notes-web on Vercel): each finished note is posted over Wi-Fi in the
// background, with the transcript. The URL and token come from NVS namespace "notes" (keys "url", "tok"), written by
// tools/yap_provision.py when avatar/.env has NOTES_URL and NOTES_TOKEN. Without them nothing is sent.

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Post one note (copied; returns at once). `summarized` is false when the notes are the fallback transcript.
void notes_sync_save(const char *notes, const char *transcript, bool summarized);

#ifdef __cplusplus
}
#endif

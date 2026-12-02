#pragma once
// AssemblyAI LLM Gateway from the watch: one chat completion over HTTPS, run in a background task so the face keeps
// drawing. Written from AssemblyAI's API reference (POST https://llm-gateway.assemblyai.com/v1/chat/completions).
//
// The key is the same one streaming uses (NVS "aai"/"key"); it is never compiled in or logged. The model comes from
// NVS "aai"/"llm" if set (provision with AAI_LLM_MODEL in .env), else LLM_DEFAULT_MODEL. Not every key can use every
// model: on 12 Nov 2026 Merv's key could use only qwen3.5-4b-32k-fast and gemma-4-31b.
//
//   llm_start()  -> request sent in the background
//   llm_done()   -> answer (or failure) is in: llm_result() / llm_why()
//   llm_cancel() -> forget it (leaving the mode); a request still in flight finishes on its own and is dropped

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LLM_DEFAULT_MODEL "gemma-4-31b"

/// Ask: system prompt + one user message. False if it couldn't start (no key, out of memory); llm_why() says why.
bool llm_start(const char *system, const char *user, int max_tokens);
/// The latest request finished (successfully or not).
bool llm_done(void);
/// It finished and failed. llm_why() says what, in words.
bool llm_failed(void);
const char *llm_why(void);
/// Copy out the answer, cleaned for the watch's fonts (ASCII, no markdown). Returns its length.
size_t llm_result(char *out, size_t len);
/// Drop the current request.
void llm_cancel(void);

#ifdef __cplusplus
}
#endif

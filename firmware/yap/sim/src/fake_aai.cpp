// Scripted AssemblyAI services: streaming STT (stt.h) and the LLM Gateway (llm.h). Same calls and states as the real
// clients; the words come from sim/src/script.cpp on a timeline measured from when each session starts. No network,
// no keys.

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <mutex>
#include <string>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#include "llm.h"
#include "notes_sync.h"
#include "stt.h"

#include "script.h"
#include "sim.h"

static const char *TAG = "sim_aai";

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

// ---------------------------------------------------------------------------------------------------------------
// Streaming STT
// ---------------------------------------------------------------------------------------------------------------
static std::mutex stt_mtx;
static struct {
    bool open, failed, finishing;
    sim_outcome_t outcome;
    const sim_transcript_t *tr;
    int64_t t0, t_finish;
    char why[64];
} stt;
static int stt_rotation;
static bool stt_said_ready;
static int stt_finals_logged, stt_partial_logged;  // for the log lines scenarios wait on
static const sim_transcript_t *last_transcript;  // what Notetaker will summarise

bool stt_has_key(void)
{
    nvs_handle_t h;
    if (nvs_open("aai", NVS_READONLY, &h) != ESP_OK) return false;
    char key[80];
    size_t n = sizeof key;
    bool ok = nvs_get_str(h, "key", key, &n) == ESP_OK && key[0];
    nvs_close(h);
    return ok;
}

bool stt_start(void)
{
    std::lock_guard<std::mutex> lk(stt_mtx);
    if (!stt_has_key()) {
        strlcpy(stt.why, "no AssemblyAI key", sizeof stt.why);
        return false;
    }
    const sim_transcript_t *tr = sim_transcript_find(sim_knobs.stt_script);
    if (!tr) {  // take turns: blurt, note, long, ...
        tr = &sim_transcripts[stt_rotation % sim_transcript_count];
        stt_rotation++;
    }
    stt.tr = tr;
    last_transcript = tr;
    stt.outcome = sim_should_fail(sim_knobs.stt) ? SIM_FAIL : sim_knobs.stt;
    stt.open = true;
    stt.failed = stt.finishing = false;
    stt.t0 = now_ms();
    stt.why[0] = 0;
    stt_said_ready = false;
    stt_finals_logged = stt_partial_logged = 0;
    ESP_LOGI(TAG, "STT session: transcript '%s'%s", tr->name,
             stt.outcome == SIM_FAIL ? " (will fail)" : stt.outcome == SIM_SILENT ? " (silent)" : "");
    return true;
}

// Transcript at time t (ms since start). Returns an event counter (changes whenever the text does).
static uint32_t stt_at(int64_t t, bool flush_partial, std::string *fin, std::string *part)
{
    fin->clear();
    part->clear();
    if (stt.outcome != SIM_OK || t < SIM_STT_READY_MS + SIM_STT_FIRST_MS) return 1;
    int64_t tt = SIM_STT_READY_MS + SIM_STT_FIRST_MS;
    uint32_t events = 1;
    for (int i = 0; i < 8 && stt.tr->turns[i]; i++) {
        const char *turn = stt.tr->turns[i];
        char tmp[512];
        int nw = sim_partial(turn, 0, tmp, sizeof tmp);
        int64_t t_final = tt + (int64_t)nw * SIM_STT_WORD_MS + SIM_STT_WORD_MS;
        if (t >= t_final) {
            if (!fin->empty()) *fin += " ";
            *fin += turn;
            events += nw + 1;
            tt = t_final + SIM_STT_TURN_GAP_MS;
            continue;
        }
        int words = t < tt ? 0 : (int)((t - tt) / SIM_STT_WORD_MS) + 1;
        if (words > nw) words = nw;
        if (words > 0 && flush_partial) {  // Terminate: the server formats the turn in progress
            if (!fin->empty()) *fin += " ";
            *fin += turn;
            events += 1000;
        } else if (words > 0) {
            sim_partial(turn, words, tmp, sizeof tmp);
            *part = tmp;
            events += words;
        }
        break;
    }
    return events;
}

bool stt_ready(void)
{
    std::lock_guard<std::mutex> lk(stt_mtx);
    bool r = stt.open && stt.outcome != SIM_FAIL && now_ms() - stt.t0 >= SIM_STT_READY_MS;
    if (r && !stt_said_ready) { stt_said_ready = true; ESP_LOGI(TAG, "STT ready (Begin)"); }
    return r;
}

bool stt_failed(void)
{
    std::lock_guard<std::mutex> lk(stt_mtx);
    if (stt.open && stt.outcome == SIM_FAIL && now_ms() - stt.t0 >= 700 && !stt.failed) {
        stt.failed = true;
        ESP_LOGW(TAG, "STT failed (scripted)");
        strlcpy(stt.why, "lost the connection", sizeof stt.why);
    }
    return stt.failed;
}

const char *stt_why(void) { return stt.why[0] ? stt.why : "unknown error"; }

bool stt_send(const int16_t *pcm, size_t samples)
{
    (void)pcm;
    std::lock_guard<std::mutex> lk(stt_mtx);
    return stt.open && samples >= 320 && samples <= 16000;
}

uint32_t stt_text(char *final, size_t final_len, char *partial, size_t partial_len)
{
    std::lock_guard<std::mutex> lk(stt_mtx);
    std::string f, p;
    uint32_t v = 0;
    if (stt.open) {
        int64_t t = now_ms() - stt.t0;
        bool done = stt.finishing && now_ms() - stt.t_finish >= SIM_STT_TERM_MS;
        if (stt.finishing) t = stt.t_finish - stt.t0;  // nothing new after Terminate
        v = stt_at(t, done, &f, &p) + (done ? 5000 : 0);
        int finals = 0;
        for (int i = 0; i < 8 && stt.tr->turns[i]; i++) {
            if (f.find(stt.tr->turns[i]) != std::string::npos) finals = i + 1;
        }
        while (stt_finals_logged < finals) ESP_LOGI(TAG, "STT final %d", ++stt_finals_logged);
        if (!p.empty() && stt_partial_logged < finals + 1) {
            stt_partial_logged = finals + 1;
            ESP_LOGI(TAG, "STT partial turn %d", stt_partial_logged);
        }
    }
    if (final_len) strlcpy(final, f.c_str(), final_len);
    if (partial_len) strlcpy(partial, p.c_str(), partial_len);
    return v;
}

void stt_finish(void)
{
    std::lock_guard<std::mutex> lk(stt_mtx);
    if (stt.open && !stt.finishing) {
        stt.finishing = true;
        stt.t_finish = now_ms();
    }
}

bool stt_done(void)
{
    std::lock_guard<std::mutex> lk(stt_mtx);
    bool d = stt.open && stt.finishing && stt.outcome != SIM_FAIL && now_ms() - stt.t_finish >= SIM_STT_TERM_MS;
    static int64_t logged_for;
    if (d && logged_for != stt.t_finish) { logged_for = stt.t_finish; ESP_LOGI(TAG, "STT done (Termination)"); }
    return d;
}

void stt_stop(void)
{
    std::lock_guard<std::mutex> lk(stt_mtx);
    stt.open = false;
}

// ---------------------------------------------------------------------------------------------------------------
// LLM Gateway
// ---------------------------------------------------------------------------------------------------------------
static std::mutex llm_mtx;
static struct {
    bool busy, fail;
    int64_t t0;
    std::string answer;
} llm;

bool llm_start(const char *system, const char *user, int max_tokens)
{
    (void)system;
    (void)max_tokens;
    std::lock_guard<std::mutex> lk(llm_mtx);
    llm.busy = true;
    llm.fail = sim_should_fail(sim_knobs.llm);
    llm.t0 = now_ms();
    if (last_transcript && last_transcript->summary) {
        llm.answer = last_transcript->summary;
    } else {  // a plausible generic answer from the first words of what was said
        char first[80] = "";
        int words = 0;
        const char *p = user ? user : "";
        size_t o = 0;
        for (; *p && o < sizeof first - 1; p++) {
            if (*p == ' ' && ++words == 7) break;
            first[o++] = *p;
        }
        first[o] = 0;
        llm.answer = std::string("A voice note that starts: ") + first + "...\nTo do: nothing";
    }
    ESP_LOGI(TAG, "LLM request (%u chars)%s", (unsigned)strlen(user ? user : ""), llm.fail ? " (will fail)" : "");
    return true;
}

bool llm_done(void)
{
    std::lock_guard<std::mutex> lk(llm_mtx);
    bool d = llm.busy && now_ms() - llm.t0 >= (llm.fail ? SIM_LLM_FAIL_MS : SIM_LLM_MS);
    static int64_t logged_for;
    if (d && logged_for != llm.t0) { logged_for = llm.t0; ESP_LOGI(TAG, "LLM %s", llm.fail ? "failed (scripted)" : "answered"); }
    return d;
}

bool llm_failed(void)
{
    std::lock_guard<std::mutex> lk(llm_mtx);
    return llm.busy && llm.fail && now_ms() - llm.t0 >= SIM_LLM_FAIL_MS;
}

const char *llm_why(void) { return "model not allowed for this key"; }

size_t llm_result(char *out, size_t len)
{
    std::lock_guard<std::mutex> lk(llm_mtx);
    strlcpy(out, llm.answer.c_str(), len);
    return strlen(out);
}

void llm_cancel(void)
{
    std::lock_guard<std::mutex> lk(llm_mtx);
    llm.busy = false;
}

// The dashboard upload: the sim has no network, so it only logs what the watch would send.
void notes_sync_save(const char *notes, const char *transcript, bool summarized)
{
    ESP_LOGI("notes_sync", "NOTES (sim) would save %s note: %u chars of notes, %u of transcript",
             summarized ? "a summarized" : "an unsummarized", (unsigned)strlen(notes ? notes : ""),
             (unsigned)strlen(transcript ? transcript : ""));
}

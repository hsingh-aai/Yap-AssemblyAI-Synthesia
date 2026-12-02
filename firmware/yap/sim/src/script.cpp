// Canned content for the scripted backend. Add a transcript here, then pick it in a scenario with "stt <name>".

#include "script.h"

#include <ctype.h>
#include <string.h>

const sim_transcript_t sim_transcripts[] = {
    {
        "blurt",
        { "Okay, so this is Blurt on the StopWatch.",
          "Every word I say shows up on the watch while I'm still talking.",
          "It's AssemblyAI's streaming model, straight from the watch over Wi-Fi." },
        "Blurt shows live speech-to-text on the StopWatch.\nTo do: nothing",
    },
    {
        "note",
        { "Quick note from the Synthesia sync.",
          "We agreed the demo opens with the avatar, then Blurt, then Notetaker.",
          "Priya will send the final venue map by Friday.",
          "I need to charge all six watches the night before and bring spare USB-C cables." },
        "Demo order agreed: the avatar first, then Blurt, then Notetaker.\n"
        "To do:\n"
        "- Priya sends the venue map by Friday\n"
        "- Charge all six watches the night before\n"
        "- Bring spare USB-C cables",
    },
    {
        // Long enough to scroll lines off the top of the face, and to give the Notetaker fallback two pages.
        "long",
        { "Right, a longer one to see the transcript scroll.",
          "The round screen fits about eight lines, so older lines should slide off the top.",
          "The newest words always stay on screen, finished turns in white and the live turn in grey.",
          "If the summary fails, Notetaker still shows everything that was said, in pages.",
          "Tap for the next page, and tap on the last page to start a new note.",
          "That's the end of the long test." },
        NULL,
    },
};
const int sim_transcript_count = sizeof sim_transcripts / sizeof sim_transcripts[0];

// Nine networks: two pages of six on the Wi-Fi list. "Yap Demo" is the one the simulator boots on.
const sim_network_t sim_networks[] = {
    { "Yap Demo", -46, "yapyapyap", false },
    { "AssemblyAI Guest", -53, "streaming", false },
    { "Synthesia Event", -58, NULL, false },
    { "eduroam", -63, "eduroam-not-really", false },
    { "BT-Hub-7F2A", -68, "hub7f2a!", false },
    { "Pret Free WiFi", -72, NULL, false },
    { "VM8812345-2G", -77, "virgin8812", false },
    { "Pixel hotspot with a very long network name", -81, "pixel123", false },
    { "Basement AP", -90, "basement", true },
};
const int sim_network_count = sizeof sim_networks / sizeof sim_networks[0];

const sim_transcript_t *sim_transcript_find(const char *name)
{
    for (int i = 0; name && i < sim_transcript_count; i++)
        if (strcmp(sim_transcripts[i].name, name) == 0) return &sim_transcripts[i];
    return NULL;
}

int sim_partial(const char *turn, int words, char *out, int out_len)
{
    int n = 0, w = 0, o = 0;
    bool in_word = false;
    for (const char *p = turn; *p; p++) {
        if (*p == ' ') { in_word = false; continue; }
        if (!in_word) {
            in_word = true;
            n++;
            if (n <= words && o > 0 && o < out_len - 1) out[o++] = ' ';
        }
        if (n <= words && o < out_len - 1) {
            char c = *p;
            if (isalnum((unsigned char)c) || c == '\'' || c == '-') out[o++] = (char)tolower((unsigned char)c);
        }
    }
    (void)w;
    if (out_len > 0) out[o < out_len ? o : out_len - 1] = 0;
    return n;
}

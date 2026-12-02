# Where this firmware came from

`firmware/yap` started as a copy of `firmware/lk_watch` from Merveen Pandoo's
(Synthesia) repo `merv-synth/assemblyai-hackathon-avatar`, commit `27610eb`
(25 Nov 2026), brought in on 1 Dec 2026. That firmware is itself a port of
this repo's Pocket Voice modes (Blurt, Notetaker, Jack, Wi-Fi) onto ESP-IDF,
plus the part this repo could not do: the watch joins a LiveKit room and shows
the live Synthesia avatar, sent by the agent as small JPEG data packets.
`avatar/stopwatch.py` (the agent-side frame relay) and `tools/yap_provision.py`
come from the same commit.

Neither repo has a licence file yet. Synthesia's code is here for the joint
AssemblyAI x Synthesia event; agree the terms with Merveen before it goes
anywhere else.

Third-party code inside: `components/jpegdec` is Larry Bank's JPEGDEC under
its own LICENSE (Apache 2.0); the LiveKit ESP32 SDK, M5GFX and the ES8311
driver come from the ESP component registry at build time.

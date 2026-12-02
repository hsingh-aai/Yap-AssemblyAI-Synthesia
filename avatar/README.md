# Juno, the Yap avatar

Juno is a Synthesia interactive avatar (Jenny's face, AssemblyAI's aai-kyla
voice) that you talk to on the watch's Yap mode or on a booth monitor. She
replaced Jack the Roaster, the old pumpkin persona from the Voice Agent API,
in December 2026. Her persona is `PERSONA` and `GREETING` in `agent.py`.

## On the watch too, since December

It used to live only on the booth screen: the watch can't decode WebRTC video.
Synthesia's Merveen Pandoo found the way round it, and `firmware/yap` is their
firmware (see `firmware/yap/ORIGIN.md`). The watch joins the LiveKit room
itself, and this agent, already in the room, turns the avatar's video into
155 px JPEGs and sends them as LiveKit data packets (`stopwatch.py`, their code,
unchanged). The voice arrives as an ordinary audio track.

When the first participant is a `watch-…` identity the agent switches to
push-to-talk: hold yellow, talk, let go. A browser gets hands-free talking as
before. Either way the session ends after 60 s with nobody talking, or if the
avatar drops, and the room is deleted: on a plan that allows one avatar at a
time, a forgotten watch would otherwise hold it for everyone.

Test without a watch, against the running agent:

```bash
.venv/bin/python scripts/fake_watch.py --control data --size 155 --fps 20 --seconds 20
```

## Where it runs

On **LiveKit Cloud** (project `test-harnoor`). Synthesia's avatar worker is
hosted on their side and dials *into* your room from the internet, so the
LiveKit server has to be publicly reachable. Cloud already is. A self-hosted
`livekit-server` works too, but only behind a public tunnel, and that also
exposes its credentials to the internet — so don't run it with the `--dev`
defaults (`devkey` / `secret`) if you go that way.

## What is different from the quickstart

* **Everything is AssemblyAI, on one key.** STT via
  `livekit-plugins-assemblyai`, with AssemblyAI's endpointing model deciding
  when a turn ends. The LLM via the LLM Gateway, which speaks OpenAI's
  dialect so the `openai` plugin drives it with just a `base_url`. And the
  voice via `assemblyai.TTS` — first audio in about 0.1 s in a live room.
  No OpenAI key, no Cartesia, no LiveKit Inference.
* **Pick a non-reasoning model.** `claude-haiku-5-5` answered the old persona's prompt
  with `reasoning_tokens=120` and an **empty string**: it spent its whole
  budget thinking. `gemini-3.5-flash-lite` answers in 0.9 s with none, and is
  what the firmware's Scrib (notetaker) already uses.
* **The greeting goes straight to the voice** with `session.say()`. It is a
  fixed line (`GREETING`), so asking the LLM to repeat it cost a
  round trip — and failed outright behind the gateway, because Gemini rejects
  a request with no user turn (`at least one contents field is required`).
  The quickstart's OpenAI Realtime model tolerated that; Gemini does not.
* `agent_name` is `yap` in `agent.py`, `server.py` and `tools/yap_provision.py`.
  Those must match or the worker never joins the room.
* The quickstart's `realtime_preflight.py` shim is gone: it only existed to
  give Realtime models the head start LiveKit already gives cascaded ones.

## Restarting the worker leaves orphans

When the worker is killed mid-session, LiveKit Cloud re-dispatches the
abandoned room's job to the next worker that registers — and each job pulls
in its own Synthesia avatar session, which spends interactive-avatar quota.
After a restart, check and clear them:

```bash
lk room list
lk room delete <name>
```

## Running it

```bash
cd avatar
python3 -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt
```

`lk cloud auth`, then `lk app env -w -d lk.env` writes the three LiveKit
values to a side file. Copy them into `.env` by hand; pointing `lk app env`
straight at `.env` risks it rewriting the keys already there.

Then, in two terminals:

```bash
python agent.py dev
python server.py
```

Open <http://localhost:8080> and press Start. Do not use
`python agent.py console` — it runs a mock room and the avatar never appears.

## Keys

`.env` is gitignored and `.env.example` is the committed copy with the values
stripped. `SYNTHESIA_API_KEY` is server-side only and must never reach the
browser. `AVATAR_ID` is Jenny, with the AssemblyAI voice `aai-kyla` (the pairing Synthesia's own StopWatch agent uses); Kenji, the "Aristotle" face, was the one before
ships with; a custom avatar has to be converted with
`POST /api/interactive-avatars/avatars` and polled until its status is
`completed`.

Synthesia's own voices are not available through this API, which is fine:
the voice is AssemblyAI's.

[qs]: https://github.com/synthesia-ai/interactive-avatar-quickstarts

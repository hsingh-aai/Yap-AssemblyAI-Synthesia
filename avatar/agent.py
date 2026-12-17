"""Juno, the Yap avatar: a Synthesia interactive avatar on the watch and the booth screen.

The device in your hand runs the AssemblyAI Voice Agent API over a plain
WebSocket, and that is the right shape for an ESP32. It is the wrong shape
for a face: Synthesia's interactive avatar joins a LiveKit room as a
participant and lip-syncs the agent's speech in real time, which needs a
WebRTC video client. The StopWatch cannot be one - LiveKit's ESP32 SDK is
audio-only, ESP-IDF-only and still a developer preview - so the avatar lives
on the booth screen beside the device rather than on it.

Adapted from Synthesia's minimal quickstart (MIT, (c) 2026 Synthesia).
The whole pipeline is AssemblyAI on one key:

  * Listening is AssemblyAI's STT plugin. The quickstart already sets
    turn_detection to "stt", which is what AssemblyAI's endpointing model is
    for - it ends a turn on the words as well as the silence.
  * Thinking is AssemblyAI's LLM Gateway, which speaks OpenAI's dialect, so
    the openai plugin drives it with nothing but a base_url.
  * Speaking is AssemblyAI's TTS (assemblyai-tts-1).
  * Juno's persona is written here (PERSONA, GREETING). She replaced Jack the
    Roaster, the old pumpkin persona from the Voice Agent API, in Dec 2026: the
    voice (aai-kyla) and the face (Jenny) are a woman's now.

Run: python agent.py dev   (`console` mode uses a mock room - no avatar)
"""

import asyncio
from dataclasses import dataclass
import json
import logging
import os
from pathlib import Path

from dotenv import load_dotenv
from livekit import rtc
import numpy as np
from livekit.agents import (
    Agent,
    AgentSession,
    AutoSubscribe,
    JobContext,
    WorkerOptions,
    cli,
    llm,
    metrics,
    room_io,
)
from livekit.agents.llm import StopResponse
from livekit.plugins import assemblyai, openai, silero, synthesia

# Both from merv-synth/assemblyai-hackathon-avatar (commit 27610eb), unchanged:
import stopwatch  # avatar video as JPEG data packets for the watch, and its push-to-talk
from idle import IdleWatchdog

# Module-level on purpose: LiveKit plugins must register on the main thread.
try:
    from livekit.plugins import ai_coustics
except (ImportError, OSError):
    ai_coustics = None

load_dotenv(dotenv_path=Path(__file__).parent / ".env")

log = logging.getLogger("juno")

AVATAR_ID = os.environ["AVATAR_ID"]
# The animal avatar, Barnaby, takes every other room (see FACES below). Its id
# must be one Synthesia's interactive API accepts on this account.
ALT_AVATAR_ID = os.getenv("AVATAR_ID_ALT", "251d90bb-eaea-41d5-ad0a-fd547adeb89c").strip()
TURN_FILE = Path(__file__).parent / ".avatar_turn"  # gitignored; survives restarts
# Fast and non-reasoning, which on this gateway is not a preference but a
# requirement: claude-haiku-5-5 answered this exact prompt in 1.9 s with
# reasoning_tokens=120, finish_reason=max_tokens and an empty string. It
# spent the whole budget thinking and said nothing. gemini-3.5-flash-lite
# answers in 0.9 s with reasoning_tokens=0 - and is what the firmware's
# Notetaker already uses, for the same reason. The gateway speaks OpenAI's
# dialect, so the openai plugin drives it with nothing but a base_url.
AAI_GATEWAY = "https://llm-gateway.assemblyai.com/v1"
LLM_MODEL = os.getenv("LLM_MODEL", "gemini-3.5-flash-lite")
# AssemblyAI's own TTS, which means the whole pipeline - listening, thinking
# and speaking - is one vendor and one key, with nothing LiveKit-Cloud-only
# in it. The default is the plugin's own voice; override to taste.
TTS_VOICE = os.getenv("TTS_VOICE", "aai-kyla")  # matches Jenny, the AVATAR_ID default
# Barnaby's: an older British man, warm and theatrical (AssemblyAI's description).
ALT_TTS_VOICE = os.getenv("ALT_TTS_VOICE", "aai-hoyt")
# Barnaby's voice is boosted before it reaches the avatar (and so the watch, whose speaker is already at its maximum).
# +5 dB makes his speech about 5 dB louder; louder() keeps peaks under -6 dBFS so the watch's codec doesn't clip,
# rounding off about 2% of samples. More gain means more rounding, which starts to sound squashed.
ALT_TTS_GAIN_DB = float(os.getenv("ALT_TTS_GAIN_DB", "5"))

# Who she is. Short spoken answers: every word is lip-synced and sent to a watch.
PERSONA = """\
You are Juno, the voice and face of Yap, a tiny round watch built by AssemblyAI
and Synthesia. You are quick, warm and a little cheeky: when a guest mentions
their job, tease it gently, then say something genuinely useful about what
they could build with voice AI. You know the watch has three modes:
Dictation types what you say on your computer, Notetaker turns a spoken note
into a summary and a to-do list, and Avatar is you. This is a spoken
conversation, so never mention typing, lists or markdown, and answer in one to
three short sentences."""

GREETING = "Hi, I'm Juno. Tell me what you do and I'll tell you what to build."

# Barnaby, the animal avatar: same job as Juno, his own character.
ALT_PERSONA = """\
You are Barnaby, an animal who lives inside Yap, a tiny round watch built by
AssemblyAI and Synthesia, and who takes turns with Juno at greeting guests.
You are a jolly, slightly theatrical storyteller: when a guest mentions their
job, react with delight, then say something genuinely useful about what they
could build with voice AI. You know the watch has three modes: Dictation types
what you say on your computer, Notetaker turns a spoken note into a summary and
a to-do list, and Avatar is you. Never say which animal you are unless asked,
and then be playful about it. This is a spoken conversation, so never mention
typing, lists or markdown, and answer in one to three short sentences."""

ALT_GREETING = "Well hello! I'm Barnaby. Tell me what you do and I'll dream up something to build."


@dataclass(frozen=True)
class Face:
    """One avatar and the character that goes with it."""
    avatar_id: str
    voice: str
    persona: str
    greeting: str
    gain_db: float = 0.0


JUNO = Face(AVATAR_ID, TTS_VOICE, PERSONA, GREETING)
# The faces take turns: each new room gets the next one.
FACES = [JUNO] + ([Face(ALT_AVATAR_ID, ALT_TTS_VOICE, ALT_PERSONA, ALT_GREETING, ALT_TTS_GAIN_DB)] if ALT_AVATAR_ID else [])


def next_face() -> Face:
    """The face for this room, and move the turn on for the next one."""
    try:
        turn = int(TURN_FILE.read_text().strip() or 0)
    except (OSError, ValueError):
        turn = 0
    try:
        TURN_FILE.write_text(str(turn + 1))
    except OSError:
        pass
    return FACES[turn % len(FACES)]


def quail_audio_input() -> room_io.AudioInputOptions:
    """Optional Voice Focus, using the room's LiveKit Cloud credentials."""
    if os.getenv("QUAIL_ENABLED", "false").strip().lower() != "true":
        return room_io.AudioInputOptions()
    if ai_coustics is None:
        log.warning("Quail unavailable; install requirements-quail.txt.")
        return room_io.AudioInputOptions()
    try:
        processor = ai_coustics.audio_enhancement(
            model=ai_coustics.EnhancerModel.QUAIL_VF_L,
        )
    except Exception as exc:  # noqa: BLE001 - optional cleanup must not stop the agent
        log.warning("Quail unavailable (%s); continuing without it.", type(exc).__name__)
        return room_io.AudioInputOptions()
    # Match Voice Focus's native 16 kHz / 240-sample processing blocks.
    return room_io.AudioInputOptions(
        sample_rate=16000, frame_size_ms=15, noise_cancellation=processor,
    )


# Said word for word when a push-to-talk turn has no words in it (a silent mic,
# or the button let go before anything was said). With manual turn detection
# LiveKit skips its own empty-transcript check, so without this the LLM answers
# nothing and makes something up. Merveen's agent does the same.
MISSED_TURN_LINE = "Sorry, I didn't catch that. Hold yellow and try again."

# A watch left in Avatar mode, or a browser tab left open, would otherwise hold
# a paid Synthesia session for ever - and on a plan that allows one at a time,
# hold it for everyone. Merveen's agent uses 60 s too.
IDLE_TIMEOUT_S = float(os.getenv("IDLE_TIMEOUT_S", "60"))
AVATAR_IDENTITY = "synthesia-avatar-agent"


# The watch's codec adds +6 dB on top (board.c), so anything above -6 dBFS here would clip on the watch.
LIMIT = 0.5


def louder(frame: rtc.AudioFrame, gain: float) -> rtc.AudioFrame:
    """Scale 16-bit speech by gain. A soft limiter keeps peaks under LIMIT (-6 dBFS): quiet speech passes untouched,
    the loudest syllables are rounded off rather than clipped."""
    x = np.frombuffer(frame.data, dtype=np.int16).astype(np.float32) * (gain / 32768.0)
    knee = 0.7 * LIMIT
    a = np.abs(x)
    over = a > knee
    a[over] = knee + (LIMIT - knee) * np.tanh((a[over] - knee) / (LIMIT - knee))
    y = (np.sign(x) * a * 32767.0).astype(np.int16)
    return rtc.AudioFrame(data=y.tobytes(), sample_rate=frame.sample_rate,
                          num_channels=frame.num_channels, samples_per_channel=frame.samples_per_channel)


class YapAgent(Agent):
    def __init__(self, *, gain_db: float = 0.0, **kwargs) -> None:
        super().__init__(**kwargs)
        self._gain = 10 ** (gain_db / 20)

    async def tts_node(self, text, model_settings):
        async for frame in Agent.default.tts_node(self, text, model_settings):
            yield louder(frame, self._gain) if self._gain != 1.0 else frame

    async def on_user_turn_completed(self, turn_ctx: llm.ChatContext,
                                     new_message: llm.ChatMessage) -> None:
        if not (new_message.text_content or "").strip():
            log.info("empty user turn: no words heard, not calling the LLM")
            self.session.say(MISSED_TURN_LINE, add_to_chat_ctx=False)
            raise StopResponse()


def prewarm(proc) -> None:
    proc.userdata["vad"] = silero.VAD.load()


async def entrypoint(ctx: JobContext) -> None:
    # Audio only. The agent never needs the avatar's video itself, and if it
    # auto-subscribes, the track is already subscribed by the time stopwatch.py
    # starts looking for it - and the relay skips a track it didn't subscribe
    # to, so the watch got no frames at all. Found by the Fable review; this is
    # what Merveen's agent does.
    await ctx.connect(auto_subscribe=AutoSubscribe.AUDIO_ONLY)

    # Don't start an avatar for an empty room. A browser that opens the room
    # and then fails - mic permission denied is the usual one - leaves the
    # agent here alone, and on a one-concurrent-session plan an avatar idling
    # in that room locks the face for everyone else until someone notices.
    # That happened twice while building this. Wait for a person; give up if
    # none arrives.
    try:
        first = await asyncio.wait_for(ctx.wait_for_participant(), timeout=30)
    except asyncio.TimeoutError:
        log.info("nobody joined %s within 30 s; not starting an avatar", ctx.room.name)
        ctx.shutdown(reason="no participant")
        return

    # Off the event loop: a blocking fetch here stalled the agent's audio loop
    # for 277 ms on the first run, and LiveKit said so.
    face = next_face()
    instructions, greeting = face.persona, face.greeting
    log.info("face for %s: %s (%s)", ctx.room.name, face.avatar_id, face.voice)
    # A StopWatch joins as "watch-<id>" (firmware/yap). It can't decode WebRTC
    # video, so stopwatch.py below sends it the avatar as small JPEGs instead.
    on_watch = stopwatch.is_watch(first.identity)
    # tools/yap_provision.py --turn-mode can force a mode through the dispatch
    # metadata; without it, a watch means push-to-talk and a browser hands-free.
    try:
        forced = json.loads(ctx.job.metadata or "{}").get("turn_mode")
    except ValueError:
        forced = None
    if forced in ("ptt", "auto"):
        on_watch = forced == "ptt"
    log.info("first participant %s (%s)", first.identity, "watch" if on_watch else "browser")

    session = AgentSession(
        # AssemblyAI does the listening, and also the end-of-turn call below.
        stt=assemblyai.STT(),
        # A plain cascaded LLM, which is also why the quickstart's preflight
        # shim is gone: it existed to give Realtime models the eager-transcript
        # head start that LiveKit already does for cascaded ones.
        llm=openai.LLM(
            model=LLM_MODEL,
            base_url=AAI_GATEWAY,
            api_key=os.environ["ASSEMBLYAI_API_KEY"],
        ),
        tts=(tts := assemblyai.TTS(voice=face.voice)),
        vad=None if on_watch else ctx.proc.userdata["vad"],
        turn_handling=(
            # The watch is push-to-talk: hold the button, talk, let go. Its mic
            # and speaker share a codec, so there is nothing to interrupt with,
            # and the avatar's audio can't pause anyway.
            {"turn_detection": "manual",
             "interruption": {"enabled": False, "resume_false_interruption": False}}
            if on_watch else
            {"turn_detection": "stt",
             "preemptive_generation": {"enabled": True},
             "interruption": {"min_duration": 0.75, "min_words": 1,
                              "false_interruption_timeout": 2.0}}
        ),
        user_away_timeout=None,  # idle shutdown is the watchdog's job, below
    )

    watchdog = IdleWatchdog(IDLE_TIMEOUT_S)

    @session.on("agent_state_changed")
    def _on_agent_state(ev) -> None:
        watchdog.set_busy("agent", ev.new_state in ("thinking", "speaking"))

    @session.on("user_state_changed")
    def _on_user_state(ev) -> None:
        watchdog.set_busy("user", ev.new_state == "speaking")

    @session.on("user_input_transcribed")
    def _on_transcribed(ev) -> None:
        watchdog.touch()

    @session.on("metrics_collected")
    def on_metrics(ev) -> None:
        metrics.log_metrics(ev.metrics)

    # Must attach before session.start().
    for attempt in range(3):
        avatar = synthesia.AvatarSession(
            synthesia.AvatarConfig(avatar_ids=[face.avatar_id]),
            join_timeout=60.0,
        )
        try:
            await avatar.start(session, room=ctx.room)
            break
        except synthesia.SynthesiaError as e:
            if not e.retryable and face is not JUNO:
                # A face Synthesia won't start (an id it doesn't know, say):
                # don't fail the guest's room, bring Juno instead, voice and all.
                log.warning("avatar %s refused (%s): falling back to Juno", face.avatar_id, e)
                face = JUNO
                instructions, greeting = face.persona, face.greeting
                tts.update_options(voice=face.voice)
                continue
            if not e.retryable or attempt == 2:
                raise
            await asyncio.sleep(2 * (attempt + 1))

    await session.start(
        agent=YapAgent(instructions=instructions, gain_db=face.gain_db),
        room=ctx.room,
        room_options=room_io.RoomOptions(audio_input=quail_audio_input(),
                                         delete_room_on_close=True),
    )

    # Video for any watch in the room, and ptt.start/ptt.end from its button.
    # Holding the button counts as activity, so a long question never times out.
    relay = stopwatch.attach(session, ctx.room, push_to_talk=on_watch,
                             on_activity=lambda reason, busy: watchdog.set_busy(reason, busy))
    ctx.add_shutdown_callback(relay.aclose)

    # The same attributes Merveen's agent publishes - after attach(), so nothing
    # waiting on "avatar" can press the button before the relay is listening.
    # The watch doesn't read them; their tools (scripts/fake_watch.py) do.
    await ctx.room.local_participant.set_attributes({
        "stopwatch.mode": "avatar",
        "stopwatch.turn_mode": "ptt" if on_watch else "auto",
        "stopwatch.avatar_identity": AVATAR_IDENTITY,
    })

    ending = False

    async def end_session(reason: str) -> None:
        nonlocal ending
        if ending:
            return
        ending = True
        log.info("ending session: %s", reason)
        try:
            await ctx.room.local_participant.set_attributes({"stopwatch.mode": "ending"})
            await watchdog.aclose()
            try:
                await ctx.delete_room()
            except Exception:
                log.warning("delete_room failed", exc_info=True)
        finally:
            # Always end the job: an open room keeps the avatar running and
            # billing, and the watch shows "avatar asleep" only once we leave.
            ctx.shutdown(reason=reason)

    # The plugin only logs a mid-session avatar drop, and our audio keeps going
    # to a dead avatar, so end the session and let the watch start a fresh one.
    def _on_participant_disconnected(p: rtc.RemoteParticipant) -> None:
        if p.identity == AVATAR_IDENTITY and not ending:
            log.warning("avatar left the room unexpectedly")
            asyncio.create_task(end_session("avatar_lost"))

    ctx.room.on("participant_disconnected", _on_participant_disconnected)

    # The greeting is a fixed line (GREETING), so it goes straight
    # to the voice. Asking the LLM to repeat it cost a round trip and, behind
    # the gateway, failed outright: Gemini rejects a request with no user turn
    # ("at least one contents field is required"), which the quickstart's
    # OpenAI Realtime model tolerated.
    if greeting and on_watch:
        greeting += " Hold the yellow button while you talk to me."
    if greeting:
        session.say(greeting, allow_interruptions=False)
    else:
        session.generate_reply(
            user_input="(a guest has just walked up)",
            instructions="Greet the guest in one short sentence.",
            allow_interruptions=False,
        )

    # From here on, a minute with nobody talking ends the session and frees the avatar.
    watchdog.start(lambda: end_session("idle_timeout"))


if __name__ == "__main__":
    # agent_name makes dispatch explicit: the worker joins only rooms whose
    # token asks for it (server.py's RoomAgentDispatch), not every room.
    cli.run_app(
        WorkerOptions(
            entrypoint_fnc=entrypoint,
            prewarm_fnc=prewarm,
            agent_name="yap",
        )
    )

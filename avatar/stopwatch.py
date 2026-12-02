"""StopWatch helper for LiveKit agents: show your Synthesia avatar on the watch and add push-to-talk.

The StopWatch (ESP32-S3) joins your LiveKit room itself with LiveKit's ESP32 SDK. It gets the avatar's
*audio* like any participant, but it can't decode WebRTC *video*, and SDK 0.3.12 can't make RPC calls.
This helper, running inside your agent, subscribes to the avatar's video, turns it into small JPEGs and
sends them to the watch as lossy data packets. The watch controls it with small JSON data packets.

Add to your agent (after `avatar.start(...)` and `session.start(...)`):

    import stopwatch
    stopwatch.attach(session, ctx.room)

Wire contract (full table in STOPWATCH.md):
- A participant whose identity starts with `watch-` gets frames automatically when it joins.
- Watch → agent, topic `stopwatch.control`, reliable, UTF-8 JSON:
    {"t":"hello","size":155,"fps":15,"quality":60,"sharpen":true,"pop":false,"reliable":false}   start/retune frames (all optional)
    {"t":"ptt","state":"down"} / {"t":"ptt","state":"up"} / {"t":"ptt","state":"cancel"}
    {"t":"bye"}                                       stop frames
- Agent → watch, topic `stopwatch.state`, reliable, UTF-8 JSON:
    {"t":"hello","ok":true,"topic":"stopwatch.frame","size":155,"fps":15,"quality":60}
    {"t":"state","s":"listening"|"thinking"|"speaking"|"idle"|"initializing"}
    {"t":"ptt","state":"up","transcript":"..."}
- Agent → watch, topic `stopwatch.frame`, lossy: `seq u32 LE | t_ms u32 LE | w u16 LE | h u16 LE | baseline JPEG`.
- The same actions also exist as RPCs (`stopwatch.hello`, `stopwatch.bye`, `ptt.start`, `ptt.end`,
  `ptt.cancel`) for clients that can call RPCs (browser, Python bridge).
"""

from __future__ import annotations

import asyncio
import io
import json
import logging
import struct
import time
from collections.abc import Callable
from dataclasses import dataclass, field

from livekit import rtc
from livekit.agents import AgentSession
from PIL import Image, ImageEnhance, ImageFilter

logger = logging.getLogger("stopwatch")

TOPIC_FRAME = "stopwatch.frame"
TOPIC_CONTROL = "stopwatch.control"
TOPIC_STATE = "stopwatch.state"
RPC_HELLO = "stopwatch.hello"
RPC_BYE = "stopwatch.bye"
RPC_PTT_START = "ptt.start"
RPC_PTT_END = "ptt.end"
RPC_PTT_CANCEL = "ptt.cancel"
WATCH_IDENTITY_PREFIX = "watch-"
ATTR_PUBLISH_ON_BEHALF = "lk.publish_on_behalf"
HEADER = struct.Struct("<IIHH")  # seq, t_ms, width, height

MAX_SIZE = 466  # the StopWatch screen
MAX_PACKET_BYTES = 14_000  # stay under LiveKit's ~15 KiB data packet limit


def is_watch(identity: str, prefix: str = WATCH_IDENTITY_PREFIX) -> bool:
    return bool(prefix) and identity.startswith(prefix)


@dataclass
class Viewer:
    identity: str
    size: int = 155
    fps: float = 15.0
    quality: int = 60
    sharpen: bool = False
    pop: bool = False
    reliable: bool = False  # opt-in: frames on the reliable (retransmitted) channel instead of lossy
    in_flight: bool = False  # a publish for this viewer hasn't finished yet
    skipped: int = 0  # ticks skipped because the previous frame was still sending
    seq: int = 0
    next_t: float = 0.0
    sent: int = 0
    dropped: int = 0
    bytes: int = 0
    started: float = field(default_factory=time.monotonic)


def _clamp(v: object, lo: float, hi: float, default: float) -> float:
    try:
        f = float(v)  # type: ignore[arg-type]
    except (TypeError, ValueError):
        return default
    return max(lo, min(hi, f))


def _flag(v: object, default: bool) -> bool:
    return v if isinstance(v, bool) else default


def encode_jpeg(rgb: bytes, width: int, height: int, size: int, quality: int, *,
                sharpen: bool = False, pop: bool = False) -> bytes:
    """Centre-crop to a square, resize to `size` px, encode baseline JPEG (what JPEGDEC on the S3 wants).

    LANCZOS instead of bilinear: 512 → 155 px aliases badly with bilinear, and LANCZOS is both crisper and
    6–18% smaller at the same quality (measured on the bridge). `sharpen` adds a light unsharp mask (about +9%
    bytes); `pop` lifts colour and contrast a little.
    """
    img = Image.frombytes("RGB", (width, height), rgb)
    side = min(width, height)
    left, top = (width - side) // 2, (height - side) // 2
    if side != width or side != height:
        img = img.crop((left, top, left + side, top + side))
    if side != size:
        img = img.resize((size, size), Image.LANCZOS, reducing_gap=2.0)
    if sharpen:
        img = img.filter(ImageFilter.UnsharpMask(radius=0.8, percent=60, threshold=1))
    if pop:
        img = ImageEnhance.Contrast(ImageEnhance.Color(img).enhance(1.12)).enhance(1.06)
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=quality, optimize=True, progressive=False)
    return buf.getvalue()


def parse_control(data: bytes) -> dict | None:
    """Parse a `stopwatch.control` packet; None if it isn't a JSON object with a string `t`."""
    try:
        msg = json.loads(data.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError):
        return None
    if not isinstance(msg, dict) or not isinstance(msg.get("t"), str):
        return None
    return msg


class PushToTalk:
    """Button-driven turns for a session with `turn_detection="manual"`. Calls are serialised in order."""

    def __init__(self, session: AgentSession, *, tail_s: float = 0.5,
                 on_activity: Callable[[str, bool], None] | None = None) -> None:
        self._session = session
        self._tail_s = tail_s
        self._activity = on_activity or (lambda reason, busy: None)
        self._lock = asyncio.Lock()  # down/up arrive back to back; keep them in order
        self.held = False

    def install(self, room: rtc.Room) -> None:
        lp = room.local_participant

        async def rpc_start(data: rtc.RpcInvocationData) -> str:
            await self.start()
            return json.dumps({"ok": True})

        async def rpc_end(data: rtc.RpcInvocationData) -> str:
            return json.dumps({"ok": True, "transcript": await self.end()})

        async def rpc_cancel(data: rtc.RpcInvocationData) -> str:
            await self.cancel()
            return json.dumps({"ok": True})

        lp.register_rpc_method(RPC_PTT_START, rpc_start)
        lp.register_rpc_method(RPC_PTT_END, rpc_end)
        lp.register_rpc_method(RPC_PTT_CANCEL, rpc_cancel)
        self._session.input.set_audio_enabled(False)  # mic closed until the first button press

    async def start(self) -> None:
        async with self._lock:
            self.held = True
            self._activity("ptt", True)
            try:
                await self._session.interrupt(force=True)  # stop the avatar if it's still talking
            except RuntimeError:
                pass
            self._session.clear_user_turn()
            self._session.input.set_audio_enabled(True)

    async def end(self) -> str | None:
        async with self._lock:
            if not self.held:
                return None
            # Mic frames are still in flight when the button comes up: keep listening for a short tail
            # so the last words reach STT before the flush (lost otherwise in the 10 Nov live test).
            if self._tail_s > 0:
                await asyncio.sleep(self._tail_s)
            self._session.input.set_audio_enabled(False)
            self.held = False
            self._activity("ptt", False)
            fut = self._session.commit_user_turn(transcript_timeout=10.0, stt_flush_duration=2.0)
        try:
            return await asyncio.wait_for(asyncio.shield(fut), timeout=8.0)
        except asyncio.TimeoutError:
            return None

    async def cancel(self) -> None:
        async with self._lock:
            self._session.input.set_audio_enabled(False)
            self.held = False
            self._activity("ptt", False)
            self._session.clear_user_turn()


class StopwatchRelay:
    """Sends the avatar's video to watches, and handles their `stopwatch.control` packets."""

    def __init__(self, room: rtc.Room, *, default_size: int = 155, default_fps: float = 15.0,
                 default_quality: int = 60, avatar_identity: str | None = None,
                 watch_prefix: str = WATCH_IDENTITY_PREFIX, ptt: PushToTalk | None = None) -> None:
        self._room = room
        self._defaults = (default_size, default_fps, default_quality)
        self._avatar_identity = avatar_identity  # None = find it via lk.publish_on_behalf
        self._prefix = watch_prefix
        self._ptt = ptt
        self._viewers: dict[str, Viewer] = {}
        self._latest: rtc.VideoFrame | None = None
        self._frame_event = asyncio.Event()
        self._video_task: asyncio.Task[None] | None = None
        self._send_task: asyncio.Task[None] | None = None
        self._tasks: set[asyncio.Task] = set()
        self._track_sid: str | None = None
        self._last_state: str | None = None
        self._closed = False

    # ---- lifecycle -------------------------------------------------------------------------------
    def start(self) -> None:
        lp = self._room.local_participant
        lp.register_rpc_method(RPC_HELLO, self._on_hello_rpc)
        lp.register_rpc_method(RPC_BYE, self._on_bye_rpc)
        self._room.on("track_published", self._on_track_published)
        self._room.on("track_subscribed", self._on_track_subscribed)
        self._room.on("participant_connected", self._on_participant_connected)
        self._room.on("participant_disconnected", self._on_participant_disconnected)
        self._room.on("participant_attributes_changed", self._on_attributes_changed)
        self._room.on("data_received", self._on_data)
        for p in self._room.remote_participants.values():
            self._on_participant_connected(p)
            for pub in p.track_publications.values():
                self._on_track_published(pub, p)
        self._send_task = asyncio.create_task(self._send_loop(), name="stopwatch_send")

    async def aclose(self) -> None:
        self._closed = True
        tasks = [t for t in (self._video_task, self._send_task, *self._tasks) if t is not None]
        for t in tasks:
            if not t.done():
                t.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)

    @property
    def viewers(self) -> dict[str, Viewer]:
        return self._viewers

    def _spawn(self, coro) -> None:
        t = asyncio.create_task(coro)
        self._tasks.add(t)
        t.add_done_callback(self._tasks.discard)

    # ---- finding the avatar ----------------------------------------------------------------------
    def _is_avatar(self, p: rtc.RemoteParticipant) -> bool:
        if self._avatar_identity:
            return p.identity == self._avatar_identity
        return p.attributes.get(ATTR_PUBLISH_ON_BEHALF) == self._room.local_participant.identity

    def _avatar_video_pubs(self) -> list[rtc.RemoteTrackPublication]:
        return [pub for p in self._room.remote_participants.values() if self._is_avatar(p)
                for pub in p.track_publications.values() if pub.kind == rtc.TrackKind.KIND_VIDEO]

    def _set_video_subscribed(self, on: bool) -> None:
        for pub in self._avatar_video_pubs():
            if pub.subscribed != on:
                pub.set_subscribed(on)  # agents usually connect audio-only; only decode while a watch looks

    def _on_track_published(self, pub: rtc.RemoteTrackPublication, p: rtc.RemoteParticipant) -> None:
        if pub.kind == rtc.TrackKind.KIND_VIDEO and self._is_avatar(p) and self._viewers and not pub.subscribed:
            pub.set_subscribed(True)

    def _on_attributes_changed(self, changed: dict, p: rtc.Participant) -> None:
        if isinstance(p, rtc.RemoteParticipant):
            for pub in p.track_publications.values():
                self._on_track_published(pub, p)

    def _on_track_subscribed(self, track: rtc.Track, pub: rtc.RemoteTrackPublication,
                             p: rtc.RemoteParticipant) -> None:
        if track.kind != rtc.TrackKind.KIND_VIDEO or not self._is_avatar(p):
            return
        if self._video_task is not None and not self._video_task.done():
            self._video_task.cancel()
        self._track_sid = pub.sid
        logger.info("stopwatch relay: avatar video found", extra={"avatar": p.identity, "track": pub.name})
        self._video_task = asyncio.create_task(self._read_video(track), name="stopwatch_video")

    async def _read_video(self, track: rtc.Track) -> None:
        stream = rtc.VideoStream(track, capacity=1)  # keep only the newest frame
        try:
            async for ev in stream:
                self._latest = ev.frame
                self._frame_event.set()
        finally:
            await stream.aclose()

    # ---- viewers ---------------------------------------------------------------------------------
    def add_viewer(self, identity: str, opts: dict | None = None) -> Viewer:
        opts = opts or {}
        size, fps, quality = self._defaults
        old = self._viewers.get(identity)
        v = Viewer(
            identity=identity,
            size=int(_clamp(opts.get("size"), 64, MAX_SIZE, old.size if old else size)),
            fps=_clamp(opts.get("fps"), 1, 30, old.fps if old else fps),
            quality=int(_clamp(opts.get("quality"), 20, 95, old.quality if old else quality)),
            # Sharpening is on by default for StopWatches (155 px shown 3× on a 466 px screen), off for others.
            sharpen=_flag(opts.get("sharpen"), old.sharpen if old else is_watch(identity, self._prefix)),
            pop=_flag(opts.get("pop"), old.pop if old else False),
            reliable=_flag(opts.get("reliable"), old.reliable if old else False),
        )
        if old:  # a repeated hello retunes the stream; keep counters and sequence going
            v.seq, v.sent, v.dropped, v.bytes, v.started = old.seq, old.sent, old.dropped, old.bytes, old.started
            v.skipped, v.in_flight, v.next_t = old.skipped, old.in_flight, old.next_t
        self._viewers[identity] = v
        self._set_video_subscribed(True)
        logger.info("stopwatch relay: viewer added",
                    extra={"viewer": identity, "size": v.size, "fps": v.fps, "quality": v.quality,
                           "sharpen": v.sharpen, "pop": v.pop, "reliable": v.reliable})
        return v

    def remove_viewer(self, identity: str) -> None:
        v = self._viewers.pop(identity, None)
        if not self._viewers:
            self._set_video_subscribed(False)
            self._latest = None
        if v:
            secs = max(time.monotonic() - v.started, 1e-6)
            logger.info("stopwatch relay: viewer removed", extra={
                "viewer": identity, "sent": v.sent, "dropped": v.dropped,
                "skipped": v.skipped, "kbps": round(v.bytes * 8 / secs / 1000, 1)})

    def _hello_reply(self, v: Viewer) -> dict:
        return {"t": "hello", "ok": True, "topic": TOPIC_FRAME, "size": v.size, "fps": v.fps,
                "quality": v.quality, "sharpen": v.sharpen, "pop": v.pop, "reliable": v.reliable,
                "avatar_video": self._track_sid is not None}

    async def _on_hello_rpc(self, data: rtc.RpcInvocationData) -> str:
        try:
            opts = json.loads(data.payload) if data.payload else {}
        except json.JSONDecodeError:
            opts = {}
        v = self.add_viewer(data.caller_identity, opts if isinstance(opts, dict) else {})
        reply = self._hello_reply(v)
        reply.pop("t")
        return json.dumps(reply)

    async def _on_bye_rpc(self, data: rtc.RpcInvocationData) -> str:
        self.remove_viewer(data.caller_identity)
        return json.dumps({"ok": True})

    def _on_participant_connected(self, p: rtc.RemoteParticipant) -> None:
        # Watches can't reliably say hello first, so a `watch-*` participant gets frames on arrival.
        if is_watch(p.identity, self._prefix) and p.identity not in self._viewers:
            v = self.add_viewer(p.identity)
            self._spawn(self.send_state(p.identity, self._hello_reply(v)))
            if self._last_state:
                self._spawn(self.send_state(p.identity, {"t": "state", "s": self._last_state}))

    def _on_participant_disconnected(self, p: rtc.RemoteParticipant) -> None:
        self.remove_viewer(p.identity)

    # ---- control channel (watch → agent) and state channel (agent → watch) --------------------------
    def _on_data(self, pkt: rtc.DataPacket) -> None:
        if pkt.topic != TOPIC_CONTROL or pkt.participant is None:
            return
        msg = parse_control(pkt.data)
        if msg is None:
            logger.debug("stopwatch relay: ignoring malformed control packet")
            return
        self._spawn(self.handle_control(pkt.participant.identity, msg))

    async def handle_control(self, sender: str, msg: dict) -> None:
        t = msg.get("t")
        if t == "hello":
            v = self.add_viewer(sender, msg)
            await self.send_state(sender, self._hello_reply(v))
        elif t == "bye":
            self.remove_viewer(sender)
        elif t == "ptt" and self._ptt is not None:
            state = msg.get("state")
            if state == "down":
                await self._ptt.start()
            elif state == "up":
                transcript = await self._ptt.end()
                await self.send_state(sender, {"t": "ptt", "state": "up", "transcript": transcript})
            elif state == "cancel":
                await self._ptt.cancel()
        else:
            logger.debug("stopwatch relay: unknown control message", extra={"t": t})

    async def send_state(self, identity: str, msg: dict) -> None:
        try:
            await self._room.local_participant.publish_data(
                json.dumps(msg, separators=(",", ":")).encode(), reliable=True, topic=TOPIC_STATE,
                destination_identities=[identity])
        except Exception:
            logger.debug("stopwatch relay: state send failed", exc_info=True)

    def broadcast_state(self, s: str) -> None:
        """Tell every watch the agent's state (listening / thinking / speaking …)."""
        self._last_state = s
        for identity in list(self._viewers):
            self._spawn(self.send_state(identity, {"t": "state", "s": s}))

    # ---- sending frames --------------------------------------------------------------------------
    async def _send_loop(self) -> None:
        while not self._closed:
            if not self._viewers or self._latest is None:
                self._frame_event.clear()
                try:
                    await asyncio.wait_for(self._frame_event.wait(), timeout=0.5)
                except asyncio.TimeoutError:
                    pass
                continue
            now = time.monotonic()
            due = [v for v in self._viewers.values() if now >= v.next_t]
            if not due:
                await asyncio.sleep(max(0.002, min(v.next_t for v in self._viewers.values()) - now))
                continue
            self._maybe_log_stats(now)
            # A viewer whose previous frame is still sending skips this tick: only ever the newest frame,
            # never a queue of old ones (matters on the reliable channel, where sends can stall).
            for v in [v for v in due if v.in_flight]:
                v.skipped += 1
                v.next_t = max(v.next_t + 1.0 / v.fps, now)
            due = [v for v in due if not v.in_flight]
            if not due:
                await asyncio.sleep(0.002)
                continue
            frame = self._latest
            rgb = frame.convert(rtc.VideoBufferType.RGB24)
            # Encode once per (size, quality, sharpen, pop), shared between watches asking for the same thing.
            cache: dict[tuple[int, int, bool, bool], bytes] = {}
            for v in due:
                key = (v.size, v.quality, v.sharpen, v.pop)
                if key not in cache:
                    cache[key] = await asyncio.to_thread(
                        encode_jpeg, bytes(rgb.data), rgb.width, rgb.height, v.size, v.quality,
                        sharpen=v.sharpen, pop=v.pop)
                jpg = cache[key]
                v.next_t = max(v.next_t + 1.0 / v.fps, now)  # even pacing, no burst catch-up
                if HEADER.size + len(jpg) > MAX_PACKET_BYTES:
                    v.dropped += 1
                    continue
                v.seq = (v.seq + 1) & 0xFFFFFFFF
                payload = HEADER.pack(v.seq, int(time.time() * 1000) & 0xFFFFFFFF, v.size, v.size) + jpg
                v.in_flight = True
                self._spawn(self._publish_frame(v, payload))  # don't let one slow viewer hold up the others

    async def _publish_frame(self, v: Viewer, payload: bytes) -> None:
        try:
            await self._room.local_participant.publish_data(
                payload, reliable=v.reliable, topic=TOPIC_FRAME, destination_identities=[v.identity])
            v.sent += 1
            v.bytes += len(payload)
        except Exception:
            v.dropped += 1
            logger.debug("stopwatch relay: publish failed", exc_info=True)
        finally:
            v.in_flight = False

    def _maybe_log_stats(self, now: float, every_s: float = 10.0) -> None:
        if now - getattr(self, "_stats_t", 0.0) < every_s:
            return
        self._stats_t = now
        for v in self._viewers.values():
            secs = max(now - v.started, 1e-6)
            logger.info("stopwatch relay: stats", extra={
                "viewer": v.identity, "reliable": v.reliable, "fps_target": v.fps, "sent": v.sent,
                "skipped": v.skipped, "dropped": v.dropped, "kbps": round(v.bytes * 8 / secs / 1000, 1)})


def enable_push_to_talk(session: AgentSession, room: rtc.Room, *, tail_s: float = 0.5,
                        on_activity: Callable[[str, bool], None] | None = None) -> PushToTalk:
    """Register `ptt.start` / `ptt.end` / `ptt.cancel` RPCs. Needs `turn_detection="manual"` on the session."""
    ptt = PushToTalk(session, tail_s=tail_s, on_activity=on_activity)
    ptt.install(room)
    return ptt


def attach(session: AgentSession, room: rtc.Room, *, push_to_talk: bool = True, size: int = 155,
           fps: float = 15.0, quality: int = 60, tail_s: float = 0.5, watch_prefix: str = WATCH_IDENTITY_PREFIX,
           on_activity: Callable[[str, bool], None] | None = None) -> StopwatchRelay:
    """One call for builders: video relay, watch control channel, state updates and (optionally) push-to-talk."""
    ptt = enable_push_to_talk(session, room, tail_s=tail_s, on_activity=on_activity) if push_to_talk else None
    relay = StopwatchRelay(room, default_size=size, default_fps=fps, default_quality=quality,
                           watch_prefix=watch_prefix, ptt=ptt)
    relay.start()

    @session.on("agent_state_changed")
    def _on_state(ev) -> None:
        relay.broadcast_state(ev.new_state)

    relay.broadcast_state(session.agent_state)
    return relay

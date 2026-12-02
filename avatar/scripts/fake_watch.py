"""Fake StopWatch: joins the room the way the ESP32 firmware will (LiveKit ESP32 SDK) and measures the relay.

Like the real watch it never subscribes to video. It plays (here: records) the avatar's audio, calls
`stopwatch.hello`, receives JPEG frames as lossy data packets on `stopwatch.frame`, and drives one
push-to-talk turn. Needs the agent worker and web/server.py running.

Run: uv run scripts/fake_watch.py [--size 155 --fps 15 --quality 60 --seconds 20]
Saves scripts/out/watch_frame_*.jpg. Uses about 1 avatar minute.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import statistics
import struct
import subprocess
import tempfile
import time
import urllib.parse
import urllib.request
import wave
from pathlib import Path

from livekit import rtc

HEADER = struct.Struct("<IIHH")
TOPIC = "stopwatch.frame"
SR, SAMPLES = 16000, 160


def say_pcm(text: str) -> bytes:
    with tempfile.TemporaryDirectory() as d:
        p = Path(d) / "q.wav"
        subprocess.run(["say", "-o", str(p), "--file-format=WAVE", f"--data-format=LEI16@{SR}", text], check=True)
        with wave.open(str(p)) as w:
            return w.readframes(w.getnframes())


def pct(xs: list[float], q: float) -> float:
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(q * len(xs)))] if xs else float("nan")


async def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", default="http://127.0.0.1:8080")
    ap.add_argument("--size", type=int, default=155)
    ap.add_argument("--fps", type=float, default=15)
    ap.add_argument("--quality", type=int, default=60)
    ap.add_argument("--reliable", action="store_true", help="ask for frames on the reliable channel")
    ap.add_argument("--seconds", type=float, default=20, help="how long to measure frames")
    ap.add_argument("--question", default="What can I build with this watch?")
    ap.add_argument("--control", choices=("rpc", "data", "auto"), default="data",
                    help="rpc: RPC calls (bridge/browser). data: stopwatch.control packets, like the ESP32 SDK. "
                         "auto: no hello at all, relies on the watch- identity")
    ap.add_argument("--out", default=str(Path(__file__).resolve().parent / "out"))
    args = ap.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    q = say_pcm(args.question)  # before connecting: `say` blocks, and would stall frame receipt (seen in testing)
    # Mint the pass here from avatar/.env, the way tools/yap_provision.py does
    # for the real watch, instead of asking a web server for one: the booth
    # page only hands out browser passes, and it should stay that way.
    from datetime import timedelta
    from dotenv import load_dotenv
    from livekit import api
    load_dotenv(Path(__file__).resolve().parents[1] / ".env")
    room_name = f"fake-watch-{os.getpid()}"
    jwt = (api.AccessToken()
           .with_identity(f"watch-fake{os.getpid() % 10000}")
           .with_ttl(timedelta(minutes=10))
           .with_grants(api.VideoGrants(room_join=True, room=room_name))
           .with_room_config(api.RoomConfiguration(agents=[api.RoomAgentDispatch(agent_name="yap")]))
           .to_jwt())
    tok = {"url": os.environ["LIVEKIT_URL"], "token": jwt, "room": room_name}
    room = rtc.Room()
    t0 = time.monotonic()
    st = {"agent": None, "frames": [], "audio_loud": [], "saved": 0, "states": []}
    ready = asyncio.Event()

    def check(p: rtc.RemoteParticipant) -> None:
        if p.attributes.get("stopwatch.mode") in ("avatar", "audio_only"):
            st["agent"] = p.identity
            ready.set()

    @room.on("participant_attributes_changed")
    def _a(changed, p):
        check(p)

    @room.on("participant_connected")
    def _c(p):
        check(p)

    @room.on("track_published")
    def _pub(pub, p):
        if pub.kind == rtc.TrackKind.KIND_AUDIO:  # the watch takes audio only
            pub.set_subscribed(True)

    async def read_audio(track):
        async for e in rtc.AudioStream.from_track(track=track, sample_rate=SR, num_channels=1):
            d = bytes(e.frame.data)
            n = len(d) // 2
            if n and (sum(v * v for v in struct.unpack(f"<{n}h", d)) / n) ** 0.5 > 500:
                st["audio_loud"].append(time.monotonic())

    tasks = []

    @room.on("track_subscribed")
    def _sub(track, pub, p):
        if track.kind == rtc.TrackKind.KIND_AUDIO:
            print(f"[{time.monotonic() - t0:5.1f}s] audio from {p.identity} ({pub.name})")
            tasks.append(asyncio.create_task(read_audio(track)))

    @room.on("data_received")
    def _data(pkt: rtc.DataPacket):
        if pkt.topic == "stopwatch.state":
            msg = json.loads(pkt.data)
            st["states"].append((time.monotonic(), msg))
            if msg.get("t") != "state" or not st["states"][:-1] or st["states"][-2][1] != msg:
                print(f"[{time.monotonic() - t0:5.1f}s] state ← {msg}")
            return
        if pkt.topic != TOPIC or len(pkt.data) < HEADER.size:
            return
        seq, t_ms, w, h = HEADER.unpack_from(pkt.data)
        now = time.monotonic()
        lat = (int(time.time() * 1000) & 0xFFFFFFFF) - t_ms
        st["frames"].append((now, seq, len(pkt.data) - HEADER.size, lat))
        if st["saved"] < 3 and len(st["frames"]) in (1, 40, 200):
            (out / f"watch_frame_{st['saved']}.jpg").write_bytes(pkt.data[HEADER.size:])
            st["saved"] += 1

    await room.connect(tok["url"], tok["token"], options=rtc.RoomOptions(auto_subscribe=False))
    src = rtc.AudioSource(SR, 1)
    await room.local_participant.publish_track(
        rtc.LocalAudioTrack.create_audio_track("watch-mic", src),
        rtc.TrackPublishOptions(source=rtc.TrackSource.SOURCE_MICROPHONE))
    for p in room.remote_participants.values():
        check(p)
        for pub in p.track_publications.values():
            _pub(pub, p)
    result: dict = {"room": tok["room"], "requested": {"size": args.size, "fps": args.fps, "quality": args.quality}}
    try:
        await asyncio.wait_for(ready.wait(), timeout=150)
        result["ready_s"] = round(time.monotonic() - t0, 1)

        async def rpc(method, payload=None, timeout=20):
            return json.loads(await room.local_participant.perform_rpc(
                destination_identity=st["agent"], method=method, payload=json.dumps(payload or {}),
                response_timeout=timeout))

        async def control(msg):  # what the ESP32 SDK can do: a reliable data packet to the agent
            await room.local_participant.publish_data(json.dumps(msg).encode(), reliable=True,
                                                      topic="stopwatch.control", destination_identities=[st["agent"]])

        opts = {"size": args.size, "fps": args.fps, "quality": args.quality}
        if args.reliable:
            opts["reliable"] = True
        if args.control == "rpc":
            print("hello:", await rpc("stopwatch.hello", opts))
        elif args.control == "data":
            await control({"t": "hello", **opts})
        t_hello = time.monotonic()
        await asyncio.sleep(args.seconds / 2)

        # One push-to-talk turn in the middle of the measurement (frames keep flowing).
        if args.control == "rpc":
            await rpc("ptt.start")
        else:
            await control({"t": "ptt", "state": "down"})
        for i in range(0, len(q), SAMPLES * 2):
            await src.capture_frame(rtc.AudioFrame(q[i:i + SAMPLES * 2].ljust(SAMPLES * 2, b"\0"), SR, 1, SAMPLES))
        await src.wait_for_playout()
        t_rel = time.monotonic()
        n_loud = len(st["audio_loud"])
        if args.control == "rpc":
            result["transcript"] = (await rpc("ptt.end")).get("transcript")
        else:
            n_states = len(st["states"])
            await control({"t": "ptt", "state": "up"})
            while time.monotonic() - t_rel < 10 and not any(m.get("t") == "ptt" for _, m in st["states"][n_states:]):
                await asyncio.sleep(0.05)
            ups = [m for _, m in st["states"][n_states:] if m.get("t") == "ptt"]
            result["transcript"] = ups[0].get("transcript") if ups else None
        while time.monotonic() - t_rel < 15 and len(st["audio_loud"]) <= n_loud:
            await asyncio.sleep(0.05)
        new = st["audio_loud"][n_loud:]
        result["release_to_first_audio_s"] = round(new[0] - t_rel, 2) if new else None
        await asyncio.sleep(max(0.0, args.seconds - (time.monotonic() - t_hello)))
        try:  # agent.status is Merveen's agent.py; ours (avatar/agent.py) doesn't have it
            status = await rpc("agent.status")
            result["agent_side"] = status.get("watch_viewers")
        except rtc.RpcError:
            result["agent_side"] = "n/a (no agent.status RPC)"
        if args.control == "rpc":
            await rpc("stopwatch.bye")
        else:
            await control({"t": "bye"})
        result["control"] = args.control
        result["identity"] = room.local_participant.identity
        result["turn_mode_attr"] = room.remote_participants[st["agent"]].attributes.get("stopwatch.turn_mode")
        result["states_seen"] = sorted({m.get("s") for _, m in st["states"] if m.get("t") == "state"})
        result["hello_ack"] = next((m for _, m in st["states"] if m.get("t") == "hello"), None)

        with open(out / "watch_frames.csv", "w") as f:
            f.write("t_since_hello_s,seq,jpeg_bytes,latency_ms\n")
            for t, seq, n, lat in st["frames"]:
                f.write(f"{t - t_hello:.3f},{seq},{n},{lat}\n")
        result["ptt_s_since_hello"] = round(t_rel - t_hello, 2)
        slow = [(round(b[0] - t_hello, 2), round((b[0] - a[0]) * 1000)) for a, b in zip(st["frames"], st["frames"][1:])
                if b[0] - a[0] > 0.25]
        result["gaps_over_250ms"] = slow[:10]
        fr = [f for f in st["frames"] if f[0] >= t_hello + 1.0]  # skip warm-up
        if len(fr) > 2:
            span = fr[-1][0] - fr[0][0]
            gaps = [(b[0] - a[0]) * 1000 for a, b in zip(fr, fr[1:])]
            seqs = [f[1] for f in fr]
            expected = seqs[-1] - seqs[0] + 1
            result["frames"] = {
                "received": len(fr), "fps": round((len(fr) - 1) / span, 1),
                "lost_pct": round(100 * (1 - len(fr) / expected), 1),
                "gap_ms_p50": round(pct(gaps, 0.5)), "gap_ms_p95": round(pct(gaps, 0.95)),
                "gap_ms_max": round(max(gaps)),
                "latency_ms_p50": round(statistics.median(f[3] for f in fr)),
                "latency_ms_p95": round(pct([f[3] for f in fr], 0.95)),
                "jpeg_bytes_avg": round(statistics.mean(f[2] for f in fr)),
                "jpeg_bytes_max": max(f[2] for f in fr),
                "kbit_s": round(sum(f[2] + HEADER.size for f in fr) * 8 / span / 1000),
            }
        try:  # session.end is Merveen's agent; ours ends on the watch leaving, or after 60 s idle
            await rpc("session.end", timeout=5)
        except rtc.RpcError:
            pass
    finally:
        print("RESULT", json.dumps(result), flush=True)
        for t in tasks:
            t.cancel()
        try:
            await asyncio.wait_for(room.disconnect(), timeout=5)
        except asyncio.TimeoutError:
            pass
    return 0


if __name__ == "__main__":
    code = asyncio.run(main())
    os._exit(code)

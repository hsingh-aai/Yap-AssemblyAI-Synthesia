# /// script
# requires-python = ">=3.10"
# dependencies = ["livekit-api==1.2.2"]
# ///
"""Write Wi-Fi + LiveKit room settings to the StopWatch's NVS for firmware/yap (ESP-IDF build).

Reads WIFI_SSID, WIFI_PASSWORD (and up to four more saved networks, WIFI_SSID_2/WIFI_PASSWORD_2 ...), LIVEKIT_URL, LIVEKIT_API_KEY and LIVEKIT_API_SECRET from avatar/.env. It mints a room
token on this Mac (the API secret never leaves it), with the agent dispatched into the room, builds an NVS image
(namespace "watch": ssid, pass, url, room passes tok0..tokN-1; with --aai also namespace "aai": the AssemblyAI key; with NOTES_URL and NOTES_TOKEN in .env, namespace "notes": the dashboard) and
flashes ONLY the NVS partition (0x9000, 24 KB). It replaces everything there, including a network picked on the watch. Nothing is printed;
the temporary CSV/BIN live in a private temp dir and are deleted straight away.

Run:  uv run tools/yap_provision.py [--port /dev/cu.usbmodem1101] [--turn-mode auto|ptt] [--hours 6]
"""
from __future__ import annotations

import argparse
import glob
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from datetime import timedelta
from pathlib import Path

from livekit import api

ROOT = Path(__file__).resolve().parents[1]
IDF = Path.home() / "esp" / "esp-idf-v5.5"
IDF_PY = next(iter(sorted((Path.home() / ".espressif" / "python_env").glob("idf5.5_py3.*_env/bin/python"))), None)
NVS_GEN = IDF / "components" / "nvs_flash" / "nvs_partition_generator" / "nvs_partition_gen.py"
NVS_OFFSET, NVS_SIZE = "0x9000", "0x6000"  # firmware/yap/partitions.csv


def read_env(path: Path) -> dict[str, str]:
    env = {}
    for line in path.read_text().splitlines() if path.exists() else []:
        line = line.strip()
        if line and not line.startswith("#") and "=" in line:
            k, v = line.split("=", 1)
            v = v.strip()
            if len(v) >= 2 and v[0] == v[-1] and v[0] in "'\"":
                v = v[1:-1]
            env[k.strip()] = v
    return env


def csv_value(v: str) -> str:
    if any(c in v for c in ',"\n\r'):
        return '"' + v.replace('"', '""') + '"'
    return v


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default=None)
    # Default: no dispatch metadata. The agent treats a "watch-*" identity as push-to-talk by itself (agent/STOPWATCH.md).
    ap.add_argument("--turn-mode", default="none", choices=["none", "auto", "ptt"])
    ap.add_argument("--hours", type=float, default=48, help="how long the room passes stay valid for joining (12 h ran out overnight)")
    ap.add_argument("--passes", type=int, default=16,
                    help="single-use room passes: each wake (yellow press after the room closes) uses one")
    ap.add_argument("--av-ms", type=int, default=170, help="lip sync: hold each frame this long behind its timestamp (170 matched by eye, 10 Nov 2026)")
    ap.add_argument("--frame-px", type=int, default=155, help="frame size asked from the agent (155 survives the lossy channel best)")
    ap.add_argument("--fps", type=int, default=20, help="frame rate asked from the agent (20 chosen by Merv on the hotspot, 10 Nov 2026)")
    ap.add_argument("--quality", type=int, default=60, help="JPEG quality asked from the agent")
    ap.add_argument("--reliable", action="store_true", help="ask for frames on the reliable (retransmitted) data channel")
    ap.add_argument("--view-px", type=int, default=466, help="circle diameter on screen (466 = full screen)")
    ap.add_argument("--agent-name", default="yap")
    ap.add_argument("--aai", action="store_true",
                    help="also store ASSEMBLYAI_API_KEY from .env (NVS namespace \"aai\", key \"key\") for Blurt and Scrib, "
                         "and AAI_LLM_MODEL if set (Notetaker's model; default gemma-4-31b)")
    args = ap.parse_args()

    env = read_env(ROOT / "avatar" / ".env")
    need = ["WIFI_SSID", "WIFI_PASSWORD", "LIVEKIT_URL", "LIVEKIT_API_KEY", "LIVEKIT_API_SECRET"]
    # The image replaces the whole settings area, so leaving the key out would wipe the one Blurt and Notetaker
    # read. Include it whenever .env has one, not only with --aai.
    args.aai = args.aai or bool((env.get("ASSEMBLYAI_API_KEY") or "").strip())
    if args.aai:
        need.append("ASSEMBLYAI_API_KEY")
    missing = [k for k in need if not env.get(k)]
    if missing:
        print(f"Missing in .env: {', '.join(missing)}")
        return 1
    if not IDF_PY or not NVS_GEN.exists():
        print("ESP-IDF v5.5 (with its Python env) not found in ~/esp and ~/.espressif")
        return 1
    port = args.port or next(iter(sorted(glob.glob("/dev/cu.usbmodem*"))), None)
    if not port:
        print("No StopWatch found on USB.")
        return 1
    # ESP-IDF's own esptool, run with its own Python. 5.5 ships esptool 4.x, which spells its commands and
    # reset modes with underscores (write_flash, watchdog_reset); the 5.x spelling is rejected.
    esptool = [str(IDF_PY), "-m", "esptool"]

    # The watch's identity is the last three bytes of its MAC, read off the board so each unit is distinct.
    # no_reset: a hard reset would leave this board in download mode (see the write below).
    r = subprocess.run(esptool + ["--port", port, "--after", "no_reset", "read_mac"], capture_output=True, text=True)
    mac = next((l.split("MAC:")[1].strip() for l in r.stdout.splitlines() if "MAC:" in l), "")
    if r.returncode != 0 or len(mac.split(":")) != 6:
        print("Could not read the watch's MAC:\n" + r.stdout[-400:] + r.stderr[-400:])
        return 1
    device = "".join(mac.split(":")[3:]).lower()
    stamp = int(time.time())
    rooms = [f"watch-{device}-{stamp}-{i}" for i in range(args.passes)]
    metadata = "" if args.turn_mode == "none" else json.dumps({"turn_mode": args.turn_mode, "greet": True})
    tokens = [
        api.AccessToken(env["LIVEKIT_API_KEY"], env["LIVEKIT_API_SECRET"])
        .with_identity(f"watch-{device}")
        .with_name("StopWatch")
        .with_ttl(timedelta(hours=args.hours))
        .with_grants(api.VideoGrants(room_join=True, room=room))
        .with_room_config(api.RoomConfiguration(agents=[api.RoomAgentDispatch(agent_name=args.agent_name,
                                                                             metadata=metadata)]))
        .to_jwt()
        for room in rooms
    ]

    tmp = tempfile.mkdtemp(prefix="lkwatch-")
    os.chmod(tmp, 0o700)
    try:
        csv_path, bin_path = Path(tmp) / "nvs.csv", Path(tmp) / "nvs.bin"
        rows = ["key,type,encoding,value", "watch,namespace,,",
                f"ssid,data,string,{csv_value(env['WIFI_SSID'])}",
                f"pass,data,string,{csv_value(env['WIFI_PASSWORD'])}",
                # More saved networks, tried in order when the first isn't in range: WIFI_SSID_2/WIFI_PASSWORD_2 ...
                *[row for i in range(2, 6) if env.get(f"WIFI_SSID_{i}")
                  for row in (f"ssid{i - 1},data,string,{csv_value(env[f'WIFI_SSID_{i}'])}",
                              f"pass{i - 1},data,string,{csv_value(env.get(f'WIFI_PASSWORD_{i}', ''))}")],
                f"url,data,string,{csv_value(env['LIVEKIT_URL'])}",
                *[f"tok{i},data,string,{csv_value(t)}" for i, t in enumerate(tokens)],
                f"tok_n,data,u32,{len(tokens)}",
                "tok_next,data,u32,0",
                f"av_ms,data,u32,{args.av_ms}",
                f"frame_px,data,u32,{args.frame_px}",
                f"view_px,data,u32,{args.view_px}",
                f"fps,data,u32,{args.fps}",
                f"quality,data,u32,{args.quality}",
                f"reliable,data,u32,{1 if args.reliable else 0}"]
        if args.aai:
            rows += ["aai,namespace,,", f"key,data,string,{csv_value(env['ASSEMBLYAI_API_KEY'])}"]
            if env.get("AAI_LLM_MODEL"):  # Notetaker's LLM Gateway model, if the key can use one other than the default
                rows.append(f"llm,data,string,{csv_value(env['AAI_LLM_MODEL'])}")
        notes_dash = bool((env.get("NOTES_URL") or "").strip() and (env.get("NOTES_TOKEN") or "").strip())
        if notes_dash:  # Notetaker saves each note to the dashboard (notes-web on Vercel)
            rows += ["notes,namespace,,", f"url,data,string,{csv_value(env['NOTES_URL'].strip())}",
                     f"tok,data,string,{csv_value(env['NOTES_TOKEN'].strip())}"]
        fd = os.open(csv_path, os.O_WRONLY | os.O_CREAT, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write("\n".join(rows) + "\n")
        r = subprocess.run([str(IDF_PY), str(NVS_GEN), "generate", str(csv_path), str(bin_path), NVS_SIZE],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print("NVS image generation failed (details hidden: the input holds secrets).")
            return 1
        # --after watchdog-reset: a normal hard reset leaves this board in download mode (BOOT/GPIO0 is held low
        # by the power chip), so the firmware wouldn't start. A watchdog reset doesn't re-read the boot pins.
        r = subprocess.run(esptool + ["--port", port, "--after", "watchdog_reset", "write_flash", NVS_OFFSET, str(bin_path)],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print("Flashing NVS failed:\n" + r.stdout[-600:] + r.stderr[-600:])
            return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    extra = [env[f"WIFI_SSID_{i}"] for i in range(2, 6) if env.get(f"WIFI_SSID_{i}")]
    print(f"Saved networks: {', '.join([env['WIFI_SSID'], *extra])} (passwords not shown)")
    print(f"Wrote Wi-Fi + room settings (not shown) to {port}: {len(tokens)} room passes ({rooms[0]} ... -{len(tokens) - 1}), identity watch-{device}, "
          f"agent '{args.agent_name}' ({args.turn_mode}), passes valid {args.hours:g} h, lip-sync delay {args.av_ms} ms, frames {args.frame_px} px at {args.fps} fps, quality {args.quality}{', reliable channel' if args.reliable else ''}, shown at {args.view_px} px{', AssemblyAI key' if args.aai else ''}{', notes dashboard' if notes_dash else ''}.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

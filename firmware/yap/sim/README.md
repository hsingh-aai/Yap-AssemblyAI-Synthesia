# Yap watch simulator

Runs the StopWatch firmware's screens and mode flows on a Mac, without the watch. It compiles the **real firmware
code** from `firmware/yap/main` (`main.c`, `app.c`, `ui.cpp`, `video.cpp`, `example.c`, every `mode_*` file and
`keyboard.cpp`) against M5GFX's SDL panel. The parts that need hardware or the network are replaced by thin
stand-ins in `sim/`, which play a scripted backend. When the screens change in `main/`, rebuild and the simulator
shows the new screens. Nothing in `main/` is simulator-specific.

It has two front ends:

- a **window** with a round watch face, driven by the keyboard and mouse;
- a **headless** run that walks every mode and state in `sim/scenarios/`, writes a PNG of each screen to `sim/out/`
  and fails if something breaks.

## Build

```bash
firmware/yap/sim/build.sh
```

You need:

- Homebrew SDL2 (`brew install sdl2`, already on this Mac as `sdl2-compat`);
- CMake;
- the Xcode command line tools;
- M5GFX's source in `firmware/yap/managed_components`. Any ESP-IDF build or reconfigure downloads it. If it's
  missing, run `tools/idf.sh -C firmware/yap reconfigure` once.

No API keys or secrets are involved. The simulator never touches the network.

## Window

```bash
firmware/yap/sim/build.sh --window
```

| Key | Does |
| --- | --- |
| `A` or `space` | yellow button ("do it"). Hold it for push-to-talk in Avatar. |
| `B` or `tab` | blue button (next mode; pages or backs out where a mode takes blue) |
| `H` | yellow + blue together (home) |
| mouse click | tap the screen (under 600 ms and under 40 px of movement, as `input.c` decides) |
| `F` | make the next service started fail: STT, LLM, the avatar room or a Wi-Fi join |
| `S` | screenshot to `sim/out/shot_NN.png` |
| `P` | power button double-click |

M5GFX's SDL panel also has its own keys. `1`–`6` resize the window. `R` and `L` rotate the window, which you
probably don't want.

Options set how the watch was provisioned (the fake NVS that `tools/yap_provision.py` would have written):
`--no-wifi`, `--bad-wifi`, `--no-room`, `--no-passes` and `--no-key`. For example,
`build.sh --window --no-wifi` boots into the Wi-Fi mode.

`build/yap_sim --selftest` opens the window and sends key presses through SDL's own event queue (B, Tab, H,
Space: Notetaker, Avatar, home, start Blurt). It saves `sim/out/window_selftest.png` and quits. Use it to check the key map without macOS keyboard
permissions.

## Headless

```bash
firmware/yap/sim/build.sh --headless
```

This runs every `sim/scenarios/*.txt`, each in a fresh simulator process (like power-cycling the watch), six at
a time. A full run takes about 40 s. It writes `sim/out/<shot>.png` for every `shot` and `sim/out/<scenario>.log`
(the firmware's ESP_LOG lines and its `printf` output) for every scenario. It exits non-zero if any of these
happen:

- a scenario crashes or times out;
- a shot is blank;
- an `until` waits more than 15 s;
- an `expect-log` doesn't match.

To run one scenario: `build/yap_sim --headless --scenario sim/scenarios/02_blurt.txt`.

The 11 scenarios cover:

- boot;
- the carousel and home;
- Blurt: connecting, listening, partial and final words, finishing, the result, heard nothing, the connection
  dropping;
- Notetaker: listening, summarising, the summary, and the two-page fallback when the LLM fails;
- Avatar: waking, connected, avatar joining, live video, push-to-talk with the green ring, thinking with the amber
  ring, speaking, asleep, waking again, leaving, expired passes, no passes;
- Wi-Fi: status, scanning, two list pages, the keyboard (pre-filled, typed, symbols), joining, connected, wrong
  password, out of range;
- Status, Log and power;
- an unprovisioned watch;
- a wrong saved Wi-Fi password.

That's 62 PNGs in all. Each walk to a mode waits for the firmware's `enter <Mode>` log line, so a scenario fails if a blue press lands on the wrong mode.

## Scenarios

A scenario is a text file of commands, one per line; `#` starts a comment.

```text
# Blurt with the scripted "blurt" transcript
stt blurt
a
until STT partial turn 2
wait 900
shot blurt_final_and_partial
```

| Command | Does |
| --- | --- |
| `options no-wifi no-room ...` | how the watch was provisioned (the same names as the window options) |
| `ready` | wait for `app_main()` to finish booting. If it's missing, it's implied at the top. Lines before it run during boot (for splash shots). |
| `a`, `b`, `home` | click yellow, blue, or both together |
| `hold a` / `release a` (or `b`) | press and release separately (push-to-talk) |
| `tap X Y` | tap at screen pixels (0–467) |
| `power` | power button double-click |
| `wait MS` | sleep |
| `until TEXT` | wait (up to 15 s) for a log line containing TEXT, newer than the last input or `until` |
| `shot NAME` | write `out/NAME.png` (fails if the screen is blank) |
| `expect-log TEXT` | fail unless the log so far contains TEXT |
| `stt ok\|fail\|silent\|<transcript>` | the next STT sessions: normal, drop the connection, hear nothing, or use that transcript |
| `llm ok\|fail` | the Notetaker summary |
| `agent leave` | the avatar agent ends its session (the avatar stops, then the agent leaves the room) |
| `room ok\|fail` | the avatar room (`fail` means the server rejects the room pass, so it shows "room passes expired") |
| `wifi ok\|fail` | the next Wi-Fi join (`fail` means "out of range"; a wrong password fails by itself) |

Use `until` rather than long `wait`s, and wait on the log lines the fakes write:

- `STT ready`, `STT partial turn N`, `STT final N`, `STT done`, `STT failed`;
- `LLM answered`, `LLM failed`;
- `WIFI scan done`, `WIFI joining '<ssid>'`.

Lines the firmware itself logs work too, for example `enter Avatar` (logged when blue or home moves to a mode, but not
for the first mode at boot), `Room state: Connected`, `"s":"thinking"`, `WIFI join failed` and `ROOM close`.

The modes redraw at most every 200 ms, so after an `until`, wait 300–900 ms before a `shot`.

To add one, write `sim/scenarios/NN_name.txt` and run `build.sh --headless`. It's picked up automatically and
needs no rebuild. Taps use coordinates from the current layout: Wi-Fi list rows are at y = 122 + 38 × row, and
keyboard rows are at y = 156/196/236/276/316. When the redesign moves things, update those taps. Button-driven
steps keep working.

## Canned content

`sim/src/script.cpp` holds:

- the Blurt and Notetaker transcripts (`blurt`, `note`, `long`), each with the summary the "LLM" returns;
- the nine Wi-Fi networks and their passwords. The watch boots on "Yap Demo"; its password is `yapyapyap`.

To add a transcript, add an entry and pick it with `stt <name>`. The window takes turns through all of them. The
timings (words per second, think time, join time) are the `SIM_*_MS` values in `sim/src/script.h`.

The avatar frames are the real 155 px JPEGs the agent sends, copied from `avatar/scripts/out/` into `sim/assets/`.
Add `watch_frame_3.jpg` and onwards to have more mouths to cycle through.

## How it fits together

| Firmware piece | In the simulator |
| --- | --- |
| `main.c`, `app.c`, `ui.cpp`, `video.cpp`, `example.c`, `mode_*`, `keyboard.cpp` | compiled as they are: every `.c`/`.cpp` in `main/` except the list below. New screens are picked up by the glob in `CMakeLists.txt`. |
| CO5300 panel + QSPI bus (`video.cpp`'s `LGFX_StopWatch`) | `include/lgfx/v1/panel/Panel_CO5300.hpp` swaps in M5GFX's SDL panel under the same class names, so `video.cpp` compiles unchanged. JPEG decoding and the 3× scaling into the circle are the real code. |
| `input.c` (buttons, CST820/CST9217 touch) | `src/sim_input.cpp`: the same events from keys, the mouse or a scenario |
| `board.c`, `media.c`, `audio.c` (ES8311, IO expander, power chip) | `src/fake_board.cpp`: the mic gives silence at 16 kHz with a meter level; the speaker swallows samples |
| `stt.c`, `llm.c` | `src/fake_aai.cpp`: the same API, scripted from `script.cpp` |
| `wifi.c` (+ `esp_wifi`, `esp_netif`) | `src/fake_net.cpp` |
| LiveKit ESP32 SDK | `include/livekit.h` (the SDK's own types) + `src/fake_livekit.cpp`: a room with a fake agent that speaks `avatar/stopwatch.py`'s data protocol |
| FreeRTOS, NVS, esp_timer, esp_log, heap_caps | `src/freertos.cpp` (threads), `src/idf.cpp` (in-memory NVS) |

If the firmware gains a new file that talks to hardware or the network, add it to `FW_FAKED` in `CMakeLists.txt`
and give it a stand-in in `src/`.

## Found with the simulator

These are left for the firmware owners. Nothing in `main/` was changed.

1. **Blue on some Wi-Fi screens also changes mode.** This happens on the join result screen, and on the list
   when there's only one page ("blue: back"). `mode_wifi.cpp` handles the blue release (it goes back to its status
   face and calls `app_set_modal(false)`). Then `app.c` checks `modal` again after the mode's handler, so the same
   release also moves the carousel on, to Status. Fix in `app_task()`: take `bool was_modal = modal;` before
   calling `event()`, and use it in both checks. `05_wifi.txt` captures it as
   `wifi_blue_on_result_lands_on_status`.
2. **Buffered avatar frames can paint over "avatar asleep".** If the room closes while frames are still in the
   JPEG queue, `video_status(..., force=1)` draws the text, and the display task then draws the frames still queued
   (about 170 ms of playout) over it. The screen is left on a frozen face. The simulator's fake agent showed this
   when it left while still streaming; it now stops streaming 1 s before leaving, as a real session end probably
   does. Not checked on hardware. A fix: drop the queued JPEGs and frames in `video_status()` when `force` is set,
   or in `leave_room()` / `close_room()`.

## Limits

- No sound. The avatar is real video frames, but it is silent.
- The fakes run on the wall clock (as on the watch), so the screens are timed, not stepped. Scenarios sync on log
  lines, and the headless mic level is fixed, so the PNGs are stable from run to run.
- The status text `video.cpp` draws while the avatar connects uses M5GFX's built-in pixel font, exactly as the
  watch shows it.
- The simulator doesn't model panel timing (SPI/DMA speed), memory limits, or the CO5300's even-window rule.

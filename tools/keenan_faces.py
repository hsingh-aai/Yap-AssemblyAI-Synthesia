# /// script
# requires-python = ">=3.10"
# dependencies = ["pillow"]
# ///
"""Renders Keenan's character faces (Figma: Keenan's Workspace, page YAP, frame 1268:5595) into the watch's JPEGs.

Input is the frame's code from the Figma MCP's get_design_context (React + Tailwind, with every eye, mouth and the
curved rim text as an SVG asset URL; the URLs expire after 7 days). This script downloads the assets, rebuilds the
frame as a web page with a black background, screenshots it with headless Chrome at 466/122 (a 122 px face in Figma
is the 466 px glass) and crops the 20 faces: Blurt and Scrib, 5 states, 2 animation frames each. Text layers are
hidden: the watch draws Scrib's live transcript itself.

Run: uv run tools/keenan_faces.py design_context.txt [--out firmware/yap/main/faces]
Then rebuild the firmware (faces.cmake turns the JPEGs into C arrays).
"""

from __future__ import annotations

import argparse
import re
import subprocess
import tempfile
from pathlib import Path

from PIL import Image

CHROME = "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
FRAME_W, FRAME_H = 1285, 1412            # the YAP frame
SCALE = 466 / 122                        # Figma face -> watch glass
# Face positions in the frame (top-left, Figma px). Columns are the states, two rows are the two animation frames.
STATES = {"idle": 339, "listening": 497, "writing": 656, "ready": 812, "nothing": 971}
ROWS = {"blurt": (525, 683), "scrib": (967, 1110)}


def build_html(code: str) -> str:
    body = code[code.index('<div className="bg-white'):]
    body = body[:body.rindex("</div>") + 6].replace("bg-white", "bg-black")
    body = body.replace("className=", "class=")
    body = re.sub(r"src=\{(img\w+)\}", r'src="assets/\1.svg"', body)
    body = re.sub(r"\{`([^`]*)`\}", lambda m: m.group(1).replace("<", "&lt;"), body)
    body = re.sub(r"<(div|span|p)([^>]*)/>", r"<\1\2></\1>", body)
    assert "={" not in body, "unconverted JSX expression"
    return (f'<!doctype html><html><head><meta charset="utf-8">'
            f'<script src="https://cdn.tailwindcss.com/3.4.17"></script>'
            f'<style>html,body{{margin:0;background:#000}} #f{{width:{FRAME_W}px;height:{FRAME_H}px;position:relative}}'
            f' p,span{{visibility:hidden!important}}</style></head>'
            f'<body><div id="f">{body}</div></body></html>')


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("design_context", type=Path, help="get_design_context output for node 1268:5595")
    ap.add_argument("--out", type=Path, default=Path(__file__).resolve().parents[1] / "firmware/yap/main/faces")
    ap.add_argument("--quality", type=int, default=90)
    args = ap.parse_args()
    code = args.design_context.read_text()
    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        assets = tmp / "assets"
        assets.mkdir()
        for name, url in re.findall(r'const (img\w+) = "(https://[^"]+)"', code):
            # curl, not urllib: Figma answers Python's default client with an empty body.
            subprocess.run(["curl", "-fsSL", "-o", str(assets / f"{name}.svg"), url], check=True)
            assert (assets / f"{name}.svg").stat().st_size > 0, f"empty asset {name}"
        page = tmp / "frame.html"
        page.write_text(build_html(code))  # next to assets/: relative URLs
        shot = tmp / "frame.png"
        subprocess.run([CHROME, "--headless=new", "--disable-gpu", "--hide-scrollbars",
                        "--allow-file-access-from-files", f"--force-device-scale-factor={SCALE}",
                        f"--window-size={FRAME_W},{FRAME_H}", "--virtual-time-budget=8000",
                        f"--screenshot={shot}", page.as_uri()], check=True, capture_output=True)
        frame = Image.open(shot).convert("RGB")
        for who, rows in ROWS.items():
            for i, y in enumerate(rows):
                for state, x in STATES.items():
                    x0, y0 = round(x * SCALE), round(y * SCALE)
                    face = frame.crop((x0, y0, x0 + 466, y0 + 466))
                    # 4:4:4: the rim lettering is 2 px wide and coloured; chroma subsampling smears it.
                    face.save(args.out / f"{who}_{state}_{i}.jpg", quality=args.quality, subsampling=0)
    print(f"wrote {len(ROWS) * 2 * len(STATES)} faces to {args.out}")


if __name__ == "__main__":
    main()

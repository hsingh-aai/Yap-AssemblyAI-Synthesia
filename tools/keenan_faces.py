# /// script
# requires-python = ">=3.10"
# dependencies = ["pillow"]
# ///
"""Renders Keenan's character faces (Figma: Keenan's Workspace, page YAP, frame 1268:5595) for the watch, with
smooth in-between frames.

Keenan drew two key frames per state (Blurt and Scrib, 5 states each). This script tweens between them:

1. It rebuilds the frame from the Figma MCP's get_design_context code (React + Tailwind; every shape is an SVG
   asset), lays it out in headless Chrome and reads back where every shape landed (centre, size, flips, rotation).
2. Each face's moving parts are split into their SVG leaves (ellipses, paths) and matched between the two key
   frames. Matching leaves are interpolated: ellipse centres and radii, and path points when both paths have the
   same structure (which Keenan's do: pupils slide, mouths reshape, Scrib's slider knob travels). Anything that
   can't be matched cross-fades.
3. Eyes that move by 2 px or less between the key frames are held still (alignment jitter, not motion, as Keenan
   asked); bigger moves, like Scrib's 4 px bob, are kept and tweened.
4. STEPS frames per state with an ease-in-out, rendered at 466/122 (a 122 px face is the 466 px glass).
   Frame 0 is saved whole; frames 1.. are saved as patches of the area that changes, so the watch decodes and
   pushes only that.
5. Blurt's "sent" waveform is left out of its face: the watch draws it live from the microphone.

Output: firmware/yap/main/faces/<who>_<state>_0.jpg and <who>_<state>_<k>_x<X>_y<Y>.jpg (faces.cmake compiles
them in). Run: uv run tools/keenan_faces.py design_context.txt [--out DIR] [--sheet sheet.png]
The asset URLs in the design context expire after 7 days: get a fresh one from Figma first.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import subprocess
import tempfile
import xml.etree.ElementTree as ET
from functools import lru_cache
from html import unescape
from pathlib import Path

from PIL import Image, ImageChops

CHROME = "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
FRAME_W, FRAME_H = 1285, 1412
SCALE = 466 / 122
STEPS = 6                      # frames per state, key frames included
JITTER = 2.0                   # Figma px: eye moves up to this are alignment noise
STATES = ["idle", "listening", "writing", "ready", "nothing"]
SVGNS = "{http://www.w3.org/2000/svg}"

# Runs in the page after layout: every shape's centre, size, flips and rotation, relative to the frame.
PROBE = r"""
<script>
window.addEventListener('load', () => setTimeout(() => {
  const F = document.getElementById('f').getBoundingClientRect(), out = [];
  const pose = el => { let fx = 1, fy = 1, rot = 0;
    for (let e = el; e && e.id !== 'f'; e = e.parentElement) {
      const c = e.classList;
      if (c.contains('rotate-180')) { fx = -fx; fy = -fy; }
      if (c.contains('-scale-y-100')) fy = -fy;
      if (c.contains('-scale-x-100')) fx = -fx;
      if (c.contains('-rotate-45')) rot -= 45;
      if (c.contains('rotate-45')) rot += 45;
    } return { fx, fy, rot }; };
  for (const img of document.querySelectorAll('#f img')) {
    const r = img.getBoundingClientRect();
    out.push({ k: 'img', src: img.getAttribute('src'), cx: r.left - F.left + r.width / 2,
               cy: r.top - F.top + r.height / 2, w: img.offsetWidth, h: img.offsetHeight, ...pose(img) });
  }
  for (const d of document.querySelectorAll('#f div[data-node-id]')) {
    if (d.children.length) continue;
    const bg = getComputedStyle(d).backgroundColor;
    if (!bg || bg === 'rgba(0, 0, 0, 0)') continue;
    const r = d.getBoundingClientRect();
    out.push({ k: 'bar', color: bg, cx: r.left - F.left + r.width / 2, cy: r.top - F.top + r.height / 2,
               w: r.width, h: r.height, fx: 1, fy: 1, rot: 0 });
  }
  const pre = document.createElement('pre'); pre.id = 'probe'; pre.textContent = JSON.stringify(out);
  document.body.appendChild(pre);
}, 300));
</script>"""


def chrome(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run([CHROME, "--headless=new", "--disable-gpu", "--hide-scrollbars",
                           "--allow-file-access-from-files", "--virtual-time-budget=10000", *args],
                          check=True, capture_output=True, text=True)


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
            f'<body><div id="f">{body}</div>{PROBE}</body></html>')


# --- shapes -------------------------------------------------------------------------------------------------------

NUM = re.compile(r"[A-Za-z]|-?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?")
ASSETS: Path


@lru_cache(maxsize=None)
def leaves(src: str) -> tuple[float, float, tuple]:
    """An asset's drawable leaves (in its viewBox), and the viewBox size."""
    root = ET.parse(ASSETS / Path(src).name).getroot()
    _, _, vw, vh = (float(v) for v in root.get("viewBox").split())
    out = []

    def walk(el, inherited: dict):
        # Presentation attributes inherit (Figma puts fill="none" on the <svg>); a leaf pulled out on its own
        # must carry them, or a stroke-only ring gets SVG's default black fill.
        own = {k: v for k, v in el.attrib.items() if k in ("fill", "stroke", "stroke-width", "fill-rule", "clip-rule")}
        inherited = {**inherited, **own}
        tag = el.tag.replace(SVGNS, "")
        if tag in ("ellipse", "circle", "path", "rect"):
            a = {**inherited, **{k: v for k, v in el.attrib.items() if k != "id"}}
            if tag == "circle":
                tag, a["rx"] = "ellipse", a.pop("r")
                a["ry"] = a["rx"]
            out.append({"tag": tag, "a": a})
        for child in el:
            walk(child, inherited)

    walk(root, {})
    return vw, vh, tuple(out)


def lerp(a: float, b: float, t: float) -> float:
    return a + (b - a) * t


def lerp_color(a: str, b: str, t: float) -> str:
    names = {"white": "#ffffff", "black": "#000000"}
    a2, b2 = names.get(a.lower(), a), names.get(b.lower(), b)
    if a2.lower() == b2.lower() or not (a2.startswith("#") and b2.startswith("#")):
        return a if t < 0.5 else b
    rgb = lambda c: [int(c[i:i + 2], 16) for i in (1, 3, 5)]
    return "#" + "".join(f"{round(lerp(x, y, t)):02x}" for x, y in zip(rgb(a2), rgb(b2)))


def leaf_svg(leaf: dict, opacity: float = 1.0) -> str:
    a = dict(leaf["a"])
    if opacity < 1:
        a["opacity"] = f"{opacity:.3f}"
    return f'<{leaf["tag"]} ' + " ".join(f'{k}="{v}"' for k, v in a.items()) + "/>"


def lerp_leaf(la: dict, lb: dict, t: float) -> dict | None:
    """The interpolated leaf, or None if the two can't be blended (then they cross-fade)."""
    if la["tag"] != lb["tag"] or set(la["a"]) != set(lb["a"]):
        return None
    a = {}
    for k, va in la["a"].items():
        vb = lb["a"][k]
        if k == "d":
            ta, tb = NUM.findall(va), NUM.findall(vb)
            if len(ta) != len(tb) or any(x.isalpha() != y.isalpha() or (x.isalpha() and x != y) for x, y in zip(ta, tb)):
                return None
            a[k] = " ".join(x if x.isalpha() else f"{lerp(float(x), float(y), t):.4f}" for x, y in zip(ta, tb))
        elif k in ("fill", "stroke"):
            a[k] = lerp_color(va, vb, t)
        else:
            try:
                a[k] = f"{lerp(float(va), float(vb), t):.4f}"
            except ValueError:
                a[k] = va if t < 0.5 else vb
    return {"tag": la["tag"], "a": a}


def place(p: dict, inner: str, vw: float, vh: float) -> str:
    """An asset's content (in its viewBox) placed at a shape's centre, size, flip and rotation, in face px."""
    sx, sy = p["w"] / vw * p["fx"], p["h"] / vh * p["fy"]
    return (f'<g transform="translate({p["cx"]:.4f} {p["cy"]:.4f}) rotate({p["rot"]:.3f}) '
            f'scale({sx:.5f} {sy:.5f}) translate({-vw / 2:.4f} {-vh / 2:.4f})">{inner}</g>')


# --- the faces ----------------------------------------------------------------------------------------------------

def assign(shapes: list[dict]) -> dict[str, list[dict]]:
    """Split the probed shapes into the 20 faces; each face is found by its 122 px disc."""
    discs = [s for s in shapes if s["k"] == "img" and abs(s["w"] - 122) < 0.5 and abs(s["h"] - 122) < 0.5]
    rows = sorted({round(d["cy"]) for d in discs})
    assert len(rows) == 6, rows  # from the top: Yap x2 (placeholders), Blurt x2, Scrib x2
    names = {rows[2]: ("blurt", 0), rows[3]: ("blurt", 1), rows[4]: ("scrib", 0), rows[5]: ("scrib", 1)}
    faces = {}
    for d in discs:
        if round(d["cy"]) not in names:
            continue
        who, frame = names[round(d["cy"])]
        col = sorted(x["cx"] for x in discs if round(x["cy"]) == round(d["cy"])).index(d["cx"])
        ox, oy = d["cx"] - 61, d["cy"] - 61
        faces[f"{who}_{STATES[col]}_{frame}"] = [
            {**s, "cx": s["cx"] - ox, "cy": s["cy"] - oy} for s in shapes
            if ox <= s["cx"] <= ox + 122 and oy <= s["cy"] <= oy + 122]
    assert len(faces) == 20, sorted(faces)
    return faces


def is_static(s: dict) -> bool:
    """Disc, ring and rim lettering: the same in both key frames, drawn as they are."""
    return s["w"] > 100 or s["cy"] > 100


def sig(s: dict) -> tuple:
    return ("bar",) if s["k"] == "bar" else tuple(l["tag"] for l in leaves(s["src"])[2])


def match(fa: list[dict], fb: list[dict]) -> list[tuple[dict | None, dict | None]]:
    """Pair up the moving parts of two key frames: the same kind of shape, nearest first."""
    pairs, left = [], list(fb)
    for a in sorted(fa, key=lambda s: -s["w"] * s["h"]):
        cands = [b for b in left if sig(b) == sig(a)]
        if not cands:
            pairs.append((a, None))
            continue
        b = min(cands, key=lambda b: math.hypot(a["cx"] - b["cx"], a["cy"] - b["cy"])
                + abs(a["w"] - b["w"]) + abs(a["h"] - b["h"]))
        left.remove(b)
        pairs.append((a, b))
    return pairs + [(None, b) for b in left]


def render_shape(s: dict, opacity: float = 1.0) -> str:
    if s["k"] == "bar":
        return (f'<rect x="{s["cx"] - s["w"] / 2:.3f}" y="{s["cy"] - s["h"] / 2:.3f}" width="{s["w"]:.3f}" '
                f'height="{s["h"]:.3f}" rx="0.5" fill="{s["color"]}" opacity="{opacity:.3f}"/>')
    vw, vh, ls = leaves(s["src"])
    return place(s, "".join(leaf_svg(l, opacity) for l in ls), vw, vh)


def tween(a: dict, b: dict, t: float) -> str:
    if a["k"] == "bar":
        p = {**a, **{k: lerp(a[k], b[k], t) for k in ("cx", "cy", "w", "h")}}
        return render_shape(p)
    vwa, vha, la = leaves(a["src"])
    vwb, vhb, lb = leaves(b["src"])
    if (a["fx"], a["fy"]) != (b["fx"], b["fy"]) or len(la) != len(lb):
        return render_shape(a, 1 - t) + render_shape(b, t)
    p = {k: lerp(a[k], b[k], t) for k in ("cx", "cy", "w", "h", "rot")}
    p["fx"], p["fy"] = a["fx"], a["fy"]
    inner = ""
    for x, y in zip(la, lb):
        m = lerp_leaf(x, y, t)
        inner += leaf_svg(m) if m else leaf_svg(x, 1 - t) + leaf_svg(y, t)
    return place(p, inner, lerp(vwa, vwb, t), lerp(vha, vhb, t))


def ease(u: float) -> float:
    return u * u * (3 - 2 * u)


def face_frames(name: str, faces: dict) -> tuple[list[str], list[str]]:
    fa, fb = faces[f"{name}_0"], faces[f"{name}_1"]
    static = "".join(render_shape(s) for s in fa if is_static(s))
    moving_a = [dict(s) for s in fa if not is_static(s)]
    moving_b = [dict(s) for s in fb if not is_static(s)]
    if name == "blurt_writing":  # the waveform is drawn live by the watch
        moving_a = [s for s in moving_a if s["k"] != "bar"]
        moving_b = [s for s in moving_b if s["k"] != "bar"]
    pairs = match(moving_a, moving_b)
    notes = []
    for a, b in pairs:  # eye alignment: a small move of a whole eye is jitter
        if a and b and a["k"] == "img" and len(leaves(a["src"])[2]) >= 2 and abs(a["w"] - b["w"]) < 0.5:
            d = math.hypot(a["cx"] - b["cx"], a["cy"] - b["cy"])
            if 0 < d <= JITTER:
                notes.append(f"eye at {a['cx']:.0f},{a['cy']:.0f} held still (moved {d:.1f} px)")
                b["cx"], b["cy"] = a["cx"], a["cy"]
    out = []
    for k in range(STEPS):
        t = ease(k / (STEPS - 1))
        body = static
        for a, b in pairs:
            body += tween(a, b, t) if a and b else render_shape(a, 1 - t) if a else render_shape(b, t)
        out.append(body)
    return out, notes


def render_all(frames: dict[str, list[str]], tmp: Path) -> dict[str, list[Image.Image]]:
    """Every frame on one page (one Chrome screenshot), then cut apart."""
    names = sorted(frames)
    cells = [f'<svg style="position:absolute;left:{c * 122}px;top:{r * 122}px" width="122" height="122" '
             f'viewBox="0 0 122 122" xmlns="http://www.w3.org/2000/svg">{body}</svg>'
             for r, n in enumerate(names) for c, body in enumerate(frames[n])]
    page = tmp / "tweens.html"
    page.write_text('<!doctype html><html><head><meta charset="utf-8"><style>html,body{margin:0;background:#000}'
                    '</style></head><body>' + "".join(cells) + "</body></html>")
    shot = tmp / "tweens.png"
    # At exactly 4x every cell starts on a whole pixel, so the parts that don't move come out identical in every
    # frame (at 3.82x Chrome's sub-pixel offsets made the ring's anti-aliasing differ from cell to cell). Then the
    # same downscale to 466 for all.
    chrome("--force-device-scale-factor=4", f"--window-size={STEPS * 122},{len(names) * 122}",
           f"--screenshot={shot}", page.as_uri())
    im = Image.open(shot).convert("RGB")
    return {n: [im.crop((c * 488, r * 488, c * 488 + 488, r * 488 + 488)).resize((466, 466), Image.LANCZOS)
                for c in range(STEPS)] for r, n in enumerate(names)}


def changed_box(frames: list[Image.Image]) -> tuple[int, int, int, int] | None:
    box = None
    for f in frames[1:]:
        b = ImageChops.difference(frames[0], f).convert("L").point(lambda v: 255 if v > 40 else 0).getbbox()  # Chrome AA noise is < 30
        if b:
            box = b if not box else (min(box[0], b[0]), min(box[1], b[1]), max(box[2], b[2]), max(box[3], b[3]))
    if not box:
        return None
    x0, y0 = max(0, box[0] - 3) & ~1, max(0, box[1] - 3) & ~1           # even, for the CO5300
    x1, y1 = min(466, (box[2] + 5) & ~1), min(466, (box[3] + 5) & ~1)
    return x0, y0, x1, y1


def main() -> None:
    global ASSETS
    ap = argparse.ArgumentParser()
    ap.add_argument("design_context", type=Path, help="get_design_context output for node 1268:5595")
    ap.add_argument("--out", type=Path, default=Path(__file__).resolve().parents[1] / "firmware/yap/main/faces")
    ap.add_argument("--quality", type=int, default=90)
    ap.add_argument("--sheet", type=Path, help="also write a contact sheet of every frame")
    ap.add_argument("--png", type=Path, help="also save every frame as a PNG here (for checking)")
    args = ap.parse_args()
    code = args.design_context.read_text()
    # Newer Figma MCP output declares one prefix and builds each URL from it (`${assetPathPrefix}/abc.svg`):
    # spell those out, so both forms read the same below.
    prefix = re.search(r'const assetPathPrefix = "(https://[^"]+)"', code)
    if prefix:
        code = re.sub(r"`\$\{assetPathPrefix\}([^`]*)`", lambda m: f'"{prefix.group(1)}{m.group(1)}"', code)
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        ASSETS = tmp / "assets"
        ASSETS.mkdir()
        for name, url in re.findall(r'const (img\w+) = "(https://[^"]+)"', code):
            # curl, not urllib: Figma answers Python's default client with an empty body.
            subprocess.run(["curl", "-fsSL", "-o", str(ASSETS / f"{name}.svg"), url], check=True)
            assert (ASSETS / f"{name}.svg").stat().st_size > 0, f"empty asset {name}"
        page = tmp / "frame.html"
        page.write_text(build_html(code))  # next to assets/: relative URLs
        dom = chrome(f"--window-size={FRAME_W},{FRAME_H}", "--dump-dom", page.as_uri()).stdout
        shapes = json.loads(unescape(re.search(r'<pre id="probe">(.*?)</pre>', dom, re.S).group(1)))
        faces = assign(shapes)
        frames = {}
        for w in ("blurt", "scrib"):
            for s in STATES:
                frames[f"{w}_{s}"], notes = face_frames(f"{w}_{s}", faces)
                for n in notes:
                    print(f"{w}_{s}: {n}")
        images = render_all(frames, tmp)

    if args.png:
        args.png.mkdir(parents=True, exist_ok=True)
        for name, fr in images.items():
            for k, f in enumerate(fr):
                f.save(args.png / f"{name}_{k}.png")
    args.out.mkdir(parents=True, exist_ok=True)
    for old in args.out.glob("*.jpg"):
        old.unlink()
    for name, fr in sorted(images.items()):
        # 4:4:4: the rim lettering is 2 px wide and coloured; chroma subsampling smears it.
        fr[0].save(args.out / f"{name}_0.jpg", quality=args.quality, subsampling=0)
        box = changed_box(fr)
        if box:
            for k in range(1, STEPS):
                fr[k].crop(box).save(args.out / f"{name}_{k}_x{box[0]}_y{box[1]}.jpg", quality=args.quality,
                                     subsampling=0)
        print(f"{name:16s} " + ("static" if not box else f"{box[2] - box[0]}x{box[3] - box[1]} patch at {box[0]},{box[1]}"))
    files = list(args.out.glob("*.jpg"))
    print(f"{len(files)} files, {sum(p.stat().st_size for p in files) // 1024} KB in {args.out}")
    if args.sheet:
        names = sorted(images)
        sheet = Image.new("RGB", (STEPS * 236, len(names) * 236), "gray")
        for r, n in enumerate(names):
            for c, f in enumerate(images[n]):
                sheet.paste(f.resize((233, 233), Image.LANCZOS), (c * 236, r * 236))
        sheet.save(args.sheet)


if __name__ == "__main__":
    main()

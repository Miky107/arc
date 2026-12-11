"""arctl build: turn a theme into a profile of bundles arc's players can play.

    arctl build THEME_DIR [--out build/profiles] [--cache build/cache]

A theme is a folder holding theme.toml and the assets it names (paths relative
to the file that names them); it can live anywhere. The profile takes the
folder's name. Writes <out>/<name>/{panel/,lights/,manifest.json}, the preview
<out>/.previews/<name>.jpg and <out>/.<name>.d, a make rule listing every input
file the build read (theme files, fonts, images, video), so make rebuilds a
profile exactly when one of them changes.
Everything costly is decided here (fonts, backgrounds, video, effects), so the
players on arc only read and send bytes. Runs on the Mac: Python 3.11+, Pillow,
ffmpeg, and Docker for the linux/amd64 arc-panel used to bake and check strips.
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import io
import json
import math
import random
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import urllib.request
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
BIN = ROOT / "out" / "bin"
IMAGE = "arc-build:24.04"
LAND_H = 1080
MAX_FRAME = 260 * 1024
METRICS = ["cpu", "temp", "ram", "disk", "net_down", "net_up", "uptime_h", "clock", "date"]
HALIGN = {"l": 0, "m": 1, "r": 2}
VALIGN = {"a": 0, "m": 1, "s": 2}


class ThemeError(Exception):
    pass


INPUTS: set[Path] = set()  # every file the build reads, for <out>/.<name>.d


def used(p: Path) -> Path:
    INPUTS.add(p.resolve())
    return p


# ---------------------------------------------------------------- theme load

def merge(base: dict, over: dict) -> dict:
    out = dict(base)
    for k, v in over.items():
        out[k] = merge(out[k], v) if isinstance(v, dict) and isinstance(out.get(k), dict) else v
    return out


def load_theme(path: Path) -> tuple[dict, Path]:
    raw = tomllib.loads(used(path).read_text())
    base_dir = path.parent
    if "extends" in raw:
        parent, base_dir = load_theme(path.parent / raw.pop("extends"))
        raw = merge(parent, raw)
    return raw, base_dir


def colour(s: str) -> tuple[int, int, int]:
    s = s.lstrip("#")
    if len(s) != 6:
        raise ThemeError(f"colour {s!r} is not #rrggbb")
    return tuple(int(s[i:i + 2], 16) for i in (0, 2, 4))


# ------------------------------------------------------------------- docker

def docker(cmd: str, inputs: dict[str, Path], outputs: list[str], dest: Path) -> str:
    """Run cmd in the build image with `inputs` (arcname -> path) under /w; copy `outputs` back to dest."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for arc, p in inputs.items():
            tar.add(str(p), arcname=arc)
    script = f"set -eu; mkdir -p /w && cd /w && tar -xf - && {{ {cmd} ; }} >/w/.stdout && tar -cf - .stdout {' '.join(outputs)}"
    proc = subprocess.run(["docker", "run", "--rm", "-i", "--platform", "linux/amd64", "-e", "TZ=America/Bogota",
                           IMAGE, "sh", "-c", script], input=buf.getvalue(), capture_output=True)
    if proc.returncode:
        raise ThemeError(f"docker step failed: {cmd}\n{proc.stderr.decode(errors='replace')[-2000:]}")
    dest.mkdir(parents=True, exist_ok=True)
    with tarfile.open(fileobj=io.BytesIO(proc.stdout)) as tar:
        tar.extractall(dest, filter="data")
    out = (dest / ".stdout").read_text()
    (dest / ".stdout").unlink()
    return out


# -------------------------------------------------------------------- panel

def gradient(w: int, top, bottom) -> Image.Image:
    col = Image.new("RGB", (1, LAND_H))
    for y in range(LAND_H):
        t = y / (LAND_H - 1)
        col.putpixel((0, y), tuple(int(a + (b - a) * t) for a, b in zip(top, bottom)))
    return col.resize((w, LAND_H))


def fonts_of(panel: dict, base: Path) -> dict[str, ImageFont.FreeTypeFont]:
    fdir = base / panel.get("font_dir", ".")
    out = {}
    for name, spec in panel.get("fonts", {}).items():
        p = fdir / spec["file"]
        if not p.exists():
            raise ThemeError(f"font {name}: {p} not found")
        out[name] = ImageFont.truetype(str(used(p)), spec["size"])
    return out


def missing_glyph(font: ImageFont.FreeTypeFont, ch: str) -> bool:
    if ch.isspace():
        return False
    probe = "\U0010FFFD"

    def raster(c):
        img = Image.new("L", (200, 200), 0)
        ImageDraw.Draw(img).text((20, 20), c, font=font, fill=255)
        return img.tobytes()
    return raster(ch) == raster(probe)


def printf_charset(fmt: str) -> str:
    lit = fmt.replace("%%", "%")
    i = lit.find("%")
    # the conversion spec (flags, width, precision, d|f) is replaced by digits, sign, point and padding
    j = i + 1
    while j < len(lit) and lit[j] in "-+ #0123456789.":
        j += 1
    if i < 0 or j >= len(lit) or lit[j] not in "df":
        raise ThemeError(f"format {fmt!r} needs exactly one %d or %f")
    return lit[:i] + lit[j + 1:] + "0123456789-. " + ("+" if "+" in lit[i:j] else "")


def strftime_charset(fmt: str) -> str:
    chars = set()
    t = dt.datetime(2026, 1, 1, 12)
    while t.year < 2126:  # every day for 100 years (years, weekdays, day numbers), then every second of a day
        chars |= set(t.strftime(fmt))
        t += dt.timedelta(days=1)
    t = dt.datetime(2026, 1, 1)
    for _ in range(24 * 3600):
        chars |= set(t.strftime(fmt))
        t += dt.timedelta(seconds=1)
    return "".join(sorted(chars))


def ring_map(radius: int, width: int) -> bytes:
    size = 2 * radius + 1
    best = Image.new("L", (size, size), 255)
    for p in range(1, 101):
        m = Image.new("L", (size, size), 0)
        ImageDraw.Draw(m).arc((0, 0, 2 * radius, 2 * radius), 135, 135 + 270 * p / 100, fill=255, width=width)
        best = ImageChops.darker(best, m.point(lambda v, p=p: p if v else 255))
    return best.tobytes()


def glyph_blob(used: dict[int, tuple[ImageFont.FreeTypeFont, str]]) -> bytes:
    out = bytearray(b"WGLY")
    out += struct.pack("<B", len(used))
    for fid, (font, chars) in sorted(used.items()):
        ascent, descent = font.getmetrics()
        out += struct.pack("<BhhH", fid, ascent, descent, len(chars))
        for ch in chars:
            adv = round(font.getlength(ch))
            x0, y0, x1, y1 = font.getbbox(ch, anchor="ls")
            w, h = max(0, x1 - x0), max(0, y1 - y0)
            mask = Image.new("L", (max(1, w), max(1, h)), 0)
            if w and h:
                ImageDraw.Draw(mask).text((-x0, -y0), ch, font=font, fill=255, anchor="ls")
            out += struct.pack("<IhhhHH", ord(ch), adv, x0, y0, w, h)
            out += mask.tobytes()[: w * h]
    return bytes(out)


def fixed(s: str, n: int) -> bytes:
    b = s.encode()
    if len(b) >= n:
        raise ThemeError(f"{s!r} is longer than {n - 1} bytes")
    return b + b"\0" * (n - len(b))


def fetch(spec: dict, cache: Path) -> Path:
    """A remote source: {url, sha256}. Downloaded once into the cache and checked."""
    url, want = spec.get("url"), spec.get("sha256")
    if not url or not want:
        raise ThemeError("a remote source needs url and sha256")
    dest = cache / "sources" / (want + Path(url.split("?")[0]).suffix)
    if not dest.exists():
        dest.parent.mkdir(parents=True, exist_ok=True)
        part = dest.with_suffix(dest.suffix + ".part")
        req = urllib.request.Request(url, headers={"User-Agent": "arctl-build/1"})
        h = hashlib.sha256()
        with urllib.request.urlopen(req) as r, open(part, "wb") as f:
            while chunk := r.read(1 << 20):
                h.update(chunk)
                f.write(chunk)
        if h.hexdigest() != want:
            part.unlink()
            raise ThemeError(f"{url}: sha256 {h.hexdigest()} is not {want}")
        part.rename(dest)
    return dest


def bake_video(region: dict, idx: int, fps: int, quality: int, base: Path, cache: Path) -> Path:
    spec = region["source"]
    src = fetch(spec, cache) if isinstance(spec, dict) else used(base / spec).resolve()
    if not src.exists():
        raise ThemeError(f"video {src} not found")
    w, x = region["width"], region["x"]
    key = json.dumps([src.name, src.stat().st_size, region["start"], region["duration"], region["filter"],
                      region.get("intermediate_q", 4), fps, quality, x, w,
                      hashlib.sha256((BIN / "arc-panel").read_bytes()).hexdigest()]).encode()
    h = hashlib.sha256(key).hexdigest()[:16]
    out = cache / f"strips-{h}.bin"
    if out.exists():
        return out
    with tempfile.TemporaryDirectory(dir=cache) as tmp:
        frames = Path(tmp) / "frames"
        frames.mkdir()
        cmd = ["ffmpeg", "-v", "error", "-y", "-ss", str(region["start"]), "-t", str(region["duration"]), "-i", str(src),
               "-vf", f"fps={fps},{region['filter']}", "-q:v", str(region.get("intermediate_q", 4)), str(frames / "%05d.jpg")]
        subprocess.run(cmd, check=True)
        names = sorted(p.name for p in frames.iterdir())
        with Image.open(frames / names[0]) as im:
            if im.size != (w, LAND_H):
                raise ThemeError(f"region {idx}: filter gives {im.size}, need {(w, LAND_H)}")
        info = docker(f"./arc-panel bake strips.bin --start-row {x // 16} --quality {quality} frames/*.jpg",
                      {"arc-panel": BIN / "arc-panel", "frames": frames}, ["strips.bin"], Path(tmp) / "o")
        shutil.move(Path(tmp) / "o" / "strips.bin", out)
        (cache / f"strips-{h}.json").write_text(info)
    return out


def build_panel(theme: dict, base: Path, dest: Path, cache: Path) -> dict:
    panel = theme["panel"]
    lw, lh = panel.get("size", [2400, 1080])
    if lh != LAND_H:
        raise ThemeError("panel height must be 1080")
    fps, quality, brightness = panel.get("fps", 12), panel.get("quality", 85), panel.get("brightness", 70)
    F = fonts_of(panel, base)
    regions = panel["regions"]
    x = 0
    for i, r in enumerate(regions):
        if r["x"] != x or r["width"] % 16 or r["width"] <= 0:
            raise ThemeError(f"region {i}: regions must tile the width left to right on 16-px steps")
        x += r["width"]
    if x != lw:
        raise ThemeError(f"regions cover {x}px of {lw}")

    widgets = panel.get("widgets", [])
    font_ids: dict[str, int] = {}
    used: dict[int, list] = {}
    rings: list[tuple[int, int]] = []
    records = []
    for wi, w in enumerate(widgets):
        ri = w["region"]
        if regions[ri]["kind"] != "stats":
            raise ThemeError(f"widget {wi}: region {ri} is not a stats region")
        metric = w["metric"]
        if metric not in METRICS:
            raise ThemeError(f"widget {wi}: unknown metric {metric!r}")
        a = b = (0, 0, 0)
        lo = hi = 0
        fmt, missing, ref, ha, va, X, Y, W, H = "", "--", 0, 0, 0, 0, 0, 0, 0
        if w["kind"] == "text":
            fname = w["font"]
            if fname not in F:
                raise ThemeError(f"widget {wi}: unknown font {fname!r}")
            ref = font_ids.setdefault(fname, len(font_ids))
            fmt, missing = w["format"], w.get("missing", "--")
            chars = strftime_charset(fmt) if metric in ("clock", "date") else printf_charset(fmt)
            chars += missing
            used.setdefault(ref, [F[fname], set()])[1].update(chars)
            anchor = w.get("anchor", "la")
            ha, va = HALIGN[anchor[0]], VALIGN[anchor[1]]
            X, Y = w["at"]
            a = colour(w["color"])
            kind = 0
        elif w["kind"] in ("ring", "bar"):
            a, b = (colour(c) for c in w["colors"])
            lo, hi = w.get("ramp", [0, 100])
            if w["kind"] == "ring":
                geo = (w["radius"], w["width"])
                if geo not in rings:
                    rings.append(geo)
                ref = rings.index(geo)
                X, Y = w["center"]
                kind = 1
            else:
                X, Y = w["at"]
                W, H = w["size"]
                kind = 2
        else:
            raise ThemeError(f"widget {wi}: unknown kind {w['kind']!r}")
        records.append(struct.pack("<6B4h3B3B2h", kind, ri, METRICS.index(metric), ref, ha, va, X, Y, W, H, *a, *b, lo, hi)
                       + fixed(fmt, 32) + fixed(missing, 8))

    glyph_sets = {}
    for fid, (font, chars) in used.items():
        chars = "".join(sorted(chars))
        bad = [c for c in chars if missing_glyph(font, c)]
        if bad:
            raise ThemeError(f"font id {fid} lacks glyphs for {bad!r}")
        glyph_sets[fid] = (font, chars)

    dest.mkdir(parents=True)
    region_recs = []
    for i, r in enumerate(regions):
        if r["kind"] == "video":
            strips = bake_video(r, i, fps, quality, base, cache)
            name = f"strips{i}.bin"
            shutil.copyfile(strips, dest / name)
            kind = 0
        elif r["kind"] == "stats":
            img = gradient(r["width"], *(colour(c) for c in r["gradient"]))
            d = ImageDraw.Draw(img)
            for w in widgets:
                if w["region"] == i and w["kind"] == "ring":
                    cx, cy, rad = *w["center"], w["radius"]
                    d.arc((cx - rad, cy - rad, cx + rad, cy + rad), 135, 405, fill=colour(w["track"]), width=w["width"])
                if w["region"] == i and w["kind"] == "bar" and "track" in w:
                    X, Y = w["at"]; W, H = w["size"]
                    d.rectangle((X, Y, X + W - 1, Y + H - 1), fill=colour(w["track"]))
            for s in panel.get("static", []):
                if s["region"] != i:
                    continue
                if s["kind"] == "text":
                    d.text(tuple(s["at"]), s["text"], font=F[s["font"]], fill=colour(s["color"]), anchor=s.get("anchor", "la"))
                elif s["kind"] == "line":
                    d.line((*s["from"], *s["to"]), fill=colour(s["color"]), width=s.get("width", 1))
                elif s["kind"] == "image":
                    with Image.open(used(base / s["file"])) as im:
                        img.paste(im.convert("RGB"), tuple(s["at"]))
                else:
                    raise ThemeError(f"unknown static kind {s['kind']!r}")
            name = f"bg{i}.rgb"
            # framebuffer orientation (90 degrees cw), so the player reads one 16-row band per pread
            (dest / name).write_bytes(img.transpose(Image.Transpose.ROTATE_270).tobytes())
            kind = 1
        else:
            raise ThemeError(f"region {i}: unknown kind {r['kind']!r}")
        region_recs.append(struct.pack("<BBHH", kind, 0, r["x"], r["width"]) + fixed(name, 64))

    (dest / "glyphs.bin").write_bytes(glyph_blob(glyph_sets))
    ring_blob = bytearray(b"ARCR") + struct.pack("<B", len(rings))
    for rad, wid in rings:
        ring_blob += struct.pack("<H", rad) + ring_map(rad, wid)
    (dest / "rings.bin").write_bytes(bytes(ring_blob))
    head = b"ARCP" + struct.pack("<HHBBBBHH", 2, fps, brightness, quality, len(regions), len(records), lw, lh)
    (dest / "panel.bin").write_bytes(head + b"".join(region_recs) + b"".join(records))
    return {"fps": fps, "brightness": brightness, "quality": quality, "regions": len(regions), "widgets": len(records),
            "fonts": {n: i for n, i in font_ids.items()}, "rings": rings}


def check_panel(dest: Path, preview: Path) -> dict:
    files = {f"b/{p.name}": p for p in dest.iterdir()}
    files["arc-panel"] = BIN / "arc-panel"
    out = docker("./arc-panel check b && ./arc-panel run --bundle b --once once.jpg", files, ["once.jpg"], preview.parent / ".chk")
    lines = [json.loads(l) for l in out.splitlines() if l.startswith("{")]
    preview.parent.mkdir(parents=True, exist_ok=True)
    shutil.move(preview.parent / ".chk" / "once.jpg", preview)
    shutil.rmtree(preview.parent / ".chk")
    res = {**lines[0], "preview_bytes": lines[1]["bytes"]}
    if not res["ok"]:
        raise ThemeError(f"worst-case frame {res['worst_frame']} B exceeds {MAX_FRAME} B")
    return res


# ------------------------------------------------------------------- lights

def aurora(L: dict, p: dict) -> tuple[bytes, dict]:
    """Deep-navy swells with frost glints (the winter effect), baked to a seamless loop."""
    fps, loop, zones, leds, level = L["fps"], L["loop_seconds"], L["zones"], L["leds"], L.get("level", 1.0)
    night, steel, ice, glint = (colour(p[k]) for k in ("night", "steel", "ice", "glint"))

    def snap(period: float) -> float:  # a whole number of cycles per loop, sign kept
        k = max(1, round(loop / abs(period)))
        return math.copysign(loop / k, period)

    w1, w2, br, gl = p["wave1"], p["wave2"], p["breath"], p["glints"]
    P1, P2, PB = snap(w1["period"]), snap(w2["period"]), snap(br["period"])
    n = int(round(fps * loop))
    dt_ = 1.0 / fps
    rng = random.Random(L.get("seed", 1))
    births: list[list[list[float]]] = [[[] for _ in range(leds)] for _ in range(zones)]
    for f in range(n):  # same process as the old live loop: per frame, per strip
        for z in range(zones):
            if rng.random() < dt_ / gl["mean_interval"]:
                births[z][int(rng.random() * leds)].append(f * dt_)

    def lerp(c, d, t):
        return tuple(x + (y - x) * t for x, y in zip(c, d))

    def frame(t: float) -> bytes:
        out = bytearray()
        breath = (1 - br["depth"]) + br["depth"] * math.sin(2 * math.pi * t / PB)
        for z in range(zones):
            for l in range(leds):
                u = l / leds
                a = math.sin(2 * math.pi * (u * w1["cycles_per_led_span"] + t / P1) + z * w1["phase_per_zone"])
                b = math.sin(2 * math.pi * (u * w2["cycles_per_led_span"] + t / P2) + z * w2["phase_per_zone"])
                v = max(0.0, (a + b) / 2)
                c = lerp(night, steel, min(1.0, v * 1.4))
                if v > 0.75:
                    c = lerp(c, ice, (v - 0.75) / 0.25)
                c = tuple(x * breath for x in c)
                ages = [(t - bt) % loop for bt in births[z][l]]
                ages = [g for g in ages if g < gl["duration"]]
                if ages:
                    s = math.sin(math.pi * min(ages) / gl["duration"])
                    c = lerp(c, glint, s * s)
                out += bytes(max(0, min(255, math.floor(x * level + 0.5))) for x in c)
        return bytes(out)

    frames = [frame(f * dt_) for f in range(n)]
    wrap = frame(loop)  # must equal frame 0 for a seamless loop
    seam = max(abs(x - y) for x, y in zip(wrap, frames[0]))
    step = max(max(abs(x - y) for x, y in zip(frames[f], frames[f + 1])) for f in range(0, n - 1, max(1, n // 200)))
    if seam > 1:
        raise ThemeError(f"lights loop is not seamless (seam diff {seam})")
    return b"".join(frames), {"frames": n, "periods_s": [P1, P2, PB], "seam_max_diff": seam, "typical_step_max": step}


EFFECTS = {"aurora": aurora}


def build_lights(theme: dict, dest: Path) -> dict:
    L = theme["lights"]
    zones, leds = L.get("zones", 4), L.get("leds", 40)
    dest.mkdir(parents=True)
    if L["kind"] == "off":
        (dest / "lights.bin").write_bytes(b"ARCL" + struct.pack("<HHBBHI", 1, 0, zones, 1, leds, 0))
        return {"kind": "off", "zones": zones, "leds": leds}
    if L["kind"] != "baked":
        raise ThemeError(f"lights kind {L['kind']!r}")
    table, info = EFFECTS[L["effect"]](L, L.get("params", {}))
    head = b"ARCL" + struct.pack("<HHBBHI", 1, L["fps"], zones, 0, leds, info["frames"])
    (dest / "lights.bin").write_bytes(head + table)
    return {"kind": "baked", "effect": L["effect"], "fps": L["fps"], "zones": zones, "leds": leds,
            "bytes": len(head) + len(table), **info}


# --------------------------------------------------------------------- main

def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(prog="arctl build")
    ap.add_argument("theme", type=Path, help="theme folder (or its theme.toml)")
    ap.add_argument("--out", type=Path, default=ROOT / "build" / "profiles")
    ap.add_argument("--cache", type=Path, default=ROOT / "build" / "cache")
    a = ap.parse_args(argv)
    for b in ("arc-panel", "arc-lights"):
        if not (BIN / b).exists():
            raise ThemeError(f"{BIN / b} missing: run ./arctl bin")
    tfile = a.theme / "theme.toml" if a.theme.is_dir() else a.theme
    if not tfile.is_file():
        raise ThemeError(f"{tfile} not found")
    tfile = tfile.resolve()
    theme, base = load_theme(tfile)
    name = tfile.parent.name
    cache = a.cache
    cache.mkdir(parents=True, exist_ok=True)
    stage = a.out / f".{name}.tmp"
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)
    panel = build_panel(theme, base, stage / "panel", cache)
    check = check_panel(stage / "panel", a.out / ".previews" / f"{name}.jpg")
    lights = build_lights(theme, stage / "lights")
    manifest = {"name": name, "theme": str(tfile), "built": dt.datetime.now().isoformat(timespec="seconds"),
                "panel": {**panel, **check}, "lights": lights,
                "players": {b: hashlib.sha256((BIN / b).read_bytes()).hexdigest()[:16] for b in ("arc-panel", "arc-lights")}}
    (stage / "manifest.json").write_text(json.dumps(manifest, indent=1) + "\n")
    final = a.out / name
    if final.exists():
        shutil.rmtree(final)
    stage.rename(final)
    esc = lambda p: str(p).replace(" ", "\\ ")
    rule = f"{esc(final / 'manifest.json')}: " + " ".join(esc(p) for p in sorted(INPUTS)) + "\n"
    (a.out / f".{name}.d").write_text(rule)
    print(json.dumps(manifest, indent=1))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main(sys.argv[1:]))
    except ThemeError as e:
        print(f"arctl build: {e}", file=sys.stderr)
        raise SystemExit(1)

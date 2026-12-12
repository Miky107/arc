"""arctl build: turn a theme into a profile of bundles arc's players can play.

    arctl build THEME_DIR [--out build/profiles] [--cache build/cache]

A theme is a folder holding theme.toml and the assets it names (paths relative
to the file that names them); it can live anywhere. The profile takes the
folder's name. Writes <out>/<name>/{panel/,lights/,manifest.json} (and strip/,
a second panel bundle, when the theme has a [strip]; no panel/ when its [panel]
is kind = "off"), the preview
<out>/.previews/<name>.jpg (and <name>.strip.jpg) and <out>/.<name>.d, a make rule listing every input
file the build read (theme files, fonts, images, video), so make rebuilds a
profile exactly when one of them changes.
Everything costly is decided here (fonts, backgrounds, video, effects), so the
players on arc only read and send bytes. Runs on the Mac: Python 3.11+, Pillow,
ffmpeg, and Docker for the linux/amd64 arc-bake (bakes strips) and arc-panel
(checks the bundle).
"""
from __future__ import annotations

import argparse
import ast
import bisect
import datetime as dt
import hashlib
import io
import json
import math
import operator
import random
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import types
import urllib.request
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
BIN = ROOT / "out" / "bin"
IMAGE = "arc-build:24.04"
MAX_FRAME = 260 * 1024
FB_MAX = 2400  # largest framebuffer side the player encodes
METRICS = ["cpu", "temp", "ram", "disk", "net_down", "net_up", "uptime_h", "clock", "date"]
# the values a built-in metric can take (arc-panel's METRIC_LO/HI); a source declares its range
DOMAIN = {"cpu": (0, 100), "temp": (-50, 150), "ram": (0, 100), "disk": (0, 100),
          "net_down": (0, 100000), "net_up": (0, 100000), "uptime_h": (0, 1e6)}
MAX_SOURCES = 8
MAX_GRAPHS = 8
MAX_RINGS = 8  # arc-panel's MAX_RINGS: ring geometries, and rings with a head
MAX_SPRITES = 16  # arc-panel's MAX_SPRITES and SPRITE_MAX: the images of marks and heads
SPRITE_MAX = 256
PANEL_VERSION = 6
DISPLAY_PORTS = ["hongtai-cdc"]  # arc-panel's display_ports[], in order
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
    parent = {}
    if "extends" in raw:
        parent, _ = load_theme(path.parent / raw.pop("extends"))
    # Anchor each local asset before merging, while its declaring file is known.
    base_dir = path.absolute().parent
    for screen in ("panel", "strip"):
        panel = raw.get(screen)
        if not isinstance(panel, dict):
            continue
        if "font_dir" in panel:
            panel["font_dir"] = str(base_dir / panel["font_dir"])
        elif "font_dir" not in (parent.get(screen) or {}):
            for font in panel.get("fonts", {}).values():
                if "file" in font:
                    font["file"] = str(base_dir / font["file"])
        for section, keys in (("regions", ("source",)), ("static", ("file",)),
                              ("widgets", ("mark", "last", "head", "reached"))):
            for item in panel.get(section, []):
                for key in keys:
                    if isinstance(item.get(key), str):
                        item[key] = str(base_dir / item[key])
    return merge(parent, raw), base_dir


# A theme may name numbers in [vars] and use them anywhere as ${expression}: a string
# that is only "${...}" becomes the number, "${...}" inside a longer string (an ffmpeg
# filter) is replaced by it. Resolved after extends, so a child that changes a var
# moves everything computed from it. Vars are read in order; each may use the ones above.
VAR_REF = re.compile(r"\$\{([^}]*)\}")
VAR_OPS = {ast.Add: operator.add, ast.Sub: operator.sub, ast.Mult: operator.mul, ast.Div: operator.truediv,
           ast.FloorDiv: operator.floordiv, ast.Mod: operator.mod}


def evaluate(expr: str, names: dict, where: str) -> int | float:
    def ev(n: ast.AST) -> int | float:
        if isinstance(n, ast.Constant) and type(n.value) in (int, float):
            return n.value
        if isinstance(n, ast.Name):
            if n.id not in names:
                raise ThemeError(f"{where}: ${{{expr}}}: {n.id!r} is not a var declared above")
            return names[n.id]
        if isinstance(n, ast.UnaryOp) and isinstance(n.op, (ast.USub, ast.UAdd)):
            v = ev(n.operand)
            return -v if isinstance(n.op, ast.USub) else v
        if isinstance(n, ast.BinOp) and type(n.op) in VAR_OPS:
            a, b = ev(n.left), ev(n.right)
            if b == 0 and not isinstance(n.op, (ast.Add, ast.Sub, ast.Mult)):
                raise ThemeError(f"{where}: ${{{expr}}} divides by zero")
            return VAR_OPS[type(n.op)](a, b)
        raise ThemeError(f"{where}: ${{{expr}}}: only numbers, vars, + - * / // %, unary minus and brackets")
    try:
        tree = ast.parse(expr.strip(), mode="eval")
    except SyntaxError:
        raise ThemeError(f"{where}: ${{{expr}}} is not an expression") from None
    v = ev(tree.body)
    return int(v) if isinstance(v, float) and v.is_integer() else v


def substitute(v, names: dict, where: str):
    if isinstance(v, dict):
        return {k: substitute(x, names, f"{where}.{k}" if where else k) for k, x in v.items()}
    if isinstance(v, list):
        return [substitute(x, names, f"{where}[{i}]") for i, x in enumerate(v)]
    if isinstance(v, str):
        m = VAR_REF.fullmatch(v)
        if m:
            return evaluate(m[1], names, where)
        return VAR_REF.sub(lambda m: str(evaluate(m[1], names, where)), v)
    return v


def resolve_vars(theme: dict) -> dict:
    theme = dict(theme)
    names: dict = {}
    for k, v in theme.pop("vars", {}).items():
        if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", k):
            raise ThemeError(f"vars.{k}: a var name is letters, digits and _")
        v = substitute(v, names, f"vars.{k}")
        if type(v) not in (int, float):
            raise ThemeError(f"vars.{k}: a var is a number or a ${{...}} of the vars above")
        names[k] = v
    return substitute(theme, names, "")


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
    script = f"set -eu; mkdir -p /w && cd /w && tar -xf - && {{ {cmd} ; }} >/w/.stdout || {{ cat /w/.stdout >&2; exit 1; }}; tar -cf - .stdout {' '.join(outputs)}"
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

def gradient(w: int, h: int, top, bottom) -> Image.Image:
    col = Image.new("RGB", (1, h))
    for y in range(h):
        t = y / (h - 1) if h > 1 else 0
        col.putpixel((0, y), tuple(int(a + (b - a) * t) for a, b in zip(top, bottom)))
    return col.resize((w, h))


# The screen a theme is built for ([panel.device]); the defaults are arc's
# HONGTAI 6.67" panel. The player finds the screen by its USB id and the size
# it reports, and shows the landscape (framebuffer height x width) rotated.
DEVICE_DEFAULTS = {"port": "hongtai-cdc", "usb": "33c3:7792", "reports": [2400, 1080],
                   "framebuffer": [1080, 2400], "rotation": 90, "pixels": "jpeg"}
# what a frame is (arc-panel's PX_*): JPEG in the length and checksum envelope, or the
# bare framebuffer as RGB565 (the 428x142 strip: little-endian, seen on arc)
PIXELS = ["jpeg", "rgb565be", "rgb565le"]


def panel_device(panel: dict) -> dict:
    d = {**DEVICE_DEFAULTS, **panel.get("device", {})}
    unknown = set(d) - set(DEVICE_DEFAULTS)
    if unknown:
        raise ThemeError(f"[panel.device]: unknown keys {sorted(unknown)}")
    if d["port"] not in DISPLAY_PORTS:
        raise ThemeError(f"[panel.device] port {d['port']!r}: the player has {DISPLAY_PORTS}")
    if not (isinstance(d["usb"], str) and re.fullmatch(r"[0-9a-f]{4}:[0-9a-f]{4}", d["usb"])):
        raise ThemeError(f"[panel.device] usb {d['usb']!r}: want vendor:product, four lowercase hex digits each")
    rw, rh = d["reports"]
    if not all(isinstance(v, int) and 0 < v < 65536 for v in (rw, rh)):
        raise ThemeError(f"[panel.device] reports {d['reports']}: two sizes 1..65535")
    fw, fh = d["framebuffer"]
    if not all(isinstance(v, int) and 0 < v <= FB_MAX for v in (fw, fh)):
        raise ThemeError(f"[panel.device] framebuffer {d['framebuffer']}: width and height 1..{FB_MAX}")
    if d["rotation"] not in (90, 270):
        raise ThemeError(f"[panel.device] rotation {d['rotation']!r}: 90 or 270")
    if d["pixels"] not in PIXELS:
        raise ThemeError(f"[panel.device] pixels {d['pixels']!r}: one of {PIXELS}")
    if d["pixels"] != "jpeg" and fw * fh * 2 > MAX_FRAME:
        raise ThemeError(f"[panel.device] framebuffer {d['framebuffer']} as {d['pixels']}: {fw * fh * 2} B a frame, over {MAX_FRAME}")
    vid, pid = (int(x, 16) for x in d["usb"].split(":"))
    d["record"] = struct.pack("<BBHHHHHHH", DISPLAY_PORTS.index(d["port"]), PIXELS.index(d["pixels"]), d["rotation"],
                              vid, pid, rw, rh, fw, fh)
    d["landscape"] = (fh, fw)
    return d


def fonts_of(panel: dict, base: Path) -> dict[str, ImageFont.FreeTypeFont]:
    fdir = base / panel.get("font_dir", ".")
    out = {}
    for name, spec in panel.get("fonts", {}).items():
        p = fdir / spec["file"]
        if not p.exists():
            raise ThemeError(f"font {name}: {p} not found")
        out[name] = ImageFont.truetype(str(used(p)), spec["size"])
        if "weight" in spec:  # a variable font's weight axis, e.g. weight = 600
            axes = out[name].get_variation_axes()
            if not any(a["name"] == b"Weight" for a in axes):
                raise ThemeError(f"font {name}: {p.name} has no weight axis")
            out[name].set_variation_by_axes([spec["weight"] if a["name"] == b"Weight" else a["default"] for a in axes])
        # tabular = true: every digit gets the widest digit's advance, so changing values don't shift
        out[name].tabular = bool(spec.get("tabular", False))
        # angle: the text turned that many degrees counterclockwise about its anchor (glyphs and baseline)
        angle = spec.get("angle", 0)
        if not isinstance(angle, (int, float)) or isinstance(angle, bool) or not -180 <= angle <= 180:
            raise ThemeError(f"font {name}: angle is a number of degrees, -180..180")
        out[name].angle = angle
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


def is_label(fmt: str) -> bool:
    """A format with no conversion (only text and %%): a label, printed as it is."""
    return "%" not in fmt.replace("%%", "")


def printf_charset(fmt: str) -> str:
    lit = fmt.replace("%%", "%")
    if is_label(fmt):
        return lit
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


def ring_map(radius: int, width: int, start: float = 135, sweep: float = 270) -> bytes:
    """Per pixel of the (2 radius + 1)^2 box, the smallest value (1..100) whose arc covers it,
    255 for none: the arc runs from `start` degrees (clockwise from 3 o'clock) over `sweep`."""
    size = 2 * radius + 1
    best = Image.new("L", (size, size), 255)
    for p in range(1, 101):
        m = Image.new("L", (size, size), 0)
        a0, a1 = sorted((start, start + sweep * p / 100))  # PIL draws clockwise: a negative sweep from its end
        ImageDraw.Draw(m).arc((0, 0, 2 * radius, 2 * radius), a0, a1, fill=255, width=width)
        best = ImageChops.darker(best, m.point(lambda v, p=p: p if v else 255))
    return best.tobytes()


def alpha_rle(a: bytes, w: int, h: int) -> bytes:
    """Run-length alpha, one row at a time (runs never cross a row):
    0x00-0x3F: t+1 zeros, 0x40-0x7F: t-0x3F times 255, 0x80-0xFF: t-0x7F literal bytes follow."""
    out = bytearray()
    for y in range(h):
        row = a[y * w:(y + 1) * w]
        x = 0
        while x < w:
            v = row[x]
            if v in (0, 255):
                n = 1
                while x + n < w and row[x + n] == v and n < 64:
                    n += 1
                out.append((0x00 if v == 0 else 0x40) + n - 1)
                x += n
            else:
                n = 1
                while x + n < w and row[x + n] not in (0, 255) and n < 128:
                    n += 1
                out.append(0x80 + n - 1)
                out += row[x:x + n]
                x += n
    return bytes(out)


def alpha_unrle(r: bytes, w: int, h: int) -> bytes:
    out, i = bytearray(), 0
    while i < len(r):
        t = r[i]
        i += 1
        if t < 0x80:
            out += bytes([0 if t < 0x40 else 255]) * ((t & 0x3F) + 1)
        else:
            out += r[i:i + t - 0x7F]
            i += t - 0x7F
    return bytes(out)


def ring_unspans(r: bytes, side: int) -> bytes:
    out, i = bytearray(b"\xff" * side * side), 0
    for y in range(side):
        ns, i = r[i], i + 1
        for _ in range(ns):
            x, n = struct.unpack_from("<HH", r, i)
            out[y * side + x:y * side + x + n] = r[i + 4:i + 4 + n]
            i += 4 + n
    return bytes(out)


def ring_spans(m: bytes, side: int) -> bytes:
    """Per row: a span count, then each span of drawable pixels (threshold 1..100) as x, n, n thresholds."""
    out = bytearray()
    for y in range(side):
        row = m[y * side:(y + 1) * side]
        spans, x = [], 0
        while x < side:
            if row[x] == 255:
                x += 1
                continue
            s = x
            while x < side and row[x] != 255:
                x += 1
            spans.append((s, row[s:x]))
        if len(spans) > 255:
            raise ThemeError("ring row has too many spans")
        out.append(len(spans))
        for s, t in spans:
            out += struct.pack("<HH", s, len(t)) + t
    return bytes(out)


def turn_q14(angle: float) -> tuple[int, int]:
    a = math.radians(angle)
    return round(math.cos(a) * 16384), round(math.sin(a) * 16384)


def turned_glyph(mask: Image.Image, x0: int, y0: int, angle: float) -> tuple:
    """A glyph's alpha (top-left at x0, y0 from its origin) turned `angle` degrees
    counterclockwise about the origin: the new alpha cropped to its ink, and its offset."""
    c = 2 + max(abs(x0), abs(y0), abs(x0 + mask.width), abs(y0 + mask.height))
    big = Image.new("L", (2 * c, 2 * c), 0)
    big.paste(mask, (c + x0, c + y0))
    big = big.rotate(angle, resample=Image.Resampling.BICUBIC, center=(c, c))
    box = big.getbbox()
    if not box:
        return Image.new("L", (1, 1), 0), 0, 0
    return big.crop(box), box[0] - c, box[1] - c


def turned_text(img: Image.Image, at, text: str, font, fill, anchor: str) -> None:
    """A static text in a turned font: drawn upright about its anchor, turned, laid over img."""
    x0, y0, x1, y1 = font.getbbox(text, anchor=anchor)
    c = 2 + max(abs(x0), abs(y0), abs(x1), abs(y1))
    m = Image.new("L", (2 * c, 2 * c), 0)
    ImageDraw.Draw(m).text((c, c), text, font=font, fill=255, anchor=anchor)
    m = m.rotate(font.angle, resample=Image.Resampling.BICUBIC, center=(c, c))
    img.paste(Image.new("RGB", m.size, fill), (at[0] - c, at[1] - c), m)


def glyph_blob(used: dict[int, tuple[ImageFont.FreeTypeFont, str]]) -> bytes:
    out = bytearray(b"WGLY")
    out += struct.pack("<B", len(used))
    for fid, (font, chars) in sorted(used.items()):
        ascent, descent = font.getmetrics()
        angle = getattr(font, "angle", 0)
        out += struct.pack("<BhhH", fid | (0x80 if angle else 0), ascent, descent, len(chars))
        if angle:  # a turned font: cos and sin in Q14, then glyphs turned about their origin
            out += struct.pack("<hh", *turn_q14(angle))
        tab = max(round(font.getlength(d)) for d in "0123456789") if getattr(font, "tabular", False) else 0
        for ch in chars:
            adv = round(font.getlength(ch))
            x0, y0, x1, y1 = font.getbbox(ch, anchor="ls")
            w, h = max(0, x1 - x0), max(0, y1 - y0)
            mask = Image.new("L", (max(1, w), max(1, h)), 0)
            if w and h:
                ImageDraw.Draw(mask).text((-x0, -y0), ch, font=font, fill=255, anchor="ls")
            if tab and ch.isdigit():  # centre the digit in the tabular cell
                adv, x0 = tab, x0 + (tab - adv) // 2
            if angle and w and h:
                mask, x0, y0 = turned_glyph(mask, x0, y0, angle)
                w, h = mask.size
            alpha = mask.tobytes()[: w * h]
            rle = alpha_rle(alpha, w, h)
            if alpha_unrle(rle, w, h) != alpha:
                raise ThemeError(f"glyph {ch!r}: run-length round trip differs")
            out += struct.pack("<IhhhHHI", ord(ch), adv, x0, y0, w, h, len(rle)) + rle
    return bytes(out)


def source_path_error(path) -> str | None:
    """Why a metric source path is refused, or None. The player applies the same
    rule at load (panel/arc-panel.c, source_path_ok)."""
    if not isinstance(path, str) or not path:
        return "is empty"
    if len(path.encode()) > 127:
        return "is longer than 127 bytes"
    if not all(0x21 <= ord(c) <= 0x7E for c in path):
        return "has a space, control or non-ASCII character"
    if not path.startswith("/") or path == "/":
        return "is not an absolute file path"
    if any(part in ("", ".", "..") for part in path[1:].split("/")):
        return "has an empty, '.' or '..' component"
    return None


def metric_sources(panel: dict) -> list[tuple[str, bytes]]:
    """[panel.sources.NAME]: a number read from a file, for widgets that name it.
    path (absolute), key (read after its first occurrence; default: the start),
    field (skip that many numbers first; default 0), scale and offset (value =
    number * scale + offset), rate (true: change per second of a counter),
    range = [lo, hi] (values are clamped to it; the size check uses it)."""
    out = []
    for name, src in panel.get("sources", {}).items():
        where = f"source {name!r}"
        if not re.fullmatch(r"[a-z][a-z0-9_]{0,15}", name):
            raise ThemeError(f"{where}: a name is a lowercase letter then up to 15 of a-z, 0-9, _")
        if name in METRICS:
            raise ThemeError(f"{where}: {name!r} is a built-in metric")
        unknown = set(src) - {"path", "key", "field", "scale", "offset", "rate", "range"}
        if unknown:
            raise ThemeError(f"{where}: unknown keys {sorted(unknown)}")
        why = source_path_error(src.get("path"))
        if why:
            raise ThemeError(f"{where}: path {src.get('path')!r} {why}")
        key = src.get("key", "")
        if not isinstance(key, str) or len(key.encode()) > 31 or not all(0x20 <= ord(c) <= 0x7E for c in key):
            raise ThemeError(f"{where}: key must be printable ASCII, at most 31 bytes")
        field = src.get("field", 0)
        if not isinstance(field, int) or isinstance(field, bool) or not 0 <= field <= 255:
            raise ThemeError(f"{where}: field must be an integer 0..255")
        rate = src.get("rate", False)
        if not isinstance(rate, bool):
            raise ThemeError(f"{where}: rate must be true or false")
        nums = []
        for k, default in (("scale", 1.0), ("offset", 0.0)):
            v = src.get(k, default)
            if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v):
                raise ThemeError(f"{where}: {k} must be a finite number")
            nums.append(float(v))
        rng = src.get("range")
        if (not isinstance(rng, list) or len(rng) != 2 or any(isinstance(v, bool) or not isinstance(v, (int, float)) for v in rng)
                or not all(math.isfinite(v) for v in rng) or not rng[0] < rng[1]):
            raise ThemeError(f"{where}: range must be [lo, hi] with lo < hi (the values the widget can show)")
        rec = (fixed(src["path"], 128) + fixed(key, 32) + struct.pack("<BBH", field, int(rate), 0)
               + struct.pack("<4d", *nums, float(rng[0]), float(rng[1])))
        out.append((name, rec))
    if len(out) > MAX_SOURCES:
        raise ThemeError(f"at most {MAX_SOURCES} metric sources")
    return out


GRAPH_KEYS = {"region", "kind", "metric", "at", "size", "window", "period", "scale", "lo", "floor", "line", "fill",
              "fill_alpha", "line_width", "grid", "second"}


def num(v, where: str, what: str) -> float:
    if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v):
        raise ThemeError(f"{where}: {what} must be a finite number")
    return float(v)


def graph_spec(w: dict, wi: int, metric_names: list, domains: dict, region_w: int, lh: int) -> dict:
    """A history graph: the widget's box, its scale and series, checked; the
    record arc-panel reads (GRAPH_REC) is made from it once the index is known."""
    where = f"widget {wi} (graph)"
    unknown = set(w) - GRAPH_KEYS
    if unknown:
        raise ThemeError(f"{where}: unknown keys {sorted(unknown)}")
    X, Y = w["at"]
    W, H = w["size"]
    if not all(isinstance(v, int) and not isinstance(v, bool) for v in (X, Y, W, H)) or X < 0 or Y < 0 or W < 2 or H < 2 \
            or X + W > region_w or Y + H > lh:
        raise ThemeError(f"{where}: at {w['at']} size {w['size']} must lie inside the region ({region_w}x{lh})")
    period = w.get("period", 1)
    window = w.get("window")
    if not all(isinstance(v, int) and not isinstance(v, bool) for v in (period, window)) or not 1 <= period <= 3600 or window % period:
        raise ThemeError(f"{where}: window (seconds shown) and period (seconds per sample, 1..3600) are integers, "
                         f"and the window a whole number of periods")
    n = window // period
    if not 2 <= n <= W:
        raise ThemeError(f"{where}: window / period = {n} samples; a graph shows 2..its width ({W}) samples")
    lw = num(w.get("line_width", 2), where, "line_width")
    if lw * 4 != int(lw * 4) or not 0.25 <= lw <= min(16, H / 2):
        raise ThemeError(f"{where}: line_width is 0.25..16 px in steps of 0.25, at most half the height")
    series = [{"metric": w["metric"], "line": w.get("line"), "fill": w.get("fill"), "fill_alpha": w.get("fill_alpha", 0.18)}]
    if "second" in w:
        sec = w["second"]
        if not isinstance(sec, dict) or set(sec) - {"metric", "line", "fill", "fill_alpha"}:
            raise ThemeError(f"{where}: second = {{ metric, line, fill, fill_alpha }}")
        series.append({"metric": sec.get("metric"), "line": sec.get("line"), "fill": sec.get("fill", sec.get("line")),
                       "fill_alpha": sec.get("fill_alpha", series[0]["fill_alpha"])})
    for k, s in enumerate(series):
        if s["metric"] not in metric_names or s["metric"] in ("clock", "date"):
            raise ThemeError(f"{where}: series {k + 1} metric {s['metric']!r}: a number (built-ins or a [panel.sources] name)")
        if not isinstance(s["line"], str):
            raise ThemeError(f"{where}: series {k + 1} needs a line colour")
        s["line"] = colour(s["line"])
        s["fill"] = colour(s["fill"] if isinstance(s["fill"], str) else "#" + "".join(f"{c:02x}" for c in s["line"]))
        a = num(s["fill_alpha"], where, "fill_alpha")
        if not 0 <= a <= 1:
            raise ThemeError(f"{where}: fill_alpha is 0..1 (0: no fill)")
        s["alpha"] = round(a * 255)
    scale = w.get("scale")
    if scale == "auto":
        lo, top = num(w.get("lo", 0), where, "lo"), num(w.get("floor"), where, "floor (the auto scale's smallest top)")
        if not lo < top:
            raise ThemeError(f"{where}: an auto scale needs lo < floor")
        for s in series:  # a sample is kept up to 2^19 floors (arc-panel g_enc)
            hi = domains[s["metric"]][1]
            if (hi - lo) / (top - lo) >= 2 ** 19:
                raise ThemeError(f"{where}: {s['metric']} reaches {hi:g}, 2^19 times the floor above lo or more; raise the floor")
        auto = 1
    elif isinstance(scale, list) and len(scale) == 2:
        lo, top = (num(v, where, "scale") for v in scale)
        if not lo < top:
            raise ThemeError(f"{where}: scale = [lo, hi] with lo < hi")
        if "lo" in w or "floor" in w:
            raise ThemeError(f"{where}: lo and floor are for scale = \"auto\"")
        auto = 0
    else:
        raise ThemeError(f"{where}: scale is [lo, hi] (fixed) or \"auto\" (with floor, and lo, default 0)")
    grid = w.get("grid")
    if grid is not None:
        if not isinstance(grid, dict) or set(grid) - {"count", "color", "width"} or not isinstance(grid.get("count"), int) \
                or not 2 <= grid["count"] <= H or not isinstance(grid.get("color"), str):
            raise ThemeError(f"{where}: grid = {{ count = 2..height (lines from top to bottom), color, width? }}")
        grid = {"count": grid["count"], "color": colour(grid["color"]), "width": grid.get("width", 1)}
    return {"at": (X, Y), "size": (W, H), "n": n, "period": period, "lw4": int(lw * 4), "auto": auto, "lo": lo, "hi": top,
            "series": series, "grid": grid, "metric2": series[1]["metric"] if len(series) > 1 else None}


def graph_record(g: dict, wi: int, metric_names: list) -> bytes:
    s1 = g["series"][0]
    s2 = g["series"][1] if len(g["series"]) > 1 else {"line": (0, 0, 0), "fill": (0, 0, 0), "alpha": 0}
    m2 = metric_names.index(g["metric2"]) if g["metric2"] else 0xFF
    rec = struct.pack("<BBBB3B3B2BHHdd", wi, m2, g["lw4"], g["auto"], *s2["line"], *s2["fill"], s1["alpha"], s2["alpha"],
                      g["n"], g["period"], g["lo"], g["hi"])
    assert len(rec) == 32
    return rec


def sprite_id(w: dict, key: str, wi: int, base: Path, sprites: list, sprite_ids: dict) -> int:
    """The index in sprites.bin of the image w[key] (RGBA, at most SPRITE_MAX square); one file is stored once."""
    path = used(base / w[key]).resolve()
    if path not in sprite_ids:
        with Image.open(path) as im:
            im = im.convert("RGBA")
        if not (1 <= im.width <= SPRITE_MAX and 1 <= im.height <= SPRITE_MAX):
            raise ThemeError(f"widget {wi}: {w[key]} is {im.width}x{im.height}, at most {SPRITE_MAX}x{SPRITE_MAX}")
        if len(sprites) >= MAX_SPRITES:
            raise ThemeError(f"at most {MAX_SPRITES} images (marks and heads)")
        sprite_ids[path] = len(sprites)
        sprites.append(im)
    return sprite_ids[path]


def ring_geo(w: dict, wi: int) -> tuple:
    """A ring's arc: (radius, width, start, sweep). start: degrees clockwise from 3 o'clock
    (default 135, the gauge's lower left); sweep: degrees it covers at 100 (default 270)."""
    start, sweep = w.get("start", 135), w.get("sweep", 270)
    for k, v in (("start", start), ("sweep", sweep)):
        if not isinstance(v, (int, float)) or isinstance(v, bool) or not -360 <= v <= 360:
            raise ThemeError(f"widget {wi}: ring {k} is a number of degrees, -360..360")
    if sweep == 0:
        raise ThemeError(f"widget {wi}: ring sweep is not 0")
    return (w["radius"], w["width"], start, sweep)


def ring_head(w: dict, wi: int, geo: tuple, base: Path, sprites: list, sprite_ids: dict, rw: int, lh: int) -> tuple:
    """A ring's head: image `head` centred on the arc's centre line at the value's angle,
    start + sweep * pct / 100, for pct 0..100 (integer centres, rounded half up)."""
    spr = sprite_id(w, "head", wi, base, sprites, sprite_ids)
    sw, sh = sprites[spr].size
    rad, width, start, sweep = geo
    cx, cy = w["center"]
    rc = rad - width / 2  # PIL draws an arc of width w inwards from the radius
    cs = []
    for pct in range(101):
        a = math.radians(start + sweep * pct / 100)
        x, y = math.floor(cx + rc * math.cos(a) + 0.5), math.floor(cy + rc * math.sin(a) + 0.5)
        if x - sw // 2 < 0 or y - sh // 2 < 0 or x - sw // 2 + sw > rw or y - sh // 2 + sh > lh:
            raise ThemeError(f"widget {wi}: the ring's head ({sw}x{sh}) leaves the region at {pct}")
        cs.append((x, y))
    return (wi, spr, cs)


def marks_spec(w: dict, wi: int, base: Path, sprites: list, sprite_ids: dict) -> tuple:
    """A bar with style = "marks": sprite `mark` every `pitch` px along the box for the part
    the value has not reached, `last` in the final place, `head` at the value, `reached`
    (optional) at the places it has reached; every second place moved `stagger` px down
    (arc-panel's marks_geom). Images are RGBA, each within the box; one file is stored once."""
    unknown = set(w) - {"region", "kind", "metric", "at", "size", "style", "mark", "last", "head", "pitch", "track",
                        "reached", "stagger", "id"}
    if unknown:
        raise ThemeError(f"widget {wi}: a bar with style \"marks\" takes no {sorted(unknown)}")
    pitch = w.get("pitch")
    if not isinstance(pitch, int) or isinstance(pitch, bool) or not 1 <= pitch <= 0xFFFF:
        raise ThemeError(f"widget {wi}: pitch, an integer number of pixels from one mark to the next, is required")
    stagger = w.get("stagger", 0)
    if not isinstance(stagger, int) or isinstance(stagger, bool) or not -127 <= stagger <= 127:
        raise ThemeError(f"widget {wi}: stagger, every second place moved down that many px, is an integer -127..127")
    W, H = w["size"]
    ids = []
    for key in ("mark", "last", "head", "reached"):
        if key not in w:
            if key == "mark":
                raise ThemeError(f"widget {wi}: a bar with style \"marks\" needs mark (an image)")
            ids.append(0xFF)
            continue
        sid = sprite_id(w, key, wi, base, sprites, sprite_ids)
        im = sprites[sid]
        tall = im.height + (0 if key == "head" else abs(stagger))  # places move by the stagger
        if im.width > W or tall > H:
            raise ThemeError(f"widget {wi}: {key} {w[key]} ({im.width}x{im.height}, stagger {stagger}) does not fit the bar's {W}x{H}")
        ids.append(sid)
    return (*ids[:3], pitch, ids[3], stagger)


def sprite_blob(sprites: list) -> bytes:
    out = bytearray(b"ARCI") + struct.pack("<B", len(sprites))
    for im in sprites:
        out += struct.pack("<HH", im.width, im.height) + im.tobytes()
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
        req = urllib.request.Request(url, headers={"User-Agent": "arctl-build/1"})
        with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
            part = Path(tmp) / "download"
            h = hashlib.sha256()
            with urllib.request.urlopen(req) as r, open(part, "wb") as f:
                while chunk := r.read(1 << 20):
                    h.update(chunk)
                    f.write(chunk)
            if h.hexdigest() != want:
                raise ThemeError(f"{url}: sha256 {h.hexdigest()} is not {want}")
            part.replace(dest)
    return dest


def bake_video(region: dict, idx: int, fps: int, quality: int, base: Path, cache: Path, dev: dict, fb_row: int) -> Path:
    spec = region["source"]
    src = fetch(spec, cache) if isinstance(spec, dict) else used(base / spec).resolve()
    if not src.exists():
        raise ThemeError(f"video {src} not found")
    w, x = region["width"], region["x"]
    with src.open("rb") as f:
        digest = hashlib.file_digest(f, "sha256").hexdigest()
    key = json.dumps([digest, region["start"], region["duration"], region["filter"],
                      region.get("intermediate_q", 4), fps, quality, x, w, dev["landscape"], dev["rotation"],
                      hashlib.sha256((BIN / "arc-bake").read_bytes()).hexdigest()]).encode()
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
        if not names:
            raise ThemeError(f"region {idx}: no frames from {src} at start {region['start']}")
        lh = dev["landscape"][1]
        with Image.open(frames / names[0]) as im:
            if im.size != (w, lh):
                raise ThemeError(f"region {idx}: filter gives {im.size}, need {(w, lh)}")
        info = docker(f"./arc-bake strips.bin --start-row {fb_row // 16} --rotation {dev['rotation']} --quality {quality} frames/*.jpg",
                      {"arc-bake": BIN / "arc-bake", "frames": frames}, ["strips.bin"], Path(tmp) / "o")
        shutil.move(Path(tmp) / "o" / "strips.bin", out)
        (cache / f"strips-{h}.json").write_text(info)
    return out


def build_panel(theme: dict, base: Path, dest: Path, cache: Path) -> dict:
    panel = theme["panel"]
    dev = panel_device(panel)
    lw, lh = dev["landscape"]
    if list(panel.get("size", [lw, lh])) != [lw, lh]:
        raise ThemeError(f"panel size {panel['size']} is not the device's landscape {[lw, lh]} (framebuffer height x width)")
    fps, quality, brightness = panel.get("fps", 12), panel.get("quality", 85), panel.get("brightness", 70)
    F = fonts_of(panel, base)
    regions = panel["regions"]
    x = 0
    fb_rows = []
    for i, r in enumerate(regions):
        w = r["width"]
        # at 270 degrees the framebuffer runs the landscape backwards
        fb_row = lw - r["x"] - w if dev["rotation"] == 270 else r["x"]
        if r["x"] != x or w <= 0 or fb_row % 16 or (w % 16 and fb_row + w != lw):
            raise ThemeError(f"region {i}: regions must tile the width left to right, each starting on a 16-row "
                             f"framebuffer boundary; only the one at the framebuffer's end may have a width off 16")
        fb_rows.append(fb_row)
        x += w
    if x != lw:
        raise ThemeError(f"regions cover {x}px of {lw}")

    sources = metric_sources(panel)
    metric_names = METRICS + [n for n, _ in sources]
    widgets = panel.get("widgets", [])
    font_ids: dict[str, int] = {}
    charsets: dict[int, list] = {}
    rings: list[tuple[int, int]] = []
    records = []
    graphs: list[tuple[int, dict]] = []  # (widget index, spec)
    marks: list[bytes] = []  # bars drawn as marks: their records, and the sprites they name
    heads: list[tuple[int, int, list]] = []  # rings with a head: (widget, sprite, centres at 0..100)
    follows: list[tuple[int, str]] = []  # texts that follow a ring's head: (widget, the ring's id)
    sprites: list = []
    sprite_ids: dict = {}
    domains = {**DOMAIN, **{n: tuple(struct.unpack_from("<4d", rec, 128 + 32 + 4)[2:]) for n, rec in sources}}
    for wi, w in enumerate(widgets):
        ri = w["region"]
        if regions[ri]["kind"] != "stats":
            raise ThemeError(f"widget {wi}: region {ri} is not a stats region")
        metric = w["metric"]
        if metric not in metric_names:
            raise ThemeError(f"widget {wi}: unknown metric {metric!r} (built-ins {METRICS}, or a [panel.sources] name)")
        a = b = (0, 0, 0)
        lo = hi = 0
        fmt, missing, ref, ha, va, X, Y, W, H = "", "--", 0, 0, 0, 0, 0, 0, 0
        if w["kind"] == "text":
            fname = w["font"]
            if fname not in F:
                raise ThemeError(f"widget {wi}: unknown font {fname!r}")
            ref = font_ids.setdefault(fname, len(font_ids))
            fmt = w["format"]
            missing = w.get("missing", fmt.replace("%%", "%") if is_label(fmt) else "--")
            chars = strftime_charset(fmt) if metric in ("clock", "date") else printf_charset(fmt)
            chars += missing
            charsets.setdefault(ref, [F[fname], set()])[1].update(chars)
            anchor = w.get("anchor", "la")
            ha, va = HALIGN[anchor[0]], VALIGN[anchor[1]]
            X, Y = w["at"]
            a = colour(w["color"])
            kind = 0
            if "travel" in w:  # W, H: the anchor's move at 100 % (arc-panel's text travel)
                t = w["travel"]
                if (not isinstance(t, list) or len(t) != 2
                        or not all(isinstance(v, int) and not isinstance(v, bool) for v in t)
                        or not (abs(t[0]) <= lw and abs(t[1]) <= lh)):
                    raise ThemeError(f"widget {wi}: travel is [dx, dy], integers, |dx| <= {lw} and |dy| <= {lh}")
                if metric in ("clock", "date"):
                    raise ThemeError(f"widget {wi}: a clock or date text does not travel")
                if "follow" in w:
                    raise ThemeError(f"widget {wi}: a text that follows a ring's head does not travel")
                W, H = t
            if "follow" in w:  # at: an offset from the head of the ring it follows (resolved below)
                follows.append((wi, w["follow"]))
        elif w["kind"] == "bar" and w.get("style", "fill") == "marks":
            if w.get("direction", "right") != "right":
                raise ThemeError(f"widget {wi}: a bar with style \"marks\" runs to the right only")
            mark, last, head, pitch, reached, stagger = marks_spec({k: v for k, v in w.items() if k != "direction"}, wi, base, sprites, sprite_ids)
            marks.append(struct.pack("<BBBBHBb", wi, mark, last, head, pitch, 0 if reached == 0xFF else reached + 1, stagger))
            X, Y = w["at"]
            W, H = w["size"]
            kind = 2
        elif w["kind"] in ("ring", "bar"):
            if w["kind"] == "bar" and w.get("style", "fill") != "fill":
                raise ThemeError(f"widget {wi}: bar style {w['style']!r} is \"fill\" or \"marks\"")
            a, b = (colour(c) for c in w["colors"])
            lo, hi = w.get("ramp", [0, 100])
            if w["kind"] == "ring":
                geo = ring_geo(w, wi)
                if geo not in rings:
                    rings.append(geo)
                ref = rings.index(geo)
                X, Y = w["center"]
                kind = 1
                if "head" in w:
                    heads.append(ring_head(w, wi, geo, base, sprites, sprite_ids, regions[ri]["width"], lh))
            else:
                X, Y = w["at"]
                W, H = w["size"]
                kind = 2
                direction = w.get("direction", "right")
                if direction not in ("right", "up"):
                    raise ThemeError(f"widget {wi}: bar direction {direction!r} is \"right\" or \"up\"")
                va = 1 if direction == "up" else 0  # arc-panel's BAR_UP, in the record's valign byte
        elif w["kind"] == "graph":
            g = graph_spec(w, wi, metric_names, domains, regions[ri]["width"], lh)
            ref, kind, missing = len(graphs), 3, ""
            (X, Y), (W, H) = g["at"], g["size"]
            a, b = g["series"][0]["line"], g["series"][0]["fill"]
            graphs.append((wi, g))
            if len(graphs) > MAX_GRAPHS:
                raise ThemeError(f"at most {MAX_GRAPHS} graphs")
        else:
            raise ThemeError(f"widget {wi}: unknown kind {w['kind']!r}")
        records.append([kind, ri, metric_names.index(metric), ref, ha, va, X, Y, W, H, *a, *b, lo, hi, fmt, missing])
    ids = {}
    for wi, w in enumerate(widgets):
        if "id" in w:
            if not isinstance(w["id"], str) or w["id"] in ids:
                raise ThemeError(f"widget {wi}: id {w.get('id')!r} is not a unique string")
            ids[w["id"]] = wi
    for wi, target in follows:  # a text that follows a ring's head: its record's hi is that widget + 1
        t = ids.get(target)
        if t is None or widgets[t]["kind"] != "ring" or "head" not in widgets[t] or widgets[t]["region"] != widgets[wi]["region"]:
            raise ThemeError(f"widget {wi}: follow {target!r} names no ring with a head in its region (give the ring id = {target!r})")
        records[wi][17] = t + 1
    records = [struct.pack("<6B4h3B3B2h", *r[:18]) + fixed(r[18], 32) + fixed(r[19], 8) for r in records]

    glyph_sets = {}
    for fid, (font, chars) in charsets.items():
        chars = "".join(sorted(chars))
        bad = [c for c in chars if missing_glyph(font, c)]
        if bad:
            raise ThemeError(f"font id {fid} lacks glyphs for {bad!r}")
        glyph_sets[fid] = (font, chars)

    dest.mkdir(parents=True)
    region_recs = []
    for i, r in enumerate(regions):
        if r["kind"] == "video" and dev["pixels"] != "jpeg":
            raise ThemeError(f"region {i}: a {dev['pixels']} screen takes stats regions only (no video)")
        if r["kind"] == "video":
            strips = bake_video(r, i, fps, quality, base, cache, dev, fb_rows[i])
            name = f"strips{i}.bin"
            shutil.copyfile(strips, dest / name)
            kind = 0
        elif r["kind"] == "stats":
            img = gradient(r["width"], lh, *(colour(c) for c in r["gradient"]))
            d = ImageDraw.Draw(img)
            for s in panel.get("static", []):
                if s["region"] != i:
                    continue
                if s["kind"] == "text":
                    bad = sorted({c for c in s["text"] if missing_glyph(F[s["font"]], c)})
                    if bad:
                        raise ThemeError(f"static text {s['text']!r}: font {s['font']!r} lacks glyphs for {bad!r}")
                    if getattr(F[s["font"]], "angle", 0):
                        turned_text(img, tuple(s["at"]), s["text"], F[s["font"]], colour(s["color"]), s.get("anchor", "la"))
                        d = ImageDraw.Draw(img)
                    else:
                        d.text(tuple(s["at"]), s["text"], font=F[s["font"]], fill=colour(s["color"]), anchor=s.get("anchor", "la"))
                elif s["kind"] == "line":
                    d.line((*s["from"], *s["to"]), fill=colour(s["color"]), width=s.get("width", 1))
                elif s["kind"] == "rect":
                    (X, Y), (W, H) = s["at"], s["size"]
                    d.rounded_rectangle((X, Y, X + W - 1, Y + H - 1), radius=s.get("radius", 0), fill=colour(s["color"]))
                elif s["kind"] == "image":
                    with Image.open(used(base / s["file"])) as im:
                        img.paste(im.convert("RGB"), tuple(s["at"]))
                else:
                    raise ThemeError(f"unknown static kind {s['kind']!r}")
            # widget tracks above the static layer, so a track on a card shows
            for w in widgets:
                if w["region"] == i and w["kind"] == "ring" and "track" in w:
                    cx, cy, rad = *w["center"], w["radius"]
                    _, _, start, sweep = ring_geo(w, 0)
                    d.arc((cx - rad, cy - rad, cx + rad, cy + rad), *sorted((start, start + sweep)), fill=colour(w["track"]), width=w["width"])
                if w["region"] == i and w["kind"] == "bar" and "track" in w:
                    X, Y = w["at"]; W, H = w["size"]
                    d.rectangle((X, Y, X + W - 1, Y + H - 1), fill=colour(w["track"]))
            for gwi, g in graphs:  # a graph's grid: horizontal lines from its top to its bottom row
                if widgets[gwi]["region"] == i and g["grid"]:
                    (X, Y), (W, H), gr = g["at"], g["size"], g["grid"]
                    for k in range(gr["count"]):
                        yy = Y + round((H - 1) * k / (gr["count"] - 1))
                        d.line((X, yy, X + W - 1, yy), fill=gr["color"], width=gr["width"])
            name = f"bg{i}.rgb"
            # framebuffer orientation, so the player reads one 16-row band per pread: turned
            # 90 degrees cw (landscape x = framebuffer row), or 90 ccw at rotation 270
            turn = Image.Transpose.ROTATE_90 if dev["rotation"] == 270 else Image.Transpose.ROTATE_270
            (dest / name).write_bytes(img.transpose(turn).tobytes())
            kind = 1
        else:
            raise ThemeError(f"region {i}: unknown kind {r['kind']!r}")
        region_recs.append(struct.pack("<BBHH", kind, 0, r["x"], r["width"]) + fixed(name, 64))

    (dest / "glyphs.bin").write_bytes(glyph_blob(glyph_sets))
    if len(rings) > MAX_RINGS:
        raise ThemeError(f"at most {MAX_RINGS} ring geometries (radius, width, start, sweep)")
    ring_blob = bytearray(b"ARCR") + struct.pack("<B", len(rings))
    for rad, wid, start, sweep in rings:
        m = ring_map(rad, wid, start, sweep)
        spans = ring_spans(m, 2 * rad + 1)
        if ring_unspans(spans, 2 * rad + 1) != m:
            raise ThemeError(f"ring {rad}/{wid}: span round trip differs")
        ring_blob += struct.pack("<H", rad) + spans
    (dest / "rings.bin").write_bytes(bytes(ring_blob))
    head = (b"ARCP" + struct.pack("<HHBBBBHH", PANEL_VERSION, fps, brightness, quality, len(regions), len(records), lw, lh)
            + dev["record"])
    tail = (struct.pack("<B", len(sources)) + b"".join(rec for _, rec in sources)
            + struct.pack("<B", len(graphs)) + b"".join(graph_record(g, wi, metric_names) for wi, g in graphs))
    if marks or heads:  # only a bundle with sprites carries these sections and sprites.bin: others keep their bytes
        tail += struct.pack("<B", len(marks)) + b"".join(marks)
        if heads:
            tail += struct.pack("<B", len(heads)) + b"".join(
                struct.pack("<BBH", wi, spr, 0) + b"".join(struct.pack("<hh", *c) for c in cs) for wi, spr, cs in heads)
        (dest / "sprites.bin").write_bytes(sprite_blob(sprites))
    (dest / "panel.bin").write_bytes(head + b"".join(region_recs) + b"".join(records) + tail)
    return {"fps": fps, "brightness": brightness, "quality": quality, "regions": len(regions), "widgets": len(records),
            "fonts": {n: i for n, i in font_ids.items()}, "rings": rings,
            "sources": [n for n, _ in sources], "graphs": len(graphs),
            "device": {k: dev[k] for k in DEVICE_DEFAULTS}}


def strip_spec(theme: dict) -> dict | None:
    """The theme's second screen: [strip], the same shape as [panel], built by build_panel
    unchanged into <profile>/strip. None when the theme has none (or, after extends,
    `strip = false` drops an inherited one). Its [strip.device] is required (the default
    device is the 6.67" panel) and must not report the panel's size on the panel's USB id:
    each player finds its screen by that size, so the two would claim the same screen."""
    s = theme.get("strip", False)
    if s is False:
        return None
    if not isinstance(s, dict) or not s:
        raise ThemeError("[strip]: a table with the shape of [panel], or false")
    if not isinstance(s.get("device"), dict):
        raise ThemeError("[strip.device]: a strip names its screen (port, usb, reports, framebuffer, rotation)")
    strip = panel_device(s)
    if panel_off(theme):  # no panel player claims a screen, so none can be the strip's
        return s
    panel = panel_device(theme["panel"])
    if strip["usb"] == panel["usb"] and list(strip["reports"]) == list(panel["reports"]):
        raise ThemeError(f"[strip.device] reports {strip['reports']} on {strip['usb']}: the panel's screen; "
                         f"each player finds its screen by the size it reports")
    return s


def panel_off(theme: dict) -> bool:
    """[panel] kind = "off": the profile turns the panel off (no panel/ bundle; arc-panel, run with
    --optional, stops its screen and waits for the next profile). Its other keys are not read, so
    a child of a designed theme can switch its panel off. The only kind; a [panel] without one is designed."""
    k = theme["panel"].get("kind")
    if k is not None and k != "off":
        raise ThemeError(f"[panel] kind {k!r}: \"off\", or no kind for a designed panel")
    return k == "off"


def build_strip(theme: dict, base: Path, dest: Path, cache: Path, preview: Path) -> dict | None:
    """[strip] into dest, checked against the frame budget like the panel (preview: its --once frame)."""
    try:
        s = strip_spec(theme)
        if s is None:
            preview.unlink(missing_ok=True)
            return None
        return {**build_panel({"panel": s}, base, dest, cache), **check_panel(dest, preview)}
    except ThemeError as e:
        raise ThemeError(f"[strip]: {e}") from None


def check_panel(dest: Path, preview: Path) -> dict:
    files = {f"b/{p.name}": p for p in dest.iterdir()}
    files["arc-panel"] = BIN / "arc-panel"
    # the preview: live metrics, and graphs with a seeded history (the player starts them empty)
    preview.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=preview.parent) as tmp:
        out = docker("./arc-panel check b && ./arc-panel run --bundle b --once once.jpg --graphs 7",
                     files, ["once.jpg"], Path(tmp))
        raw = (Path(tmp) / "once.jpg").read_bytes()
    lines = [json.loads(l) for l in out.splitlines() if l.startswith("{")]
    head = (dest / "panel.bin").read_bytes()[:32]
    px, rot, fw, fh = head[17], *struct.unpack_from("<H", head, 18), *struct.unpack_from("<HH", head, 28)
    if px:  # a raw frame (RGB565) back to a landscape JPEG for the preview
        rgb = bytearray()
        for (v,) in struct.iter_unpack("<H" if PIXELS[px] == "rgb565le" else ">H", raw):
            rgb += bytes(((v >> 11) * 255 // 31, (v >> 5 & 63) * 255 // 63, (v & 31) * 255 // 31))
        im = Image.frombytes("RGB", (fw, fh), bytes(rgb)).transpose(Image.Transpose.ROTATE_270 if rot == 270 else Image.Transpose.ROTATE_90)
        im.save(preview, quality=90)
        lines[1]["bytes"] = len(raw)
    else:
        preview.write_bytes(raw)
    res = {**lines[0], "preview_bytes": lines[1]["bytes"]}
    if not res["ok"]:
        raise ThemeError(f"worst-case frame {res['worst_frame']} B exceeds {MAX_FRAME} B")
    return res


# ------------------------------------------------------------------- lights
#
# A baked effect is a stack of layers declared in the theme ([[lights.layers]],
# docs/lights.md). Every frame, each layer computes a field v per LED (its
# shape), its palette turns v into a colour and its blend lays that colour over
# the layers below. The stack is sampled at fps over loop_seconds into the ARCL
# table arc-lights plays. A theme may instead ship effect.py (opt-in, runs
# theme code on this machine). Both go through bake(), which refuses a loop
# that does not close.

PLAYER_LIMITS = {"zones": (1, 8), "leds": (1, 120)}  # what arc-lights loads; fps: 1..100 in steps of 0.01


def lights_rate(fps: float) -> tuple[int, int]:
    """The ARCL (version, rate) for fps: whole fps keep version 1 (rate = fps, so every existing
    table stays byte-identical); others take version 2, rate in hundredths of a frame per second."""
    return (1, int(fps)) if fps == int(fps) else (2, round(fps * 100))


BLENDS = ("over", "add", "multiply", "max")
COMMON_KEYS = {"kind", "palette", "blend", "amount"}
LAYER_KEYS = {
    "solid": set(),
    "gradient": {"axis", "period"},
    "wave": {"components", "cycles", "period", "phase_per_zone", "range"},
    "breath": {"period", "depth"},
    "glints": {"mean_interval", "duration", "seed"},
}
WAVE_KEYS = {"cycles", "period", "phase_per_zone"}
# per-kind defaults: a breath dims what is below by its field; a glint fades in and out
DEFAULTS = {"breath": {"palette": ["#ffffff"], "blend": "multiply", "amount": "field"}, "glints": {"amount": "field"}}


def snap(period: float, loop: float) -> float:
    """The period nearest `period` with a whole number of cycles per loop, sign kept; 0 stays 0 (still)."""
    if period == 0:
        return 0.0
    k = max(1, round(loop / abs(period)))
    return math.copysign(loop / k, period)


def number(spec: dict, key: str, where: str, default=None) -> float:
    v = spec.get(key, default)
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        raise ThemeError(f"{where}: {key} must be a number" + ("" if key in spec else " (missing)"))
    return v


class Palette:
    """Colour stops over v: ["#a", "#b", ...] evenly spaced over 0..1, or [[position, "#a"], ...].

    Between two stops the colour is a + (b - a) * f with f = (v - pa) * (1 / (pb - pa)); below the
    first stop and above the last the end colours hold. A cyclic palette returns to its first colour
    at v = 1 (a scrolling gradient), so it has no seam.
    """

    def __init__(self, spec, where: str, cyclic: bool = False):
        if not isinstance(spec, list) or not spec:
            raise ThemeError(f"{where}: palette needs at least one colour")
        if all(isinstance(s, str) for s in spec):
            cols = [colour(s) for s in spec]
            n = len(cols)
            pos = [i / n for i in range(n)] if cyclic else [i / (n - 1) for i in range(n)] if n > 1 else [0.0]
        elif all(isinstance(s, list) and len(s) == 2 and isinstance(s[1], str) for s in spec):
            pos = [number({"position": p}, "position", where) for p, _ in spec]
            cols = [colour(c) for _, c in spec]
            if any(b < a for a, b in zip(pos, pos[1:])) or pos[0] < 0 or pos[-1] > 1:
                raise ThemeError(f"{where}: palette positions must rise from 0..1")
            if cyclic and pos[0] != 0:
                raise ThemeError(f"{where}: a scrolling palette starts at position 0")
        else:
            raise ThemeError(f'{where}: palette entries are all "#rrggbb" or all [position, "#rrggbb"]')
        if cyclic and pos[-1] < 1:
            pos, cols = pos + [1.0], cols + [cols[0]]
        self.pos, self.cols = pos, cols
        self.inv = [1 / (b - a) if b > a else 0.0 for a, b in zip(pos, pos[1:])]

    def __call__(self, v: float) -> tuple:
        pos, cols = self.pos, self.cols
        if v <= pos[0]:
            return cols[0]
        if v >= pos[-1]:
            return cols[-1]
        i = bisect.bisect_right(pos, v) - 1
        a, b, f = cols[i], cols[i + 1], (v - pos[i]) * self.inv[i]
        return (a[0] + (b[0] - a[0]) * f, a[1] + (b[1] - a[1]) * f, a[2] + (b[2] - a[2]) * f)


def layer_field(spec: dict, where: str, L: dict, zones: int, leds: int):
    """(field(t) -> one v per LED in zone-major order, snapped periods, cyclic palette?) for one layer."""
    kind, loop, n = spec["kind"], L["loop_seconds"], zones * leds
    if kind == "solid":
        ones = [1.0] * n
        return (lambda t: ones), [], False
    if kind == "gradient":
        axis = spec.get("axis", "leds")
        P = snap(number(spec, "period", where, 0), loop)
        moving = P != 0  # a scrolling gradient wraps around the strip, so its denominators are n, not n - 1
        if axis == "leds":
            base = [l / (leds if moving else max(1, leds - 1)) for z in range(zones) for l in range(leds)]
        elif axis == "zones":
            base = [z / (zones if moving else max(1, zones - 1)) for z in range(zones) for l in range(leds)]
        elif axis == "both":
            base = [k / (n if moving else max(1, n - 1)) for k in range(n)]
        else:
            raise ThemeError(f"{where}: axis is leds, zones or both, not {axis!r}")
        if not moving:
            return (lambda t: base), [], False
        return (lambda t: [(p + t / P) % 1.0 for p in base]), [P], True
    if kind == "wave":
        if "components" in spec:
            comps = spec["components"]
            if WAVE_KEYS & spec.keys() or not isinstance(comps, list) or not comps:
                raise ThemeError(f"{where}: give either components = [{{...}}, ...] or cycles/period/phase_per_zone")
        else:
            comps = [{k: spec[k] for k in WAVE_KEYS if k in spec}]
        cs = []
        for c in comps:
            if not isinstance(c, dict) or c.keys() - WAVE_KEYS:
                raise ThemeError(f"{where}: a wave component has only {sorted(WAVE_KEYS)}")
            cs.append((number(c, "cycles", where, 1.0), snap(number(c, "period", where), loop),
                       number(c, "phase_per_zone", where, 0.0)))
        rng_ = spec.get("range", "full")
        if rng_ not in ("full", "positive"):
            raise ThemeError(f"{where}: range is full or positive, not {rng_!r}")
        positive, m = rng_ == "positive", len(cs)
        pts = [(z, l / leds) for z in range(zones) for l in range(leds)]

        def wave(t: float) -> list[float]:
            out = []
            for z, u in pts:
                s = 0.0
                for k, P, ph in cs:
                    s += math.sin(2 * math.pi * (u * k + (t / P if P else 0.0)) + z * ph)
                s = s / m
                out.append(max(0.0, s) if positive else (s + 1) / 2)
            return out
        return wave, [P for _, P, _ in cs], False
    if kind == "breath":
        if "period" not in spec:
            raise ThemeError(f"{where}: breath needs a period")
        P = snap(number(spec, "period", where), loop)
        d = number(spec, "depth", where, 0.25)
        if P == 0 or not 0 <= d <= 0.5:
            raise ThemeError(f"{where}: breath needs a period other than 0 and 0 <= depth <= 0.5")
        return (lambda t: [(1 - d) + d * math.sin(2 * math.pi * t / P)] * n), [P], False
    if kind == "glints":
        fps, mi, dur = L["fps"], number(spec, "mean_interval", where), number(spec, "duration", where)
        seed = spec.get("seed", L.get("seed", 1))
        if mi <= 0 or not 0 < dur < loop:
            raise ThemeError(f"{where}: glints need mean_interval > 0 and 0 < duration < loop_seconds")
        if isinstance(seed, bool) or not isinstance(seed, int):
            raise ThemeError(f"{where}: seed must be an integer")
        dt_, rng = 1.0 / fps, random.Random(seed)
        births: list[list[list[float]]] = [[[] for _ in range(leds)] for _ in range(zones)]
        for f in range(int(round(fps * loop))):  # per frame, per strip: a glint is born with p = dt / mean_interval
            for z in range(zones):
                if rng.random() < dt_ / mi:
                    births[z][int(rng.random() * leds)].append(f * dt_)
        cells = [births[z][l] for z in range(zones) for l in range(leds)]

        def glint(t: float) -> list[float]:
            out = []
            for bs in cells:
                ages = [g for g in ((t - bt) % loop for bt in bs) if g < dur]
                if ages:
                    s = math.sin(math.pi * min(ages) / dur)
                    out.append(s * s)
                else:
                    out.append(0.0)
            return out
        return glint, [], False
    raise ThemeError(f"{where}: unknown kind {kind!r} (solid, gradient, wave, breath, glints, off)")


def layer_frames(L: dict, specs: list) -> tuple:
    """frame(t) -> zones*leds*3 floats for a stack of layer specs, and the snapped periods."""
    zones, leds = L.get("zones", 4), L.get("leds", 40)
    if not isinstance(specs, list) or not specs:
        raise ThemeError("lights: effect = \"layers\" needs at least one [[lights.layers]]")
    layers, periods = [], []
    for i, raw in enumerate(specs):
        where = f"lights layer {i}"
        if not isinstance(raw, dict) or "kind" not in raw:
            raise ThemeError(f"{where}: a layer is a table with a kind")
        if raw["kind"] == "off":  # a switched-off layer: skipped, its other keys unread
            continue
        if raw["kind"] not in LAYER_KEYS:
            raise ThemeError(f"{where}: unknown kind {raw['kind']!r} (solid, gradient, wave, breath, glints, off)")
        spec = {**DEFAULTS.get(raw["kind"], {}), **raw}
        extra = spec.keys() - COMMON_KEYS - LAYER_KEYS[spec["kind"]]
        if extra:
            raise ThemeError(f"{where}: unknown keys {sorted(extra)} for a {spec['kind']} layer")
        field, ps, cyclic = layer_field(spec, where, L, zones, leds)
        palette = Palette(spec.get("palette"), where, cyclic)
        if spec["kind"] == "solid" and len(palette.cols) != 1:
            raise ThemeError(f"{where}: a solid layer has one colour")
        blend = spec.get("blend", "over")
        if blend not in BLENDS:
            raise ThemeError(f"{where}: blend is one of {', '.join(BLENDS)}, not {blend!r}")
        amount = spec.get("amount", 1.0)
        if amount != "field" and (isinstance(amount, bool) or not isinstance(amount, (int, float)) or not 0 <= amount <= 1):
            raise ThemeError(f"{where}: amount is a number in 0..1 or \"field\"")
        layers.append((field, palette, BLENDS.index(blend), None if amount == "field" else amount))
        periods += ps
    n = zones * leds

    def frame(t: float) -> list[float]:
        acc = [0.0] * (3 * n)
        for field, palette, blend, amount in layers:
            for k, v in enumerate(field(t)):
                C, a, j = palette(v), v if amount is None else amount, 3 * k
                for c in range(3):
                    x = acc[j + c]
                    if blend == 0:    # over: a is coverage
                        acc[j + c] = x + (C[c] - x) * a
                    elif blend == 1:  # add
                        acc[j + c] = x + C[c] * a
                    elif blend == 2:  # multiply: white keeps what is below, a scales the factor
                        acc[j + c] = x * (C[c] / 255) * a
                    else:             # max
                        acc[j + c] = max(x, C[c] * a)
        return acc
    return frame, periods


def aurora(p: dict, seed: int) -> list[dict]:
    """The aurora effect as layers: swells of two waves, a slow breath, glints.

    A theme can write this stack out; the preset keeps effect = "aurora" + [lights.params] themes building.
    """
    try:
        w, br, gl = (p["wave1"], p["wave2"]), p["breath"], p["glints"]
        return [
            {"kind": "wave", "range": "positive",
             "components": [{"cycles": x["cycles_per_led_span"], "period": x["period"], "phase_per_zone": x["phase_per_zone"]}
                            for x in w],
             # steel is reached at 1/1.4 of a crest and holds to 0.75, then turns to ice at the top
             "palette": [[0.0, p["night"]], [1 / 1.4, p["steel"]], [0.75, p["steel"]], [1.0, p["ice"]]]},
            {"kind": "breath", "period": br["period"], "depth": br["depth"]},
            {"kind": "glints", "mean_interval": gl["mean_interval"], "duration": gl["duration"], "seed": seed,
             "palette": [p["glint"]]},
        ]
    except KeyError as e:
        raise ThemeError(f"lights: effect = \"aurora\" needs [lights.params] {e.args[0]}") from None


PRESETS = {"aurora": aurora}


def effect_py(L: dict, folder: Path):
    """frame(t) from the theme's own effect.py: theme code run on the build machine, only with its opt-in.

    effect.py defines frame(t, ctx) -> zones*leds (r, g, b) values in 0..255, zone by zone. ctx has
    fps, loop_seconds, zones, leds, frames, seed, params ([lights.params]) and snap(period).
    """
    toml = folder / "theme.toml"
    own = tomllib.loads(toml.read_text()).get("lights", {}) if toml.is_file() else {}
    if own.get("run_effect_py") is not True:
        raise ThemeError(f'{folder.name}: effect = "effect.py" runs Python from the theme folder on this machine; '
                         f"read {folder / 'effect.py'}, then set run_effect_py = true under [lights] in {toml} "
                         "(the theme's own file; an extended theme's key does not count)")
    path = folder / "effect.py"
    if not path.is_file():
        raise ThemeError(f"{path} not found")
    mod = types.ModuleType("arc_theme_effect")
    mod.__file__ = str(path)
    try:  # exec, not import: no __pycache__ is written into the theme
        exec(compile(used(path).read_text(), str(path), "exec"), mod.__dict__)
    except Exception as e:
        raise ThemeError(f"{path}: {type(e).__name__}: {e}") from e
    fn = getattr(mod, "frame", None)
    if not callable(fn):
        raise ThemeError(f"{path} defines no frame(t, ctx)")
    zones, leds, fps, loop = L.get("zones", 4), L.get("leds", 40), L["fps"], L["loop_seconds"]
    ctx = types.SimpleNamespace(fps=fps, loop_seconds=loop, zones=zones, leds=leds, frames=int(round(fps * loop)),
                                seed=L.get("seed", 1), params=dict(L.get("params", {})), snap=lambda p: snap(p, loop))

    def frame(t: float) -> list[float]:
        try:
            out = [float(x) for rgb in fn(t, ctx) for x in _triple(rgb)]
        except ThemeError:
            raise
        except Exception as e:
            raise ThemeError(f"{path}: frame({t}) raised {type(e).__name__}: {e}") from e
        if len(out) != 3 * zones * leds:
            raise ThemeError(f"{path}: frame({t}) returned {len(out) // 3} colours, need zones*leds = {zones * leds}")
        return out
    return frame


def _triple(rgb) -> tuple:
    if len(rgb) != 3:
        raise ThemeError(f"effect.py: a colour is (r, g, b), got {rgb!r}")
    return rgb


def bake(L: dict, frame) -> tuple[bytes, dict]:
    """Sample frame(t) at fps over the loop into table bytes; frame(loop) must equal frame 0 within 1 LSB."""
    fps, loop, level = L["fps"], L["loop_seconds"], L.get("level", 1.0)
    n = int(round(fps * loop))
    dt_ = 1.0 / fps

    def quantise(acc: list[float]) -> bytes:
        return bytes(max(0, min(255, math.floor(x * level + 0.5))) for x in acc)

    frames = [quantise(frame(f * dt_)) for f in range(n)]
    wrap = quantise(frame(loop))
    seam = max(abs(x - y) for x, y in zip(wrap, frames[0]))
    step = max((max(abs(x - y) for x, y in zip(frames[f], frames[f + 1])) for f in range(0, n - 1, max(1, n // 200))),
               default=0)
    if seam > 1:
        raise ThemeError(f"lights loop is not seamless (seam diff {seam}): every period must fit the loop a whole number of times")
    return b"".join(frames), {"frames": n, "seam_max_diff": seam, "typical_step_max": step}


def build_lights(theme: dict, dest: Path, folder: Path) -> dict:
    """lights.bin for the theme; folder is the theme folder being built (where effect.py would live)."""
    L = theme["lights"]
    zones, leds = L.get("zones", 4), L.get("leds", 40)
    dest.mkdir(parents=True)
    for key, (lo, hi) in PLAYER_LIMITS.items():
        v = {"zones": zones, "leds": leds}[key]
        if isinstance(v, bool) or not isinstance(v, int) or not lo <= v <= hi:
            raise ThemeError(f"lights: {key} must be an integer in {lo}..{hi} (what arc-lights plays), not {v!r}")
    if L["kind"] == "off":
        (dest / "lights.bin").write_bytes(b"ARCL" + struct.pack("<HHBBHI", 1, 0, zones, 1, leds, 0))
        return {"kind": "off", "zones": zones, "leds": leds}
    if L["kind"] != "baked":
        raise ThemeError(f"lights kind {L['kind']!r}")
    fps = L.get("fps")
    if (isinstance(fps, bool) or not isinstance(fps, (int, float)) or not 1 <= fps <= 100
            or abs(fps * 100 - round(fps * 100)) > 1e-6):
        raise ThemeError(f"lights: fps must be a number in 1..100 in steps of 0.01, such as 10 or 12.5 "
                         f"(what arc-lights plays), not {fps!r}")
    if number(L, "loop_seconds", "lights") <= 0:
        raise ThemeError("lights: loop_seconds must be > 0")
    if abs(fps * L["loop_seconds"] - round(fps * L["loop_seconds"])) > 1e-6:
        raise ThemeError(f"lights: fps x loop_seconds must be a whole number of frames, so the loop plays in "
                         f"exactly loop_seconds; {fps} x {L['loop_seconds']} = {fps * L['loop_seconds']:g}")
    effect = L.get("effect", "layers")
    periods: list[float] = []
    if effect == "effect.py":
        frame = effect_py(L, folder)
    elif effect == "layers" or effect in PRESETS:
        specs = L.get("layers") if effect == "layers" else PRESETS[effect](L.get("params", {}), L.get("seed", 1))
        frame, periods = layer_frames(L, specs)
    else:
        raise ThemeError(f"lights: effect is layers, effect.py or a preset ({', '.join(PRESETS)}), not {effect!r}")
    table, info = bake(L, frame)
    head = b"ARCL" + struct.pack("<HHBBHI", *lights_rate(fps), zones, 0, leds, info["frames"])
    (dest / "lights.bin").write_bytes(head + table)
    return {"kind": "baked", "effect": effect, "fps": L["fps"], "zones": zones, "leds": leds,
            "bytes": len(head) + len(table), "periods_s": periods, **info}


# --------------------------------------------------------------------- main

def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(prog="arctl build")
    ap.add_argument("theme", type=Path, help="theme folder (or its theme.toml)")
    ap.add_argument("--out", type=Path, default=ROOT / "build" / "profiles")
    ap.add_argument("--cache", type=Path, default=ROOT / "build" / "cache")
    a = ap.parse_args(argv)
    for b in ("arc-panel", "arc-lights", "arc-bake"):
        if not (BIN / b).exists():
            raise ThemeError(f"{BIN / b} missing: run ./arctl bin")
    tfile = a.theme / "theme.toml" if a.theme.is_dir() else a.theme
    if not tfile.is_file():
        raise ThemeError(f"{tfile} not found")
    tfile = tfile.resolve()
    theme, base = load_theme(tfile)
    theme = resolve_vars(theme)
    name = tfile.parent.name
    if not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9._-]*", name):
        raise ThemeError(f"invalid profile name {name!r}: use letters, digits, _ and non-leading . or -")
    cache = a.cache
    cache.mkdir(parents=True, exist_ok=True)
    stage = a.out / f".{name}.tmp"
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)
    if panel_off(theme):
        panel = {"kind": "off"}
        (a.out / ".previews" / f"{name}.jpg").unlink(missing_ok=True)
    else:
        panel = {**build_panel(theme, base, stage / "panel", cache),
                 **check_panel(stage / "panel", a.out / ".previews" / f"{name}.jpg")}
    strip = build_strip(theme, base, stage / "strip", cache, a.out / ".previews" / f"{name}.strip.jpg")
    lights = build_lights(theme, stage / "lights", tfile.parent)
    manifest = {"name": name, "theme": str(tfile), "built": dt.datetime.now().isoformat(timespec="seconds"),
                "panel": panel, **({"strip": strip} if strip is not None else {}), "lights": lights,
                "players": {b: hashlib.sha256((BIN / b).read_bytes()).hexdigest()[:16] for b in ("arc-panel", "arc-lights")}}
    (stage / "manifest.json").write_text(json.dumps(manifest, indent=1) + "\n")
    final = a.out / name
    if final.exists():
        shutil.rmtree(final)
    stage.rename(final)
    esc = lambda p: str(p).replace(" ", "\\ ")
    target = esc(final / "manifest.json")
    # An older theme of the same name in another collection still needs a rebuild.
    rule = (f"ifneq ($(realpath $(THEMES)/{name}/theme.toml),{tfile})\n"
            f".PHONY: force-profile\n{target}: force-profile\nelse\n")
    rule += f"{target}: " + " ".join(esc(p) for p in sorted(INPUTS)) + "\n"
    # Like gcc -MP: let make regenerate the rule after an asset is renamed.
    rule += "".join(f"{esc(p)}:\n" for p in sorted(INPUTS)) + "endif\n"
    (a.out / f".{name}.d").write_text(rule)
    print(json.dumps(manifest, indent=1))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main(sys.argv[1:]))
    except ThemeError as e:
        print(f"arctl build: {e}", file=sys.stderr)
        raise SystemExit(1)

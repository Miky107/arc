"""Builder properties (Mac): the glyph set `arctl build` bakes covers every string a widget can print.

    uv run --with pillow==13.0.0 python tests/inv/builder_props.py
"""
import datetime as dt
import random
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import arctl_build as ab  # noqa: E402

failures = 0


def prop(name, ok, detail):
    global failures
    print(f"{'PASS' if ok else 'FAIL'} {name} {detail}", flush=True)
    failures += 0 if ok else 1


# strftime: every day for 100 years at noon and every second of one day
bad = []
for fmt in ["%H:%M", "%a %-d %b", "%Y", "%S", "%H:%M:%S", "%d/%m/%Y", "%A %B %-d, %Y", "%j"]:
    cs = set(ab.strftime_charset(fmt))
    t = dt.datetime(2026, 1, 1, 12)
    seen = set()
    while t.year < 2126:
        seen |= set(t.strftime(fmt)); t += dt.timedelta(days=1)
    t = dt.datetime(2026, 1, 1)
    for _ in range(86400):
        seen |= set(t.strftime(fmt)); t += dt.timedelta(seconds=1)
    if not seen <= cs:
        bad.append(f"{fmt!r} misses {''.join(sorted(seen - cs))!r}")
prop("builder-strftime-glyphs", not bad, f"8 formats over 2026..2125 and every second of a day; {'; '.join(bad) or 'every character is in the baked set'}")

# printf: the domain of each numeric metric, every value at the format's precision (sampled when huge)
bad = []
rng = random.Random(1)
domains = {"pct": (0, 100), "temp": (-50, 150), "net": (0, 100000), "up": (0, 1e6)}
for fmt in ["%d%%", "%d°", "%7.1f Mb/s", "%7d %%", "up %d h", "%+.2f", "%5.0f"]:
    cs = set(ab.printf_charset(fmt))
    for lo, hi in domains.values():
        vals = [lo, hi] + [rng.uniform(lo, hi) for _ in range(20000)]
        for v in vals:
            s = fmt % (round(v) if fmt.replace("%%", "").find("d") >= 0 else v)
            if not set(s) <= cs:
                bad.append(f"{fmt!r} prints {s!r}")
                break
prop("builder-printf-glyphs", not bad, f"7 formats over every metric domain; {'; '.join(bad[:2]) or 'every character is in the baked set'}")

# static elements: every kind is baked into the stats background where the theme puts it
import tempfile  # noqa: E402
from PIL import Image  # noqa: E402
work = Path(tempfile.mkdtemp())
fonts = Path(__file__).resolve().parents[1] / "fixtures" / "fonts"
Image.new("RGB", (8, 8), (255, 0, 0)).save(work / "dot.png")
theme = {"panel": {"font_dir": str(fonts), "fonts": {"t": {"file": "DejaVuSans.ttf", "size": 40}},
                   "regions": [{"kind": "stats", "x": 0, "width": 2400, "gradient": ["#000000", "#000000"]}],
                   "static": [{"region": 0, "kind": "text", "text": "ARC", "font": "t", "at": [100, 100], "color": "#ffffff"},
                              {"region": 0, "kind": "line", "from": [100, 300], "to": [400, 300], "width": 3, "color": "#00ff00"},
                              {"region": 0, "kind": "rect", "at": [100, 400], "size": [50, 30], "radius": 6, "color": "#0000ff"},
                              {"region": 0, "kind": "image", "file": "dot.png", "at": [500, 500]}]}}
bad = []
try:
    ab.build_panel(theme, work, work / "out", work)
    raw = (work / "out" / "bg0.rgb").read_bytes()
    img = Image.frombytes("RGB", (1080, 2400), raw).transpose(Image.Transpose.ROTATE_90)  # back to landscape
    for name, xy, want in (("line", (250, 300), (0, 255, 0)), ("rect", (125, 415), (0, 0, 255)), ("image", (504, 504), (255, 0, 0))):
        if img.getpixel(xy) != want:
            bad.append(f"{name} at {xy} is {img.getpixel(xy)}, want {want}")
    if not any(img.getpixel((x, y)) != (0, 0, 0) for x in range(100, 200) for y in range(100, 140)):
        bad.append("text left no ink")
except Exception as e:  # a crash is a failure of the property, reported like one
    bad.append(f"{type(e).__name__}: {e}")
prop("builder-static-kinds", not bad, f"text, line, rect and image baked into the stats background at their positions; {'; '.join(bad) or 'all four'}")

sys.exit(1 if failures else 0)

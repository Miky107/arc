"""Builder properties (Mac): the glyph set `arctl build` bakes covers every string a widget can print.

    uv run --with pillow==13.0.0 python tests/inv/builder_props.py
"""
import datetime as dt
import random
import struct
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "build/reference"))
import arctl_build as ab  # noqa: E402

failures = 0


def prop(name, ok, detail):
    global failures
    print(f"{'PASS' if ok else 'FAIL'} {name} {detail}", flush=True)
    failures += 0 if ok else 1


# strftime: every day for 100 years at noon and every second of one day
# Test each accepted conversion separately so digits in one cannot mask
# a missing character in another. Batch them in one strftime call per time.
formats = ["%" + c for c in "aAbBcCdDeFgGhHIjmMnprRsStTuUVwWxXyYzZ%"]
formats += ["%" + pad + c for pad in "-_0" for c in "CdegGHIjmMsSuUVwWyY"]
formats += ["%H:%M", "%a %-d %b", "%H:%M:%S", "%d/%m/%Y", "%A %B %-d, %Y"]
batch = "|".join(formats)
seen = [set() for _ in formats]
# Both player units use America/Bogota. An independent fixed offset also
# checks that the builder has the zone data for the deployment.
zone = dt.timezone(dt.timedelta(hours=-5), "-05")
start = dt.datetime(2026, 1, 1, tzinfo=zone)
for delta, count in [(dt.timedelta(days=1), (start.replace(year=2126) - start).days),
                     (dt.timedelta(seconds=1), 86400)]:
    t = start.replace(hour=12 if delta.days else 0)
    for _ in range(count):
        for chars, field in zip(seen, t.strftime(batch).split("|"), strict=True):
            chars.update(field)
        t += delta
bad = [fmt for fmt, chars in zip(formats, seen) if ab.strftime_charset(fmt) != "".join(sorted(chars))]
prop("builder-strftime-glyphs", not bad, f"{len(formats)} formats over 2026..2125 and every second of a day, differences {bad}")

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

# 5b60492: exactly one conversion, even when escaped percents touch it.
bad = []
for left in ("", "%%", "%%%%", "%%d "):
    for right in ("", "%%", "%%f", " %%%%"):
        for conv in ("%d", "%+.2f", "% 04d"):
            fmt = left + conv + right
            try:
                if not set(fmt % 7) <= set(ab.printf_charset(fmt)):
                    bad.append(fmt)
            except ab.ThemeError:
                bad.append(fmt)
            for second in ("%d", " %f", "%%%d"):
                try:
                    ab.printf_charset(fmt + second)
                    bad.append(fmt + second)
                except ab.ThemeError:
                    pass
prop("builder-single-conversion", not bad, f"escaped percents and repeated conversions, failures {bad[:3]}")

# Maximal runs split at the packet limit or the end of the row, whichever comes first.
bad = []
for width in (1, 2, 63, 64, 65, 127, 128, 129, 255, 256, 257):
    for value, tag, limit in [(0, 0, 64), (255, 64, 64), (42, 128, 128)]:
        row = bytes([value]) * width
        expected = b""
        for x in range(0, width, limit):
            chunk = row[x:x + limit]
            expected += bytes([tag + len(chunk) - 1]) + (chunk if tag == 128 else b"")
        if ab.alpha_rle(row * 2, width, 2) != expected * 2:
            bad.append((width, value))
    alpha = bytes(rng.choice([0, 255, rng.randrange(256)]) for _ in range(width * 3))
    ring = bytes(rng.choice([255, rng.randint(1, 100)]) for _ in range(width * width))
    if ab.alpha_unrle(ab.alpha_rle(alpha, width, 3), width, 3) != alpha or ab.ring_unspans(ab.ring_spans(ring, width), width) != ring:
        bad.append(width)
prop("builder-row-codecs", not bad, f"packet boundaries and mixed rows, failures {bad}")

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

# metric sources: the path rule (shared list with the player, tests/inv/source_paths.txt) and the declaration checks
bad = []
rows = [ln.rstrip("\n").split("\t", 1) for ln in (Path(__file__).parent / "source_paths.txt").read_text(encoding="utf-8").splitlines(True)
        if not ln.startswith("#")]
for verdict, path in rows:
    why = ab.source_path_error(path)
    if (why is None) != (verdict == "ok"):
        bad.append(f"{path!r}: builder says {why or 'ok'}, list says {verdict}")
good = {"path": "/proc/loadavg", "range": [0, 16]}
refused = {
    "name with a capital": ("Load", good), "name that is a built-in": ("cpu", good),
    "relative path": ("x", {**good, "path": "proc/loadavg"}), "'..' in the path": ("x", {**good, "path": "/proc/../etc/shadow"}),
    "no range": ("x", {"path": "/proc/loadavg"}), "empty range": ("x", {**good, "range": [5, 5]}),
    "range of three": ("x", {**good, "range": [0, 1, 2]}), "field 256": ("x", {**good, "field": 256}),
    "rate as a string": ("x", {**good, "rate": "yes"}), "infinite scale": ("x", {**good, "scale": float("inf")}),
    "unknown key": ("x", {**good, "every": 5}), "key of 32 bytes": ("x", {**good, "key": "k" * 32}),
}
for what, (name, src) in refused.items():
    try:
        ab.metric_sources({"sources": {name: src}})
        bad.append(f"{what}: accepted")
    except ab.ThemeError:
        pass
try:
    recs = ab.metric_sources({"sources": {"load": good, "rx": {"path": "/proc/net/dev", "key": "eth0:", "field": 0, "rate": True,
                                                                "scale": 8e-6, "range": [0, 1000]}}})
    if [n for n, _ in recs] != ["load", "rx"] or any(len(r) != 196 for _, r in recs):
        bad.append(f"accepted declarations encode wrong: {[(n, len(r)) for n, r in recs]}")
except ab.ThemeError as e:
    bad.append(f"good declarations refused: {e}")
try:
    ab.metric_sources({"sources": {f"s{i}": good for i in range(9)}})
    bad.append("9 sources accepted")
except ab.ThemeError:
    pass
prop("builder-source-declarations", not bad, f"{len(rows)} paths from tests/inv/source_paths.txt judged as listed, {len(refused) + 1} malformed declarations refused, good ones encoded as 196-byte records; {'; '.join(bad[:3]) or 'all as expected'}")

# named values: [vars] and ${...}, resolved after extends (a child's var moves what is computed from it)
bad = []
vdir = Path(tempfile.mkdtemp())
(vdir / "a").mkdir(); (vdir / "b").mkdir()
(vdir / "a" / "theme.toml").write_text("""
[vars]
split = 1296
safe = 48
right = "${split - safe}"
[panel]
regions = [{ kind = "stats", x = 0, width = "${split}" },
           { kind = "video", x = "${split}", width = "${2400 - split}", filter = "crop=w=ih*${2400 - split}/1080:h=ih,scale=${2400 - split}:1080" }]
widgets = [{ kind = "text", format = "%d%% ${x}", at = ["${right - 86}", "${(1080 - 2 * 150) // 4}"], alpha = "${safe / 96}" }]
""")
(vdir / "b" / "theme.toml").write_text('extends = "../a/theme.toml"\n[vars]\nsplit = 1504\n')
try:
    ab.resolve_vars(ab.load_theme(vdir / "a" / "theme.toml")[0])
    bad.append("an unknown name in a longer string accepted")
except ab.ThemeError:
    pass
for f in (vdir / "a" / "theme.toml",):
    f.write_text(f.read_text().replace(" ${x}", ""))
want = {"a": (1296, 1104, 1162), "b": (1504, 896, 1370)}
for t, (sp, vw, rx) in want.items():
    th = ab.resolve_vars(ab.load_theme(vdir / t / "theme.toml")[0])
    r, w = th["panel"]["regions"], th["panel"]["widgets"][0]
    got = (r[0]["width"], r[1]["x"], r[1]["width"], r[1]["filter"], w["at"], w["alpha"], w["format"], "vars" in th)
    exp = (sp, sp, vw, f"crop=w=ih*{vw}/1080:h=ih,scale={vw}:1080", [rx, 195], 0.5, "%d%%", False)
    if got != exp or not all(type(x) is int for x in (r[0]["width"], r[1]["x"], w["at"][0], w["at"][1])):
        bad.append(f"{t}: {got} != {exp}")
refusals = {"a var used before it is declared": {"vars": {"a": "${b}", "b": 1}},
            "a var that is not a number": {"vars": {"a": "wide"}}, "a call": {"vars": {"a": 1}, "p": "${abs(a)}"},
            "an attribute": {"p": "${a.b}"}, "division by zero": {"vars": {"a": 0}, "p": "${4 // a}"},
            "a syntax error": {"p": "${1 +}"}, "a name with a dash": {"vars": {"a-b": 1}}, "an undeclared name": {"p": ["${a}"]}}
for what, t in refusals.items():
    try:
        ab.resolve_vars(t)
        bad.append(f"{what}: accepted")
    except ab.ThemeError:
        pass
prop("builder-vars", not bad, f"[vars] and ${{...}} resolve after extends (a child changing split moves the regions, the widget and the ffmpeg filter; whole-string expressions give numbers, integral ones ints), {len(refusals) + 1} malformed uses refused; {'; '.join(bad[:3]) or 'all as expected'}")

# a second screen: [strip] has the shape of [panel] and is built by build_panel unchanged; a theme without one has none
bad = []
dev = {"port": "hongtai-cdc", "usb": "33c3:7792", "reports": [428, 142], "framebuffer": [142, 428], "rotation": 90}
stats = {"font_dir": str(fonts), "fonts": {"t": {"file": "DejaVuSans.ttf", "size": 20}},
         "regions": [{"kind": "stats", "x": 0, "width": 428, "gradient": ["#000000", "#102030"]}],
         "widgets": [{"region": 0, "kind": "text", "metric": "clock", "format": "%H:%M", "font": "t", "at": [10, 10], "color": "#ffffff"}]}
panel = {"regions": []}
if ab.strip_spec({"panel": panel}) is not None or ab.strip_spec({"panel": panel, "strip": False}) is not None:
    bad.append("a theme without [strip] (or with strip = false) has a strip")
refused = {"no [strip.device]": {**stats}, "the panel's size on the panel's id": {**stats, "device": {**dev, "reports": [2400, 1080]}},
           "an unknown device key": {**stats, "device": {**dev, "colour": 1}}, "a strip that is not a table": "yes", "an empty table": {},
           "an unknown pixel format": {**stats, "device": {**dev, "pixels": "rgb565"}},
           "a raw frame over the budget": {**stats, "device": {**dev, "reports": [480, 480], "framebuffer": [480, 480], "pixels": "rgb565le"}}}
for what, st in refused.items():
    try:
        ab.strip_spec({"panel": panel, "strip": st})
        bad.append(f"{what}: accepted")
    except ab.ThemeError:
        pass
try:
    ab.strip_spec({"panel": panel, "strip": {**stats, "device": {**dev, "reports": [2400, 1080], "usb": "33c3:7793"}}})
except ab.ThemeError as e:
    bad.append(f"the panel's size on another USB id refused: {e}")
try:  # the strip's own error names [strip]
    ab.build_strip({"panel": panel, "strip": {**stats, "device": dev, "regions": [{"kind": "stats", "x": 0, "width": 400, "gradient": ["#000000", "#000000"]}]}},
                   work, work / "s0", work, work / "s0.jpg")
    bad.append("a strip whose regions cover 400 of 428 px: accepted")
except ab.ThemeError as e:
    if not str(e).startswith("[strip]: "):
        bad.append(f"strip error not named: {e}")
try:  # the same table under [panel] and under [strip] bakes the same files
    ab.build_panel({"panel": {**stats, "device": dev}}, work, work / "as-panel", work)
    st = ab.strip_spec({"panel": panel, "strip": {**stats, "device": dev}})
    ab.build_panel({"panel": st}, work, work / "as-strip", work)
    a_, b_ = ({p.name: p.read_bytes() for p in (work / d).iterdir()} for d in ("as-panel", "as-strip"))
    if a_ != b_ or "panel.bin" not in a_:
        bad.append(f"[strip] bakes other files than the same table as [panel]: {sorted(a_)} vs {sorted(b_)}")
    elif struct.unpack_from("<HH", a_["panel.bin"], 12) != (428, 142):
        bad.append(f"strip landscape {struct.unpack_from('<HH', a_['panel.bin'], 12)}")
except ab.ThemeError as e:
    bad.append(f"stats-only strip refused: {e}")
try:  # a raw-pixel screen takes stats regions only (refused before any video is baked)
    ab.build_strip({"panel": panel, "strip": {**stats, "device": {**dev, "pixels": "rgb565le"},
                    "regions": [stats["regions"][0] | {"width": 272}, {"kind": "video", "x": 272, "width": 156, "source": "none.mkv"}]}},
                   work, work / "s1", work, work / "s1.jpg")
    bad.append("a video region on an rgb565le strip: accepted")
except ab.ThemeError as e:
    if "stats regions only" not in str(e):
        bad.append(f"video on a raw strip refused for another reason: {e}")
try:
    st = ab.strip_spec({"panel": panel, "strip": {**stats, "device": {**dev, "pixels": "rgb565le"}}})
    ab.build_panel({"panel": st}, work, work / "raw", work)
    if (work / "raw" / "panel.bin").read_bytes()[17] != 2:
        bad.append("rgb565le not recorded as pixels 2")
except ab.ThemeError as e:
    bad.append(f"a stats-only rgb565le strip refused: {e}")
prop("builder-strip-schema", not bad, f"no [strip] (or strip = false): none; {len(refused)} malformed strips refused (no device, the panel's screen, an unknown pixel format, a raw frame over the budget, ...), "
     f"a video region on a raw strip refused, a stats-only rgb565le strip records pixels 2, "
     f"the panel's size on another USB id accepted, a strip's error starts with [strip], the same table baked as [panel] and as [strip] gives the same bundle; "
     f"{'; '.join(bad[:3]) or 'all as expected'}")

# [panel] kind = "off": the only kind; its other keys are not read (a child of a designed theme), and a
# strip beside an off panel is not checked against the panel's screen (no panel player claims one)
bad = []
if ab.panel_off({"panel": panel}) or not ab.panel_off({"panel": {"kind": "off"}}) or not ab.panel_off({"panel": {**panel, "kind": "off"}}):
    bad.append("panel_off wrong for a designed panel, a bare off panel or an off child")
for k in ("video", "stats", "", 0, "OFF"):
    try:
        ab.panel_off({"panel": {"kind": k}}); bad.append(f"kind {k!r} accepted")
    except ab.ThemeError as e:
        if '"off"' not in str(e):
            bad.append(f"kind {k!r}: {e}")
try:
    ab.strip_spec({"panel": {"kind": "off"}, "strip": {**stats, "device": {**dev, "reports": [2400, 1080]}}})
except ab.ThemeError as e:
    bad.append(f"a strip beside an off panel checked against the panel: {e}")
prop("builder-panel-off", not bad, f"kind off recognised (also over a designed parent's keys), other kinds refused, a strip beside it not checked against the panel; "
     f"{'; '.join(bad[:3]) or 'all as expected'}")

# bars drawn as marks: the section and sprites.bin only when a bar has style = "marks"; malformed ones refused
bad = []
from PIL import Image  # noqa: E402
for name, size in (("dot.png", (8, 8)), ("big.png", (60, 60)), ("head.png", (20, 20))):
    Image.new("RGBA", size, (255, 200, 0, 255)).save(work / name)
bar = {"region": 0, "kind": "bar", "style": "marks", "metric": "cpu", "at": [10, 60], "size": [400, 30], "mark": "dot.png", "pitch": 16}
def marks_panel(*bars):
    return {"panel": {**stats, "device": dev, "widgets": list(bars)}}
try:
    ab.build_panel(marks_panel(), work, work / "m0", work)
    ab.build_panel(marks_panel({**bar, "head": "head.png", "last": "head.png"}, {**bar, "metric": "ram", "at": [10, 100]}), work, work / "m1", work)
    pb, sp = (work / "m1" / "panel.bin").read_bytes(), (work / "m1" / "sprites.bin").read_bytes()
    if (work / "m0" / "sprites.bin").exists():
        bad.append("a bundle without marks has sprites.bin")
    if pb[-17:] != struct.pack("<B", 2) + struct.pack("<BBBBHH", 0, 0, 1, 1, 16, 0) + struct.pack("<BBBBHH", 1, 0, 255, 255, 16, 0):
        bad.append(f"marks section {pb[-17:].hex()}")
    if sp != b"ARCI\x02" + struct.pack("<HH", 8, 8) + b"\xff\xc8\x00\xff" * 64 + struct.pack("<HH", 20, 20) + b"\xff\xc8\x00\xff" * 400:
        bad.append("sprites.bin: not two sprites (one file stored once), RGBA")
except ab.ThemeError as e:
    bad.append(f"valid marks refused: {e}")
refused = {"no mark": {k: v for k, v in bar.items() if k != "mark"}, "no pitch": {k: v for k, v in bar.items() if k != "pitch"},
           "pitch 0": {**bar, "pitch": 0}, "pitch 1.5": {**bar, "pitch": 1.5}, "a head taller than the bar": {**bar, "head": "big.png"},
           "colors on marks": {**bar, "colors": ["#000000", "#ffffff"]}, "an unknown style": {**bar, "style": "dots"}}
for what, w in refused.items():
    try:
        ab.build_panel(marks_panel(w), work, work / f"mr-{len(bad)}-{what.replace(' ', '-')}", work)
        bad.append(f"{what}: accepted")
    except ab.ThemeError:
        pass
prop("builder-marks-schema", not bad, f"a bundle without marks has no sprites.bin; two marked bars give the section (wid, mark, last, head, pitch) and one RGBA sprite per file; "
     f"{len(refused)} malformed ones refused (no mark or pitch, a bad pitch, a sprite larger than the bar, fill keys, an unknown style); {'; '.join(bad[:3]) or 'all as expected'}")

# rising bars and travelling texts: direction = "up" sets the bar record's valign byte, travel = [dx, dy] a text's
# w and h; a theme without them keeps its bytes; malformed ones refused
bad = []
fill = {"region": 0, "kind": "bar", "metric": "cpu", "at": [10, 20], "size": [30, 100], "colors": ["#c7372f", "#c7372f"]}
txt = {"region": 0, "kind": "text", "metric": "cpu", "format": "%d%%", "font": "t", "at": [50, 120], "anchor": "lm", "color": "#ffffff"}
try:
    ab.build_panel({"panel": {**stats, "device": dev, "widgets": [fill, txt]}}, work, work / "r0", work)
    ab.build_panel({"panel": {**stats, "device": dev, "widgets": [{**fill, "direction": "right"}, {**txt, "travel": [0, 0]}]}}, work, work / "r1", work)
    ab.build_panel({"panel": {**stats, "device": dev, "widgets": [{**fill, "direction": "up"}, {**txt, "travel": [-7, -100]}]}}, work, work / "r2", work)
    p0, p1, p2 = ((work / d / "panel.bin").read_bytes() for d in ("r0", "r1", "r2"))
    if p0 != p1:
        bad.append("direction = \"right\" or travel = [0, 0] changes the bytes")
    # the two 64-byte records end the widget table, before the sources (0) and graphs (0) counts
    r_bar, r_txt = p2[-2 - 128:-2 - 64], p2[-2 - 64:-2]
    if r_bar[0] != 2 or r_bar[5] != 1 or struct.unpack_from("<4h", r_bar, 6) != (10, 20, 30, 100):
        bad.append(f"bar record {r_bar[:14].hex()}")
    if r_txt[0] != 0 or struct.unpack_from("<4h", r_txt, 6) != (50, 120, -7, -100):
        bad.append(f"text record {r_txt[:14].hex()}")
    if p2[:-2 - 128] != p0[:-2 - 128] or p0[-2 - 128:-2 - 64][5] != 0:
        bad.append("rising bar changed bytes outside its record")
except ab.ThemeError as e:
    bad.append(f"valid rising bar or travelling text refused: {e}")
refused = {"an unknown direction": [{**fill, "direction": "down"}],
           "marks that rise": [{**bar, "at": [10, 20], "size": [30, 100], "direction": "up"}],
           "a clock that travels": [{**txt, "metric": "clock", "format": "%H:%M", "travel": [0, -10]}],
           "travel of one number": [{**txt, "travel": [5]}], "travel 1.5": [{**txt, "travel": [0, 1.5]}],
           "travel beyond the screen": [{**txt, "travel": [0, -143]}]}
for what, ws in refused.items():
    try:
        ab.build_panel({"panel": {**stats, "device": dev, "widgets": ws}}, work, work / f"rr-{len(bad)}-{what.replace(' ', '-')}", work)
        bad.append(f"{what}: accepted")
    except ab.ThemeError:
        pass
prop("builder-rise-schema", not bad, f"direction = \"up\" is the bar record's valign byte 1, travel = [dx, dy] a text's w and h; the defaults keep the bytes; "
     f"{len(refused)} malformed ones refused (an unknown direction, marks that rise, a clock that travels, a travel not two integers or beyond the screen); {'; '.join(bad[:3]) or 'all as expected'}")

# marks with a reached sprite and a stagger: the record's last two bytes (reached + 1, stagger)
bad = []
try:
    ab.build_panel(marks_panel({**bar, "reached": "head.png", "stagger": -5}), work, work / "m2", work)
    pb = (work / "m2" / "panel.bin").read_bytes()
    if pb[-9:] != struct.pack("<B", 1) + struct.pack("<BBBBHBb", 0, 0, 255, 255, 16, 2, -5):
        bad.append(f"marks record {pb[-9:].hex()}")
except ab.ThemeError as e:
    bad.append(f"valid reached/stagger refused: {e}")
for what, w in {"stagger 1.5": {**bar, "stagger": 1.5}, "stagger 200": {**bar, "stagger": 200},
                "a stagger taller than the bar": {**bar, "stagger": 23}}.items():
    try:
        ab.build_panel(marks_panel(w), work, work / f"ms-{len(bad)}-{what.replace(' ', '-')}", work)
        bad.append(f"{what}: accepted")
    except ab.ThemeError:
        pass
prop("builder-marks-reached-stagger", not bad, f"reached and stagger go in the marks record's last two bytes (reached + 1, stagger); a bad or too tall stagger is refused; "
     f"{'; '.join(bad[:3]) or 'all as expected'}")

# rings with a head and texts that follow them; turned fonts
bad = []
ring = {"region": 0, "kind": "ring", "id": "r", "metric": "cpu", "center": [70, 70], "radius": 60, "width": 4, "start": -90, "sweep": 360,
        "colors": ["#ffffff", "#ffffff"], "head": "head.png"}
label = {"region": 0, "kind": "text", "metric": "cpu", "format": "cpu", "follow": "r", "font": "f", "at": [14, 0], "color": "#ffffff"}
fonts = {"f": {"file": "Fredoka.ttf", "size": 20}}
fdir = Path(__file__).resolve().parents[1] / "fixtures" / "fonts"
def ring_panel(*ws, fonts=fonts):
    return {"panel": {**stats, "device": dev, "font_dir": str(fdir), "fonts": fonts, "widgets": list(ws)}}
try:
    ab.build_panel(ring_panel(ring, label), work, work / "o1", work)
    pb = (work / "o1" / "panel.bin").read_bytes()
    heads = pb[-(1 + 4 + 404):]
    cs = [struct.unpack_from("<hh", heads, 5 + 4 * k) for k in range(101)]
    if heads[:5] != struct.pack("<BBBH", 1, 0, 0, 0) or pb[-(2 + 4 + 404)] != 0:
        bad.append(f"heads section {heads[:5].hex()} after a marks count of {pb[-(2 + 4 + 404)]}")
    # centres on the arc's centre line (radius - width / 2) at -90 + 3.6 pct degrees, rounded half up
    import math
    want = [(math.floor(70 + 58 * math.cos(math.radians(-90 + 3.6 * k)) + 0.5), math.floor(70 + 58 * math.sin(math.radians(-90 + 3.6 * k)) + 0.5)) for k in range(101)]
    if cs != want:
        bad.append(f"centres {cs[:3]}.. not {want[:3]}..")
    at = pb.index(b"cpu" + bytes(29)) - 24  # the label's record (its format at 24): hi is the ring's index + 1
    text_rec = pb[at:at + 64]
    if struct.unpack_from("<6B4h3B3B2h", text_rec)[17] != 1:
        bad.append(f"the label's record does not name widget 0 + 1: {text_rec[:32].hex()}")
    if (work / "o1" / "sprites.bin").read_bytes()[:5] != b"ARCI\x01":
        bad.append("sprites.bin: not the head")
    if ab.ring_map(20, 3) != ab.ring_map(20, 3, 135, 270):
        bad.append("ring_map defaults")
except (ab.ThemeError, ValueError) as e:
    bad.append(f"valid ring head refused: {e}")
refused = {"follow an unknown id": [ring, {**label, "follow": "x"}],
           "follow a ring without a head": [{k: v for k, v in ring.items() if k != "head"}, label],
           "two widgets with one id": [ring, {**ring, "metric": "ram"}],
           "sweep 0": [{**ring, "sweep": 0}],
           "a head that leaves the region": [{**ring, "center": [60, 70]}],
           "a font angle of 400": [ring, label]}
for what, ws in refused.items():
    try:
        f = {"f": {**fonts["f"], "angle": 400}} if "angle" in what else fonts
        ab.build_panel(ring_panel(*ws, fonts=f), work, work / f"or-{len(bad)}-{what.replace(' ', '-')}", work)
        bad.append(f"{what}: accepted")
    except ab.ThemeError:
        pass
# a turned font: id with bit 7, cos and sin in Q14; angle 0 bakes the same bytes as none
try:
    t = {"region": 0, "kind": "text", "metric": "cpu", "format": "%d", "font": "f", "at": [20, 20], "color": "#ffffff"}
    ab.build_panel(ring_panel(t), work, work / "t0", work)
    ab.build_panel(ring_panel(t, fonts={"f": {**fonts["f"], "angle": 0}}), work, work / "t1", work)
    ab.build_panel(ring_panel(t, fonts={"f": {**fonts["f"], "angle": 30}}), work, work / "t2", work)
    g0, g1, g2 = ((work / d / "glyphs.bin").read_bytes() for d in ("t0", "t1", "t2"))
    if g0 != g1:
        bad.append("angle 0 changed glyphs.bin")
    if g2[5] != 0x80 or struct.unpack_from("<hh", g2, 12) != (14189, 8192):
        bad.append(f"turned font header {g2[5:16].hex()}")
except ab.ThemeError as e:
    bad.append(f"turned font refused: {e}")
prop("builder-ring-heads", not bad, f"a ring with a head writes a marks count of 0 and the heads section (widget, sprite, 101 centres on the arc's centre line); "
     f"a following text's record names the ring + 1; ring_map's defaults are the old gauge; {len(refused)} malformed ones refused; "
     f"a turned font's id has bit 7 and Q14 cos, sin, angle 0 bakes the same glyphs.bin; {'; '.join(bad[:3]) or 'all as expected'}")

sys.exit(1 if failures else 0)

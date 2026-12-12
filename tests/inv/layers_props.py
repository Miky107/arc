"""Light-layer properties (Mac): the maths of [[lights.layers]], the effect.py opt-in, and a layered theme's table.

    uv run --with pillow==13.0.0 python tests/inv/layers_props.py

Prints one PASS/FAIL line per property. Themes come from tests/fixtures/themes. The
player-side replay of the fixtures' tables is in lights_props.py (run by tests/invariants.sh).
"""
import hashlib
import math
import random
import struct
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "build/reference"))
import arctl_build as ab  # noqa: E402

failures = 0
work = Path(tempfile.mkdtemp())


def prop(name, ok, detail):
    global failures
    print(f"{'PASS' if ok else 'FAIL'} {name} {detail}", flush=True)
    failures += 0 if ok else 1


def refused(fn):
    """The ThemeError message fn raises, or None if it does not raise one."""
    try:
        fn()
    except ab.ThemeError as e:
        return str(e)
    return None


def stack(specs, zones=1, leds=1, fps=1, loop=1, **extra):
    return {"kind": "baked", "fps": fps, "loop_seconds": loop, "zones": zones, "leds": leds, **extra, "layers": specs}


def bake(L):
    frame, _ = ab.layer_frames(L, L["layers"])
    return ab.bake(L, frame)


# ---------------------------------------------------------------- period snapping
rng = random.Random(1)
bad = []
for _ in range(20000):
    loop = rng.choice([1, 7, 60, 240, rng.uniform(0.5, 600)])
    period = rng.choice([-1, 1]) * rng.uniform(0.01, 3 * loop)
    P = ab.snap(period, loop)
    k = loop / abs(P)
    want = max(1, round(loop / abs(period)))
    if abs(k - round(k)) > 1e-9 or round(k) != want or math.copysign(1, P) != math.copysign(1, period):
        bad.append(f"loop {loop} period {period} -> {P}")
if ab.snap(0, 240) != 0 or ab.snap(-0.0, 240) != 0:
    bad.append("0 is not kept still")
# the snapped periods make every moving layer kind return to its start at t = loop
for _ in range(200):
    loop = rng.choice([4, 30, 240])
    specs = [{"kind": "wave", "palette": ["#000000", "#ffffff"],
              "components": [{"cycles": rng.uniform(-3, 3), "period": rng.uniform(-50, 50), "phase_per_zone": rng.uniform(0, 7)}
                             for _ in range(3)]},
             {"kind": "gradient", "axis": rng.choice(["leds", "zones", "both"]), "period": rng.uniform(-50, 50),
              "palette": ["#ff0000", "#00ff00", "#0000ff"], "blend": "add", "amount": 0.5},
             {"kind": "breath", "period": rng.uniform(-50, 50), "depth": rng.uniform(0, 0.5)}]
    frame, _ = ab.layer_frames(stack(specs, zones=4, leds=40, fps=25, loop=loop), specs)
    d = max(abs(a - b) for a, b in zip(frame(0.0), frame(loop)))
    if d > 1e-6:
        bad.append(f"stack differs by {d} between t=0 and t=loop={loop}")
        break
prop("layers-period-snap", not bad,
     f"20000 random periods: loop/period is a whole number of cycles, the nearest one, sign kept, 0 stays still; "
     f"200 random wave+gradient+breath stacks equal at t=0 and t=loop within 1e-6; {bad[0] if bad else 'none off'}")

# ---------------------------------------------------------------- palettes
p2 = ab.Palette(["#000000", "#ff8000"], "p")
p4 = ab.Palette([[0.0, "#000000"], [0.25, "#640000"], [0.25, "#0000c8"], [1.0, "#0000ff"]], "p")
cyc = ab.Palette(["#000000", "#ff0000"], "p", cyclic=True)
checks = [
    (p2(0.5), (127.5, 64.0, 0.0)), (p2(-1), (0, 0, 0)), (p2(2), (255, 128, 0)),
    (p4(0.125), (50.0, 0.0, 0.0)), (p4(0.25), (0, 0, 200)), (p4(0.625), (0.0, 0.0, 227.5)),
    (cyc(0.25), (127.5, 0.0, 0.0)), (cyc(0.5), (255, 0, 0)), (cyc(0.75), (127.5, 0.0, 0.0)),
    (ab.Palette(["#123456"], "p")(0.7), (0x12, 0x34, 0x56)),
]
bad = [f"{got} != {want}" for got, want in checks if any(abs(g - w) > 1e-9 for g, w in zip(got, want))]
prop("layers-palette", not bad, f"even spacing, stops with a hard edge, a cyclic palette and one colour; {bad[0] if bad else 'all as specified'}")

# ---------------------------------------------------------------- blend modes on one LED
below, top = "#6432c8", "#ff0064"  # (100, 50, 200) under (255, 0, 100)
want = {"over": (177.5, 25.0, 150.0), "add": (227.5, 50.0, 250.0),
        "multiply": (50.0, 0.0, 200 * 100 / 255 * 0.5), "max": (127.5, 50.0, 200.0)}
bad = []
for mode, w in want.items():
    specs = [{"kind": "solid", "palette": [below]}, {"kind": "solid", "palette": [top], "blend": mode, "amount": 0.5}]
    frame, _ = ab.layer_frames(stack(specs), specs)
    got = frame(0.0)
    if any(abs(g - x) > 1e-9 for g, x in zip(got, w)):
        bad.append(f"{mode}: {got} != {w}")
# identities: over with amount 0 and multiply by white leave what is below exactly; off is skipped
for spec in ({"kind": "solid", "palette": [top], "amount": 0.0}, {"kind": "solid", "palette": ["#ffffff"], "blend": "multiply"},
             {"kind": "off", "palette": "anything"}):
    specs = [{"kind": "solid", "palette": [below]}, spec]
    frame, _ = ab.layer_frames(stack(specs), specs)
    if frame(0.0) != [100.0, 50.0, 200.0]:
        bad.append(f"{spec} changed the colour below: {frame(0.0)}")
# the output clamps: add past 255 bakes 255
table, _ = bake(stack([{"kind": "solid", "palette": [below]}, {"kind": "solid", "palette": [top], "blend": "add"}]))
if table != bytes([255, 50, 255]):
    bad.append(f"add past 255 baked {list(table)}")
prop("layers-blend-modes", not bad, f"over/add/multiply/max at amount 0.5 as documented, identities exact, output clamped; {bad[0] if bad else 'all exact'}")

# ---------------------------------------------------------------- deterministic seeds
def glints(layer_seed=None, **extra):
    spec = {"kind": "glints", "mean_interval": 0.5, "duration": 0.4, "palette": ["#ffffff"]}
    if layer_seed is not None:
        spec["seed"] = layer_seed
    return bake(stack([{"kind": "solid", "palette": ["#000010"]}, spec], zones=4, leds=40, fps=25, loop=8, **extra))[0]


a, b, c, d = glints(5), glints(5), glints(6), glints(None, seed=5)
lit = sum(1 for k in range(0, len(a), 3) if a[k] > 0)
prop("layers-seeded-glints", a == b and a != c and a == d and lit > 0,
     f"same seed -> identical table {a == b}; another seed differs {a != c}; no layer seed uses [lights] seed {a == d}; {lit} lit LED-frames")

# ---------------------------------------------------------------- refusals of malformed layers
cases = {
    "unknown kind": [{"kind": "sparkle", "palette": ["#ffffff"]}],
    "unknown key (typo)": [{"kind": "wave", "palette": ["#ffffff"], "perod": 3.0}],
    "unknown blend": [{"kind": "solid", "palette": ["#ffffff"], "blend": "screen"}],
    "stops out of order": [{"kind": "wave", "palette": [[0.5, "#ffffff"], [0.2, "#000000"]], "period": 1.0}],
    "no palette": [{"kind": "gradient"}],
    "amount above 1": [{"kind": "solid", "palette": ["#ffffff"], "amount": 2}],
    "breath without period": [{"kind": "breath"}],
    "breath deeper than 0.5": [{"kind": "breath", "period": 1.0, "depth": 0.7}],
    "float seed": [{"kind": "glints", "mean_interval": 1.0, "duration": 0.5, "palette": ["#ffffff"], "seed": 1.5}],
    "no layers": [],
}
missed = [name for name, specs in cases.items() if refused(lambda s=specs: ab.layer_frames(stack(s), s)) is None]
prop("layers-refuse-malformed", not missed, f"{len(cases)} malformed stacks refused with a ThemeError; accepted: {missed or 'none'}")

# ---------------------------------------------------------------- aurora: the preset and the same stack as layers bake the pinned table
# tests/fixtures/themes/aurora uses the preset with the original aurora's parameters. Its table must be
# the one the pre-layer builder baked: sha256 below, pinned (as the first theme's lights.bin) from before
# light layers until the themes left this repo. The stack written out as [[lights.layers]] must match.
FIX = REPO / "tests" / "fixtures" / "themes"
pin = "da029f9451ac1c39cd2ffcf8ffeec34a38e94025845cdb2e707289a92b7f268a"
fixture, _ = ab.load_theme(FIX / "aurora" / "theme.toml")
ab.build_lights(fixture, work / "aurora", FIX / "aurora")
L = fixture["lights"]
written = {**{k: v for k, v in L.items() if k not in ("effect", "params", "layers")}, "effect": "layers", "layers": [
    {"kind": "wave", "range": "positive",
     "components": [{"cycles": 1.3, "period": -17.0, "phase_per_zone": 1.7}, {"cycles": 0.7, "period": 29.0, "phase_per_zone": 0.9}],
     "palette": [[0.0, "#030612"], [0.7142857142857143, "#101e46"], [0.75, "#101e46"], [1.0, "#304e87"]]},
    {"kind": "breath", "period": 23.0, "depth": 0.15},
    {"kind": "glints", "mean_interval": 4.0, "duration": 2.0, "palette": ["#6e87be"]}]}
ab.build_lights({"lights": written}, work / "layers", work)
h_pre = hashlib.sha256((work / "aurora" / "lights.bin").read_bytes()).hexdigest()
h_lay = hashlib.sha256((work / "layers" / "lights.bin").read_bytes()).hexdigest()
prop("layers-aurora-exact", h_pre == pin == h_lay,
     f"effect = \"aurora\" (fixture aurora) {h_pre[:12]}, the same stack as [[lights.layers]] {h_lay[:12]}, pre-layer table {pin[:12]}")

# ---------------------------------------------------------------- effect.py runs only with the theme's own opt-in
EFFECT = '''import math, pathlib
pathlib.Path(__file__).with_name("ran").write_text("imported")
def frame(t, ctx):
    v = 127.5 + 127.5 * math.sin(2 * math.pi * t / ctx.snap(0.9))
    return [(v, 0, 255 - v)] * (ctx.zones * ctx.leds)
'''
LIGHTS = '[lights]\nkind = "baked"\neffect = "effect.py"\nfps = 10\nloop_seconds = 2\nzones = 2\nleds = 3\n'


def theme_dir(name, toml, effect=EFFECT):
    d = work / "fx" / name
    d.mkdir(parents=True)
    (d / "theme.toml").write_text(toml)
    if effect is not None:
        (d / "effect.py").write_text(effect)
    return d


def build(d, out):
    theme, _ = ab.load_theme(d / "theme.toml")
    ab.build_lights(theme, work / "fx" / out, d)
    return (work / "fx" / out / "lights.bin").read_bytes()


bare = theme_dir("bare", LIGHTS)
parent = theme_dir("parent", LIGHTS + "run_effect_py = true\n", effect=None)
child = theme_dir("child", 'extends = "../parent/theme.toml"\n')
falsy = theme_dir("falsy", LIGHTS + 'run_effect_py = "yes"\n')
ok = theme_dir("ok", LIGHTS + "run_effect_py = true\n")
msgs = {n: refused(lambda d=d, n=n: build(d, n + ".out")) for n, d in (("bare", bare), ("child", child), ("falsy", falsy))}
ran = [n for n, d in (("bare", bare), ("child", child), ("falsy", falsy)) if (d / "ran").exists()]
out = build(ok, "ok.out")
fps, zones, off, leds, frames = struct.unpack_from("<HBBHI", out, 6)
want = b"".join(bytes(max(0, min(255, math.floor(x + 0.5))) for x in (v, 0, 255 - v)) * 6
                 for v in (127.5 + 127.5 * math.sin(2 * math.pi * (f * 0.1) / 1.0) for f in range(20)))
prop("effect-py-needs-opt-in",
     all(m and "run_effect_py" in m for m in msgs.values()) and not ran and (ok / "ran").exists() and out[16:] == want
     and not list(ok.glob("__pycache__")),
     f"refused without the key, with it only in the extended theme, and with a non-true value ({sum(map(bool, msgs.values()))}/3), "
     f"effect.py never imported in those ({ran or 'none ran'}); with run_effect_py = true it ran and baked "
     f"{frames} frames equal to frame(t, ctx), period snapped to {1.0}s, no __pycache__ left in the theme")

bad = []
for name, src, why in (("short", "def frame(t, ctx):\n    return [(0, 0, 0)]\n", "returned 1"),
                       ("noloop", "import math\ndef frame(t, ctx):\n    return [(127 + 127 * math.sin(t / 0.3),) * 3] * 6\n", "not seamless"),
                       ("nofn", "x = 1\n", "defines no frame")):
    m = refused(lambda: build(theme_dir(name, LIGHTS + "run_effect_py = true\n", src), name + ".out"))
    if not m or why not in m:
        bad.append(f"{name}: {m}")
prop("effect-py-checked", not bad, f"wrong LED count, a loop that does not close, and no frame() are refused; {bad[0] if bad else 'all three'}")

# ---------------------------------------------------------------- a real theme folder asking for effect.py without the opt-in
# tests/fixtures/themes/fx extends full and sets effect = "effect.py"; its effect.py leaves a marker if it runs.
import shutil  # noqa: E402
shutil.copytree(FIX, work / "fixtures")
fxd = work / "fixtures" / "fx"
fx, _ = ab.load_theme(fxd / "theme.toml")
msg = refused(lambda: ab.build_lights(fx, work / "fx.out", fxd))
prop("effect-py-fixture-refused", bool(msg) and "run_effect_py" in msg and not (fxd / "ran").exists() and not (work / "fx.out" / "lights.bin").exists(),
     f"fixture fx (extends full, effect.py present, no opt-in): refused {bool(msg)} naming run_effect_py {bool(msg) and 'run_effect_py' in msg}; "
     f"effect.py ran {(fxd / 'ran').exists()}; table written {(work / 'fx.out' / 'lights.bin').exists()}")

# ---------------------------------------------------------------- the layered fixture builds a valid ARCL table that loops
full, _ = ab.load_theme(FIX / "full" / "theme.toml")
L = full["lights"]
info = ab.build_lights(full, work / "full", FIX / "full")
data = (work / "full" / "lights.bin").read_bytes()
magic, ver, fps, zones, off, leds, frames = data[:4], *struct.unpack_from("<HHBBHI", data, 4)
fb = zones * leds * 3
table = [data[16 + k * fb:16 + (k + 1) * fb] for k in range(frames)]
step = max(max(abs(x - y) for x, y in zip(table[k], table[k + 1])) for k in range(frames - 1))
seam = max(abs(x - y) for x, y in zip(table[-1], table[0]))
kinds = {spec["kind"] for spec in L["layers"]}
blends = {ab.DEFAULTS.get(spec["kind"], {}).get("blend", "over") if "blend" not in spec else spec["blend"] for spec in L["layers"] if spec["kind"] != "off"}
covers = kinds >= set(ab.LAYER_KEYS) | {"off"} and blends >= set(ab.BLENDS)
valid = (magic == b"ARCL" and ver == 1 and off == 0 and 1 <= zones <= 8 and 1 <= leds <= 120 and 1 <= fps <= 100
         and frames == round(L["fps"] * L["loop_seconds"]) and len(data) == 16 + frames * fb)
again = ab.build_lights(full, work / "full2", FIX / "full") and (work / "full2" / "lights.bin").read_bytes()
prop("layers-example-builds", valid and covers and seam <= step and step > 0 and again == data,
     f"fixture full: ARCL v1, {fps} fps, {zones}x{leds}, {frames} frames, {len(data)} B = header + table; "
     f"last->first step {seam} <= largest step inside {step}; a rebuild is byte-identical {again == data}; "
     f"layer kinds {sorted(kinds)}, blends {sorted(blends)} (every kind and blend: {covers})")

# ---------------------------------------------------------------- fps in steps of 0.01: 10 and 12.5 build; whole fps keep version 1


def built(name, **kw):
    """lights.bin of the full fixture with [lights] keys replaced, or the ThemeError message."""
    t = {**full, "lights": {**L, **kw}}
    msg = refused(lambda: ab.build_lights(t, work / name, FIX / "full"))
    return msg if msg else (work / name / "lights.bin").read_bytes()


heads = {}
for name, f in (("fps10", 10), ("fps12_5", 12.5)):
    b = built(name, fps=f)
    heads[name] = (struct.unpack_from("<HHBBHI", b, 4), len(b)) if isinstance(b, bytes) else b
ok10 = heads["fps10"] == ((1, 10, zones, 0, leds, 120), 16 + 120 * fb)
ok125 = heads["fps12_5"] == ((2, 1250, zones, 0, leds, 150), 16 + 150 * fb)
same25 = built("fps25f", fps=25.0) == data
bad = {"12.345": built("b1", fps=12.345), "0.5": built("b2", fps=0.5), "100.5": built("b3", fps=100.5), "true": built("b4", fps=True),
       "12.5 x 12.1 s": built("b5", fps=12.5, loop_seconds=12.1)}
all_refused = all(isinstance(v, str) for v in bad.values())
prop("lights-fps-steps", ok10 and ok125 and same25 and all_refused,
     f"fixture full at fps 10: ARCL v1 rate 10, 120 frames ({ok10}); at 12.5: ARCL v2 rate 1250 (hundredths), 150 frames ({ok125}); "
     f"fps = 25.0 bakes the fps = 25 file byte for byte ({same25}); refused: "
     + ", ".join(f"{k} {isinstance(v, str)}" for k, v in bad.items()))

sys.exit(1 if failures else 0)

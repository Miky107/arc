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

sys.exit(1 if failures else 0)

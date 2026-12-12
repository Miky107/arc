"""Compare two builders with the same compiled players and staged strip90 input.

    uv run --python '>=3.12' --with pillow==13.0.0 python bench/builder.py REV

Run from the repository root after make test. Each process builds a fresh
profile. The video cache is shared and warm. Timing excludes byte comparisons.
"""
import runpy
import statistics
import subprocess
import sys
import tempfile
import timeit
from pathlib import Path


def bundle(folder):
    return {p.relative_to(folder): p.read_bytes() for p in folder.rglob("*")
            if p.is_file() and p.name != "manifest.json"}


fixture = Path("build/test/fixtures/themes/strip90")
reference = bundle(Path("build/test/profiles/strip90"))
if not reference or not fixture.is_dir():
    sys.exit("Run make test first")
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "tools").mkdir()
    (root / "out").symlink_to(Path("out").resolve())
    old = root / "tools/arctl_build.py"
    old.write_bytes(subprocess.check_output(["git", "show", sys.argv[1] + ":tools/arctl_build.py"]))
    paths = [old, Path("tools/arctl_build.py")]
    clocks = [runpy.run_path(str(p))["strftime_charset"] for p in paths]
    for side, path in enumerate(paths):
        subprocess.run([sys.executable, path, fixture, "--out", root / f"warm-{side}", "--cache", "build/cache"],
                       check=True, stdout=subprocess.DEVNULL)
    for job in ("clock", "build"):
        samples = [[], []]
        for i in range(5):
            for side in (i % 2, 1 - i % 2):
                if job == "clock":
                    clock = clocks[side]
                    if clock("%H:%M") != "0123456789:":
                        sys.exit("clock glyph mismatch")
                    n = 500 if side else 1
                    elapsed = timeit.timeit(lambda: clock("%H:%M"), number=n) / n
                else:
                    out = root / f"profiles-{i}-{side}"
                    cmd = [sys.executable, paths[side], fixture, "--out", out, "--cache", "build/cache"]
                    elapsed = timeit.timeit(lambda: subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL), number=1)
                    if bundle(out / "strip90") != reference:
                        sys.exit(f"bundle mismatch on {paths[side]}")
                samples[side].append(elapsed)
        before, after = map(statistics.median, samples)
        print(job, "seconds", samples, f"median {before:.6f} -> {after:.6f} ({before / after:.2f}x)", flush=True)

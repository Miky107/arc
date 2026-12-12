"""After make test, run with uv run --python '>=3.12' --with pillow==13.0.0 python bench/builder.py."""
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

fixture = Path("build/test/fixtures/themes/strip90")
reference = Path("build/test/profiles/strip90")
records = [p.relative_to(reference) for p in reference.glob("*/*.bin")
           if p.name not in {"glyphs.bin", "rings.bin"}]
if not records or not fixture.is_dir():
    sys.exit("Run make test first")
commands = [[sys.executable, "build/reference/arctl_build.py"], ["./arctl", "build"]]
samples = [[], []]
with tempfile.TemporaryDirectory() as tmp:
    for i in range(6):  # discard warmup, alternate order
        for side in (i % 2, 1 - i % 2):
            dest = Path(tmp) / f"{i}-{side}"
            start = time.perf_counter()
            subprocess.run([*commands[side], fixture, "--out", dest, "--cache", "build/cache"],
                           check=True, stdout=subprocess.DEVNULL)
            elapsed = time.perf_counter() - start
            for path in records:
                if (dest / "strip90" / path).read_bytes() != (reference / path).read_bytes():
                    sys.exit(f"record mismatch on {path}")
            if i:
                samples[side].append(elapsed)
before, after = map(statistics.median, samples)
print("strip90 seconds", samples, f"median {before:.3f} -> {after:.3f} ({before/after:.2f}x)")

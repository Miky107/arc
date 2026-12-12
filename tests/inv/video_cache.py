"""A same-size source edit must produce the same strips as a fresh bake."""
from pathlib import Path
import sys
import tempfile

from PIL import Image

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "build/reference"))
import arctl_build as ab  # noqa: E402


with tempfile.TemporaryDirectory() as folder:
    base = Path(folder)
    source = base / "frame.ppm"
    region = dict(source=source.name, x=0, width=16, start=0, duration=1, filter="scale=16:16,format=rgb24")
    dev = dict(landscape=[16, 16], rotation=90)
    fresh = base / "fresh"
    fresh.mkdir()

    def bake(color, cache):
        Image.new("RGB", (16, 16), color).save(source)
        # Match the PPM demuxer rate. At 1 fps, FFmpeg 6 drops the only frame.
        return ab.bake_video(region, 0, 25, 80, base, cache, dev, 0).read_bytes()

    red = bake("red", base)
    blue = bake("blue", base)
    if red == blue or blue != bake("blue", fresh):
        sys.exit("FAIL video-cache a same-size edit left stale strips or differed from a fresh bake")
    print("PASS video-cache red and blue differ, warm and fresh blue strips match")

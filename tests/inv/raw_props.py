"""Raw-pixel screens (pixels = rgb565le / rgb565be): the frame arc-panel sends is the framebuffer itself.

    python3 raw_props.py ARC_PANEL BUNDLE_DIR      (the duo fixture's strip: 428x142, framebuffer 142x428,
                                                     rotation 90, rgb565le, one stats region)
Prints one PASS/FAIL line per property.
"""
import json, os, shutil, struct, subprocess, sys, tempfile

BIN, B = sys.argv[1], sys.argv[2]
failures = 0
METRICS = "37.4,54.2,61.0,48.3,12.3,4.5,123.4,0,0,1796958000"  # disk 48.3 %: the bar is 28 px


def prop(name, ok, detail):
    global failures
    print(f"{'PASS' if ok else 'FAIL'} {name} {detail}", flush=True)
    failures += 0 if ok else 1


def once(bundle):
    out = tempfile.mktemp()
    r = subprocess.run([BIN, "run", "--bundle", bundle, "--once", out, "--metrics", METRICS], capture_output=True, text=True)
    data = open(out, "rb").read() if os.path.exists(out) else b""
    return r.returncode, data, r.stderr


def pack(rgb, le):
    r, g, b = rgb
    return struct.pack("<H" if le else ">H", (r >> 3) << 11 | (g >> 2) << 5 | b >> 3)


head = open(f"{B}/panel.bin", "rb").read()[:32]
lw, lh = struct.unpack_from("<HH", head, 12)
px, rot = head[17], struct.unpack_from("<H", head, 18)[0]
fw, fh = struct.unpack_from("<HH", head, 28)
assert (px, rot, fw, fh, lw, lh) == (2, 90, 142, 428, 428, 142), (px, rot, fw, fh, lw, lh)


def at(frame, x, y):
    """Landscape (x, y) at rotation 90: framebuffer row x, column fw - 1 - y."""
    i = 2 * (x * fw + fw - 1 - y)
    return frame[i:i + 2]


# ---------------------------------------------------------------- the frame: size, orientation, packing, the background
rc, frame, err = once(B)
bg = open(f"{B}/bg0.rgb", "rb").read()
# outside the widgets' boxes (the clock near (360, 120), the bar at (8..68, 120..132)) the frame is the baked background
widget = lambda x, y: (x >= 300 and y >= 95) or (8 <= x < 68 and 120 <= y < 132)
diff = 0
for x in range(lw):
    for y in range(lh):
        if widget(x, y):
            continue
        i = x * fw + fw - 1 - y
        diff += frame[2 * i:2 * i + 2] != pack(bg[3 * i:3 * i + 3], True)
checks = {
    "size": len(frame) == fw * fh * 2,
    "red rect at (28, 23)": at(frame, 28, 23) == pack((255, 32, 32), True),
    "not at its mirror (399, 23)": at(frame, 399, 23) != pack((255, 32, 32), True),
    "not at its mirror (28, 118)": at(frame, 28, 118) != pack((255, 32, 32), True),
    "bar at (20, 126)": at(frame, 20, 126) == pack((32, 32, 255), True),
    "bar ends at 36": at(frame, 40, 126) != pack((32, 32, 255), True),
    "background elsewhere": diff == 0,
}
prop("raw-frame-pixels", rc == 0 and all(checks.values()),
     f"--once on the duo strip (rgb565le, 142x428, rotation 90): {len(frame)} B (want {fw * fh * 2}); "
     + "; ".join(f"{k}: {'ok' if v else 'WRONG'}" for k, v in checks.items()) + f" ({diff} background pixels differ); exit {rc} {err.strip()[:120]}")

# ---------------------------------------------------------------- big-endian: the same pixels, each pair of bytes swapped
tmp = tempfile.mkdtemp()
shutil.copytree(B, f"{tmp}/be")
pb = bytearray(open(f"{tmp}/be/panel.bin", "rb").read()); pb[17] = 1
open(f"{tmp}/be/panel.bin", "wb").write(pb)
rc_be, frame_be, _ = once(f"{tmp}/be")
swapped = bytes(b for i in range(0, len(frame), 2) for b in (frame[i + 1], frame[i]))
prop("raw-frame-be", rc_be == 0 and frame_be == swapped and frame_be != frame,
     f"pixels = rgb565be gives the rgb565le frame with every pair of bytes swapped: {frame_be == swapped}; exit {rc_be}")

# ---------------------------------------------------------------- check: a raw frame is always the framebuffer
r = subprocess.run([BIN, "check", B], capture_output=True, text=True)
j = json.loads(r.stdout.strip() or "{}")
prop("raw-check-budget", r.returncode == 0 and j.get("worst_frame") == fw * fh * 2 and j.get("ok") is True,
     f"arc-panel check: {r.stdout.strip()} (want worst_frame {fw * fh * 2}, ok); exit {r.returncode}")

# ---------------------------------------------------------------- refusals
bad = []
for what, byte17 in (("pixels 3", 3),):
    shutil.copytree(B, f"{tmp}/p{byte17}")
    pb = bytearray(open(f"{tmp}/p{byte17}/panel.bin", "rb").read()); pb[17] = byte17
    open(f"{tmp}/p{byte17}/panel.bin", "wb").write(pb)
    if subprocess.run([BIN, "check", f"{tmp}/p{byte17}"], capture_output=True).returncode == 0:
        bad.append(f"{what} accepted")
video = os.environ.get("VIDEO_BUNDLE")  # a JPEG bundle with a video region, made raw: refused
if video:
    shutil.copytree(video, f"{tmp}/v")
    pb = bytearray(open(f"{tmp}/v/panel.bin", "rb").read()); pb[17] = 2
    open(f"{tmp}/v/panel.bin", "wb").write(pb)
    r = subprocess.run([BIN, "check", f"{tmp}/v"], capture_output=True, text=True)
    if r.returncode == 0 or "stats regions only" not in r.stderr:
        bad.append(f"a video region on a raw screen: exit {r.returncode} {r.stderr.strip()[:80]}")
prop("raw-refusals", not bad and bool(video), f"an unknown pixel format and a video region on a raw screen refused: {'; '.join(bad) or 'both'}")
shutil.rmtree(tmp)
sys.exit(1 if failures else 0)

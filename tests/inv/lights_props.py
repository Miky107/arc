"""arc-lights properties: packets replayed onto a model of the Aura controller (test container).

    [REF_LIGHTS=PLAYER] python3 lights_props.py ARC_LIGHTS MAIN_LIGHTS_BIN SIGSUSPEND_SHIM.so [MORE_LIGHTS_BIN ...]

Prints one PASS/FAIL line per property. The table properties (packets, same
frames as the reference player, writes per second, seamless loop) run on
MAIN_LIGHTS_BIN (a baked table; tests/invariants.sh passes the full fixture) and
on each MORE_LIGHTS_BIN, suffixed with its profile's name. REF_LIGHTS is the
player before the window diff (tests/invariants.sh builds it from 2fc9f8b): the
controller must end every frame showing what it showed with that player.
"""
import os, pty, signal, struct, subprocess, sys, tempfile, time, tty

BIN, MAIN, SHIM, MORE = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
REF = os.environ.get("REF_LIGHTS")
REFRESH_NS = 5_000_000_000  # arc-lights resends every window at least this often
failures = 0
work = tempfile.mkdtemp()


def prop(name, ok, detail):
    global failures
    print(f"{'PASS' if ok else 'FAIL'} {name} {detail}", flush=True)
    failures += 0 if ok else 1


def bundle(name, zones, leds, frames, fps=25, off=0, ver=1):
    """frames: list of bytes (zones*leds*3 each); fps is the header's rate (version 2: hundredths); returns the bundle dir."""
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "lights.bin"), "wb") as f:
        f.write(b"ARCL" + struct.pack("<HHBBHI", ver, fps, zones, off, leds, len(frames)) + b"".join(frames))
    return d


def packets(path):
    data = open(path, "rb").read()
    return [data[i:i + 65] for i in range(0, len(data), 65)], len(data) % 65


class Model:
    """Aura direct mode as OpenRGB drives it: a packet writes colours into the channel's buffer;
    one with 0x80 (apply) makes the channel show its whole buffer. `ch` is what each channel shows."""

    def __init__(self):
        self.buf, self.ch, self.errors = {}, {}, []

    def feed(self, p):
        if p[:2] != b"\xec\x40":
            return
        z, off, n = p[2] & 0x7F, p[3], p[4]
        if n == 0 or n > 20:
            self.errors.append(f"packet with {n} LEDs")
        c = self.buf.setdefault(z, bytearray(3 * 256))
        c[off * 3:(off + n) * 3] = p[5:5 + n * 3]
        if p[2] & 0x80:
            self.ch[z] = bytearray(c)

    def shows(self, z, leds):
        return bytes(self.ch.get(z, b"")[:leds * 3])

    def lit(self, z, lo, hi):
        c = self.ch.get(z)
        return bool(c) and any(c[lo * 3:hi * 3])


hdr = struct.Struct("<HHBBHI")


def table_props(path, tag, main):
    suffix = "" if main else f"[{tag}]"
    lb = open(path, "rb").read()
    ver, rate, zones, off, leds, frames = hdr.unpack_from(lb, 4)
    fb = zones * leds * 3
    table = [lb[16 + k * fb:16 + (k + 1) * fb] for k in range(frames)]

    # ---------------------------------------------------------------- packet layout over one full loop (+1 frame: the wrap)
    out = os.path.join(work, tag + ".loop.pkts")
    open(out, "wb").close()
    r = subprocess.run([BIN, "--bundle", os.path.dirname(path), "--hidraw", out, "--frames", str(frames + 1)], capture_output=True, text=True)
    pk, rem = packets(out)
    init, rest = pk[:1 + zones], pk[1 + zones:]
    errs = []
    if rem:
        errs.append(f"{rem} trailing bytes")
    if init[0][:5] != bytes([0xEC, 0x52, 0x53, 0, 1]) or any(p[:2] != b"\xec\x35" or p[5] != 0xFF for p in init[1:]):
        errs.append("init sequence")
    # The expected stream: a strip that differs from what the controller holds sends its windows
    # that differ, then its last window with the apply flag; every `refresh` frames, every window.
    hundredths = rate * 100 if ver == 1 else rate
    period = 100_000_000_000 // hundredths
    refresh = -(-REFRESH_NS // period)
    it = iter(rest)
    held = [None] * zones
    sent = skipped = wskipped = refreshes = 0
    model = Model()
    for idx, k in enumerate(list(range(frames)) + [0]):
        cur = table[k]
        full = idx % refresh == 0
        refreshes += full and idx > 0
        for z in range(zones):
            want = cur[z * leds * 3:(z + 1) * leds * 3]
            if not full and held[z] == want:
                skipped += 1
                continue
            for o in range(0, leds, 20):
                n = min(20, leds - o)
                last = o + n >= leds
                if not full and not last and held[z][o * 3:(o + n) * 3] == want[o * 3:(o + n) * 3]:
                    wskipped += 1
                    continue
                p = next(it, None)
                if p is None or p[:2] != b"\xec\x40" or p[2] & 0x7F != z or p[3] != o or p[4] != n:
                    errs.append(f"frame {k} zone {z} offset {o}: {p[:5].hex() if p else 'missing'}"); break
                if bool(p[2] & 0x80) != last:
                    errs.append(f"apply flag at frame {k} zone {z} offset {o}")
                if any(p[5 + n * 3:]):
                    errs.append("bytes after the colours")
                model.feed(p)
                sent += 1
            held[z] = want
        for z in range(zones):
            if model.shows(z, leds) != cur[z * leds * 3:(z + 1) * leds * 3]:
                errs.append(f"controller differs from the table after frame {k} zone {z}")
    extra = sum(1 for _ in it)
    prop("lights-packets" + suffix, not errs and extra == 0 and r.returncode == 0 and not model.errors,
         f"{frames} frames + wrap: {sent} colour packets, all <=20 LEDs, apply flag only on each strip's last window; "
         f"the controller shows the table's frame after every frame; {skipped} unchanged strips and {wskipped} unchanged "
         f"windows sent nothing; every window resent every {refresh} frames ({refreshes} times); {extra} unexpected packets"
         f"{'; ' + errs[0] if errs else ''}")

    # ---------------------------------------------------------------- writes per second of play, against the reference player
    secs = (frames + 1) * period / 1e9
    if REF:
        ref_out = os.path.join(work, tag + ".ref.pkts")
        open(ref_out, "wb").close()
        subprocess.run([REF, "--bundle", os.path.dirname(path), "--hidraw", ref_out, "--frames", str(frames + 1)], capture_output=True)
        ref_n = len(packets(ref_out)[0]) - len(init)
    else:
        ref_n = None
    rate_now = len(rest) / secs
    prop("lights-writes-per-second" + suffix, r.returncode == 0 and (ref_n is None or len(rest) <= ref_n),
         f"{len(rest)} colour writes over {frames + 1} frames = {rate_now:.1f} writes/s at {hundredths / 100:g} fps"
         + (f"; reference player {ref_n} = {ref_n / secs:.1f} writes/s ({100 * (len(rest) - ref_n) / ref_n:+.1f} %)" if ref_n else "; no reference player"))

    # ---------------------------------------------------------------- frame by frame, the controller shows what the reference player showed
    # Frame boundaries come from runs of --frames 1..N: each run's stream is a prefix of the
    # longest, so its size marks where that frame ends. The full loop + wrap, at most 400 frames.
    N = min(frames + 1, 400)
    def states(player):
        sizes, last = [], b""
        o = os.path.join(work, tag + ".k.pkts")
        for kk in range(1, N + 1):
            open(o, "wb").close()
            subprocess.run([player, "--bundle", os.path.dirname(path), "--hidraw", o, "--frames", str(kk)], capture_output=True)
            data = open(o, "rb").read()
            if not data.startswith(last):
                return None
            sizes.append(len(data)); last = data
        m, pos, got = Model(), 0, []
        for size in sizes:
            while pos < size:
                m.feed(last[pos:pos + 65]); pos += 65
            got.append([m.shows(z, leds) for z in range(zones)])
        return got
    want = [[table[kk % frames][z * leds * 3:(z + 1) * leds * 3] for z in range(zones)] for kk in range(N)]
    mine = states(BIN)
    ref = states(REF) if REF else None
    first = next((kk for kk in range(N) if mine is None or mine[kk] != want[kk]), None)
    prop("lights-same-frames-as-reference" + suffix, mine is not None and first is None and (ref is None or ref == mine),
         f"{N} frames{' (the loop and its wrap)' if N == frames + 1 else ''} through a fake hidraw: after every frame the controller "
         f"shows the table's frame ({'yes' if first is None else f'no, from frame {first}'}), "
         + ("and exactly what the reference player left it showing" if ref is not None and ref == mine
            else "reference player not given" if ref is None else "but not what the reference player left it showing"))

    step = max(max(abs(a - b) for a, b in zip(table[k], table[k + 1])) for k in range(frames - 1))
    seam = max(abs(a - b) for a, b in zip(table[-1], table[0]))
    prop("lights-seamless-loop" + suffix, seam <= step, f"last->first frame step {seam} <= largest step inside the loop {step} (per channel, 0..255)")


for path in [MAIN] + MORE:
    table_props(path, os.path.basename(os.path.dirname(os.path.dirname(path))), path == MAIN)

# ---------------------------------------------------------------- 8-bit offsets: largest accepted strip, and refusal above it
big = bundle("big", 1, 120, [bytes([1, 2, 3]) * 120])
out = os.path.join(work, "big.pkts"); open(out, "wb").close()
r = subprocess.run([BIN, "--bundle", big, "--hidraw", out, "--frames", "1"], capture_output=True, text=True)
pk, _ = packets(out)
offs = [p[3] for p in pk if p[:2] == b"\xec\x40"]
huge = bundle("huge", 1, 121, [bytes(363)])
r2 = subprocess.run([BIN, "--bundle", huge, "--hidraw", out, "--frames", "1"], capture_output=True, text=True)
prop("lights-offset-fits-8-bits", r.returncode == 0 and offs == [0, 20, 40, 60, 80, 100] and r2.returncode == 1,
     f"120 LEDs -> offsets {offs} (no overflow flag needed below 256); 121 LEDs refused: {r2.returncode == 1}")

# ---------------------------------------------------------------- frame rate from the header: whole fps (v1) and hundredths (v2)
def paced(name, ver, rate, secs=4.0):
    """Frames per second a paced player shows for a two-frame blink (each frame: one window, one packet)."""
    d = bundle(name, 1, 20, [bytes([0, 0, 9]) * 20, bytes([0, 9, 0]) * 20], fps=rate, ver=ver)
    out = os.path.join(work, name + ".pkts"); open(out, "wb").close()
    proc = subprocess.Popen([BIN, "--bundle", d, "--hidraw", out], stderr=subprocess.DEVNULL)
    time.sleep(1)
    t0, a = time.monotonic(), os.path.getsize(out)
    time.sleep(secs)
    t1, b = time.monotonic(), os.path.getsize(out)
    proc.send_signal(signal.SIGTERM); proc.wait(5)
    return (b - a) / 65 / (t1 - t0)


rates = {"v1 10": (paced("fps10", 1, 10), 10.0), "v2 1250": (paced("fps12_5", 2, 1250), 12.5), "v1 25": (paced("fps25", 1, 25), 25.0)}
refusals = {}
for name, ver, rate in (("v3", 3, 25), ("v2-50", 2, 50), ("v2-10001", 2, 10001), ("v1-101", 1, 101)):
    d = bundle("bad-" + name, 1, 20, [bytes(60)], fps=rate, ver=ver)
    out = os.path.join(work, "bad.pkts"); open(out, "wb").close()
    r = subprocess.run([BIN, "--bundle", d, "--hidraw", out, "--frames", "1"], capture_output=True, text=True)
    refusals[name] = r.returncode == 1 and (ver != 3 or "version 3" in r.stderr)
prop("lights-fps-from-header", all(abs(got - want) <= 0.05 * want for got, want in rates.values()) and all(refusals.values()),
     "paced frames/s " + ", ".join(f"{k}: {got:.2f} (want {want:g})" for k, (got, want) in rates.items())
     + "; refused: " + ", ".join(f"{k} {v}" for k, v in refusals.items()))

# ---------------------------------------------------------------- off: blank once, then silent and asleep
on = bundle("on", 4, 40, [bytes([9, 9, 30]) * 160] * 3, fps=25)
offd = bundle("off", 4, 40, [], fps=0, off=1)
cur = os.path.join(work, "cur")
os.symlink(on, cur)
out = os.path.join(work, "off.pkts"); open(out, "wb").close()
proc = subprocess.Popen([BIN, "--bundle", cur, "--hidraw", out], stderr=subprocess.PIPE, text=True)
time.sleep(1)
before = os.path.getsize(out)
os.unlink(cur); os.symlink(offd, cur)
proc.send_signal(signal.SIGHUP)
time.sleep(1)
after_off = os.path.getsize(out)
time.sleep(3)
idle = os.path.getsize(out)
state = open(f"/proc/{proc.pid}/stat").read().split()[2]
proc.send_signal(signal.SIGTERM)
rc = proc.wait(5)
pk, _ = packets(out)
blank = pk[before // 65:after_off // 65]
model = Model()
for p in pk:
    model.feed(p)
ok = (len(blank) == 4 * 2 and all(not any(p[5:]) for p in blank) and idle == after_off and state == "S" and rc == 0
      and not any(model.lit(z, 0, 40) for z in range(4)))
prop("lights-off-blanks-once", ok, f"{len(blank)} zero packets after switching to off, then {idle - after_off} B in 3 s; state {state}; exit {rc}")

# ---------------------------------------------------------------- a broken bundle is refused and the old one keeps playing
blink = bundle("blink", 4, 40, [bytes([0, 0, 50]) * 160, bytes([0, 50, 0]) * 160], fps=25)
broken = os.path.join(work, "broken"); os.makedirs(broken, exist_ok=True)
open(os.path.join(broken, "lights.bin"), "wb").write(b"ARCL")
os.unlink(cur); os.symlink(blink, cur)
out = os.path.join(work, "refuse.pkts"); open(out, "wb").close()
proc = subprocess.Popen([BIN, "--bundle", cur, "--hidraw", out], stderr=subprocess.PIPE, text=True)
time.sleep(1)
os.unlink(cur); os.symlink(broken, cur)
proc.send_signal(signal.SIGHUP)
time.sleep(0.5)
a = os.path.getsize(out); time.sleep(1); b = os.path.getsize(out)
proc.send_signal(signal.SIGTERM); rc = proc.wait(5)
err = proc.stderr.read()
prop("lights-refused-reload-keeps-playing", "reload refused" in err and b > a and rc == 0,
     f"broken bundle on SIGHUP: refused {'reload refused' in err}, kept sending ({b - a} B in 1 s after), exit {rc}")

# ---------------------------------------------------------------- fewer zones or LEDs after a reload: nothing stays lit
small = bundle("small", 1, 20, [bytes([0, 0, 40]) * 20] * 3, fps=25)
os.unlink(cur); os.symlink(on, cur)
out = os.path.join(work, "shrink.pkts"); open(out, "wb").close()
proc = subprocess.Popen([BIN, "--bundle", cur, "--hidraw", out], stderr=subprocess.PIPE, text=True)
time.sleep(1)
os.unlink(cur); os.symlink(small, cur)
proc.send_signal(signal.SIGHUP)
time.sleep(1)
proc.send_signal(signal.SIGTERM); proc.wait(5)
model = Model()
for p in packets(out)[0]:
    model.feed(p)
stale = [(z, lo, hi) for z, lo, hi in [(0, 20, 40), (1, 0, 40), (2, 0, 40), (3, 0, 40)] if model.lit(z, lo, hi)]
prop("lights-shrink-leaves-nothing-lit", not stale, f"4x40 -> 1x20 bundle: LEDs still showing the old bundle: {stale or 'none'}")

# ---------------------------------------------------------------- a stop signal landing just before the off-mode sleep
os.unlink(cur); os.symlink(offd, cur)
out = os.path.join(work, "race.pkts"); open(out, "wb").close()
env = dict(os.environ, LD_PRELOAD=SHIM)
proc = subprocess.Popen([BIN, "--bundle", cur, "--hidraw", out], stderr=subprocess.PIPE, text=True, env=env)
try:
    rc = proc.wait(5)
except subprocess.TimeoutExpired:
    rc = "hung"; proc.kill(); proc.wait()
prop("lights-off-stop-not-lost", rc == 0, f"SIGTERM delivered between the stop check and sigsuspend: exit {rc} (hung = waits for another signal)")

# ---------------------------------------------------------------- SIGHUP while waiting for the controller's config reply
master, slave = pty.openpty()
tty.setraw(slave)
dev = os.ttyname(slave)
proc = subprocess.Popen([BIN, "--bundle", on, "--hidraw", dev], stderr=subprocess.PIPE, text=True)
time.sleep(0.3)
proc.send_signal(signal.SIGHUP)
time.sleep(0.2)
reply = bytearray(65); reply[0], reply[1] = 0xEC, 0x30; reply[4 + 0x02] = 4
try:
    os.write(master, bytes(reply))
except OSError:
    pass
time.sleep(1)
alive = proc.poll() is None
os.set_blocking(master, False)
try:
    got = os.read(master, 1 << 16)
except OSError:
    got = b""
rc = stop = None
if alive:
    proc.send_signal(signal.SIGTERM)
rc = proc.wait(5)
setup = b"\xec\x52\x53" in got
prop("lights-hup-during-start", alive and setup, f"SIGHUP before the config reply: kept running {alive}, set up the controller {setup}, exit {rc}")

# ---------------------------------------------------------------- SIGHUP at READY (Type=notify: arctl signals an active unit only)
# the notify queue is full, so the player blocks inside its READY send; a SIGHUP there must find the
# handler, not end the player, and not lose READY
from notify_hold import HeldNotify, caught

held = HeldNotify(os.path.join(work, "notify"))
os.unlink(cur); os.symlink(on, cur)
out = os.path.join(work, "ready.pkts"); open(out, "wb").close()
proc = subprocess.Popen([BIN, "--bundle", cur, "--hidraw", out], stderr=subprocess.PIPE, text=True,
                        env=dict(os.environ, NOTIFY_SOCKET=held.path))
time.sleep(1)
waiting = proc.poll() is None and os.path.getsize(out) == 0
hup, term = caught(proc.pid) if proc.poll() is None else (False, False)
proc.send_signal(signal.SIGHUP)
time.sleep(0.3)
survived = proc.poll() is None
msgs = held.release()
time.sleep(1)
alive = proc.poll() is None
sent = os.path.getsize(out)  # a constant bundle: its first frame, then nothing until the 5 s refresh
if alive:
    proc.send_signal(signal.SIGTERM)
rc = proc.wait(5)
prop("lights-hup-at-ready", held.full and waiting and hup and term and survived and msgs == [b"READY=1"] and alive and sent > 0 and rc == 0,
     f"notify queue full {held.full}; blocked in its READY send, nothing sent yet {waiting}, SIGHUP/SIGTERM handled {hup}/{term}; "
     f"SIGHUP there: survived {survived}, sent {msgs} (want READY=1 once), running {alive}, then sent {sent} B, exit {rc}")

sys.exit(1 if failures else 0)

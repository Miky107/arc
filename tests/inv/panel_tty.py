"""arc-panel against a pseudo-terminal standing in for the HONGTAI panel (run as root in the test container).

    python3 panel_tty.py ARC_PANEL SHARE_DIR [ARC_PANEL_ASAN [PROFILE_A PROFILE_B]]

SHARE_DIR holds profiles/{PROFILE_A,PROFILE_B} (default: the fixtures full and dim, which
differ in brightness) and a `current` link. Prints one PASS/FAIL line per property.
With PP set (tests/inv/panel_props.c built) and profiles/strip90 and strip270 present, the
428x142 strip fixtures also run against a fake 428x142 screen, their frames decoded by libjpeg.
"""
import fcntl, os, pty, signal, struct, subprocess, sys, termios, threading, time, tty

BIN, SHARE = sys.argv[1], sys.argv[2]
A, B = sys.argv[4:6] if len(sys.argv) > 5 else ("full", "dim")
failures = 0


def prop(name, ok, detail):
    global failures
    print(f"{'PASS' if ok else 'FAIL'} {name} {detail}", flush=True)
    failures += 0 if ok else 1


class Panel:
    """A fake panel on a pty master: parses what arc-panel writes, optionally answers device info."""

    def __init__(self, answer=True, answer_delay=0.0, on_info=None, size=(2400, 1080), on=True, answer_after_restart=True,
                 ignore_off=False, no_display_key=False, off_needs=None, raw=0):
        self.master, self.slave = pty.openpty()
        tty.setraw(self.slave)
        self.path = os.ttyname(self.slave)
        self.answer, self.answer_delay, self.on_info = answer, answer_delay, on_info
        self.size, self.on, self.answer_after_restart = size, on, answer_after_restart
        self.ignore_off, self.no_display_key = ignore_off, no_display_key  # firmware unlike fw 3.4: 0x14 ignored; info without diplay_on
        self.off_needs, self.live, self.framed = off_needs, False, False  # off_needs "live" / "frame": 0x14 taken only then
        self.raw = raw  # a raw-pixel screen: a frame is exactly raw bytes, no length, no checksum
        self.events = []  # (time, kind, detail)
        self.jpegs, self.last_jpeg = [], b""  # the first few images and the latest, for decoding
        self.buf = b""
        self.done = False
        threading.Thread(target=self.reader, daemon=True).start()

    def info(self):
        """Device info as fw 3.4 sends it: a control frame whose payload is JSON."""
        disp = "" if self.no_display_key else ',"diplay_on":%s' % ("true" if self.on else "false")
        j = ('{"cmd":"info","data":{"uid":"TEST","width":%d,"height":%d%s,"brightness":80}}' % (*self.size, disp)).encode()
        f = b"\x55\xaa" + struct.pack("<H", len(j) + 7) + b"\x06" + j
        return f + struct.pack("<H", sum(f) & 0xFFFF)

    def reader(self):
        while not self.done:
            try:
                chunk = os.read(self.master, 1 << 16)
            except OSError:
                time.sleep(0.01)
                continue
            if not chunk:
                time.sleep(0.01)
                continue
            self.buf += chunk
            self.parse(time.monotonic())

    def parse(self, now, eof=False):
        b = self.buf
        while b:
            if b[:2] == b"\x55\xaa":
                if len(b) < 4:
                    break
                ln = b[2] | b[3] << 8
                if len(b) < ln:
                    break
                key, payload = b[4], b[5:ln - 2]
                ok = sum(b[:ln - 2]) & 0xFFFF == (b[ln - 2] | b[ln - 1] << 8)
                self.events.append((now, "ctl", (key, bytes(payload), ok)))
                if key == 0x01:  # restart: fw 3.4 comes back answering, display on
                    self.on, self.answer = True, self.answer_after_restart
                if key == 0x11:
                    self.live = True
                if key == 0x14 and not self.ignore_off and {"live": self.live, "frame": self.framed}.get(self.off_needs, True):
                    self.on = False  # screen off: fw 3.4 then answers device info with the display off
                if key == 0x06:
                    if self.on_info:
                        self.on_info()
                    if self.answer:
                        threading.Timer(self.answer_delay, lambda: os.write(self.master, self.info())).start()
                b = b[ln:]
            elif b[:4] == b"\xff\xd9\xff\xd9":
                if len(b) >= 8 and b[4:8] == b"\0\0\0\0":
                    self.events.append((now, "clear", None)); b = b[8:]
                    self.live = self.framed = False
                elif len(b) >= 6 or (eof and len(b) == 4):
                    self.events.append((now, "abort", None)); b = b[4:]
                else:
                    break
            elif self.raw:
                if len(b) < self.raw:
                    break
                self.events.append((now, "img", (self.raw, True)))
                self.framed = self.framed or self.live
                self.last_jpeg = bytes(b[:self.raw])
                b = b[self.raw:]
            else:
                if len(b) < 4:
                    break
                (n,) = struct.unpack_from("<I", b)
                if n > 300 * 1024:
                    self.events.append((now, "garbage", b[:16].hex())); b = b""
                    break
                if len(b) < 6 + n:
                    break
                ok = sum(b[:4 + n]) & 0xFFFF == (b[4 + n] | b[5 + n] << 8)
                self.events.append((now, "img", (n, ok)))
                self.framed = self.framed or self.live
                self.last_jpeg = bytes(b[4:4 + n])
                if len(self.jpegs) < 3:
                    self.jpegs.append(self.last_jpeg)
                b = b[6 + n:]
        self.buf = b

    def finish(self):
        time.sleep(0.3)
        self.parse(time.monotonic(), eof=True)
        self.done = True

    def kinds(self):
        return [(k, d[0] if k == "ctl" else None) for _, k, d in self.events]

    def wait_for(self, pred, timeout):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if pred(self):
                return True
            time.sleep(0.02)
        return False


def images(p):
    return sum(1 for _, k, _ in p.events if k == "img")


def start(port, *extra):
    return subprocess.Popen([BIN, "run", "--bundle", f"{SHARE}/current/panel", "--port", port, *extra],
                            stderr=subprocess.PIPE, text=True)


def stop(proc, sig=signal.SIGTERM, timeout=10):
    if proc.poll() is None:
        proc.send_signal(sig)
    try:
        proc.wait(timeout)
    except subprocess.TimeoutExpired:
        proc.kill(); proc.wait()
        return "hung"
    return proc.returncode


def use(profile):
    tmp = f"{SHARE}/.cur.tmp"
    os.symlink(f"profiles/{profile}", tmp)
    os.replace(tmp, f"{SHARE}/current")


# ---------------------------------------------------------------- screen off on stop
p = Panel()
proc = start(p.path)
p.wait_for(lambda p: images(p) >= 3, 15)
rc = stop(proc)
p.finish()
tail = p.events[-2:]
ok = (rc == 0 and len(tail) == 2 and tail[0][1] == "abort" and tail[1][1] == "ctl" and tail[1][2] == (0x14, b"\0\0", True))
prop("stop-screen-off", ok, f"exit {rc}; last two writes {[(k, d) for _, k, d in tail]} (want abort FF D9 FF D9, then 0x14 [0,0] with a valid checksum)")

p = Panel()
proc = start(p.path, "--keep-on-exit")
p.wait_for(lambda p: images(p) >= 3, 15)
rc = stop(proc)
p.finish()
ok = rc == 0 and p.events[-1][1] == "clear" and not any(k == "ctl" and d[0] == 0x14 for _, k, d in p.events)
prop("keep-on-exit-no-screen-off", ok, f"exit {rc}; last write {p.events[-1][1]}; 0x14 sent: {any(k == 'ctl' and d[0] == 0x14 for _, k, d in p.events)}")

# ---------------------------------------------------------------- find and wake the panel
def run_until_frames(p, secs=30):
    t0 = time.monotonic()
    proc = start(p.path)
    came = p.wait_for(lambda p: images(p) >= 3, secs)
    alive = proc.poll() is None
    stop(proc)
    p.finish()
    return came, alive, sum(1 for k in p.kinds() if k == ("ctl", 0x01)), time.monotonic() - t0

p = Panel(on=False)  # left dark by a previous screen off: answers, display off
came, alive, restarts, _ = run_until_frames(p)
prop("wake-off-panel-once", came and alive and restarts == 1,
     f"display_on false: {restarts} restart(s) (want 1), then frames {images(p)}, still running {alive}")

p = Panel(answer=False)  # older firmware: a blanked panel answers nothing until restarted
came, alive, restarts, _ = run_until_frames(p)
prop("wake-silent-panel-once", came and alive and restarts == 1,
     f"silent panel: {restarts} restart(s) (want 1), then frames {images(p)}, still running {alive}")

p = Panel(answer=False, answer_after_restart=False)
t0 = time.monotonic()
proc = start(p.path)
try:
    rc = proc.wait(40)
except subprocess.TimeoutExpired:
    rc = "hung"; proc.kill()
el = time.monotonic() - t0
p.finish()
restarts = sum(1 for k in p.kinds() if k == ("ctl", 0x01))
prop("wake-terminates", rc == 1 and el < 25 and restarts == 1,
     f"panel never comes back: exit {rc} after {el:.1f} s with {restarts} restart(s) (bound: 1.3 s + 10 s + 1.3 s + start-up)")

p = Panel(size=(428, 142))  # another HONGTAI screen (arc has a 428x142 strip on the same serial)
proc = start(p.path)
try:
    rc = proc.wait(20)
except subprocess.TimeoutExpired:
    rc = "hung"; proc.kill()
p.finish()
prop("wrong-size-screen-refused", rc == 1 and images(p) == 0 and ("ctl", 0x01) not in p.kinds(),
     f"428x142 screen: exit {rc}, frames {images(p)}, restarts {sum(1 for k in p.kinds() if k == ('ctl', 0x01))}")

# ---------------------------------------------------------------- SIGHUP while starting (device info pending)
sent = []
p = Panel(answer=True, answer_delay=0.4)
proc = None


def hup_on_info():
    if proc and not sent:
        sent.append(time.monotonic())
        proc.send_signal(signal.SIGHUP)


p.on_info = hup_on_info
proc = start(p.path)
got = p.wait_for(lambda p: images(p) >= 3, 20)
alive = proc.poll() is None
rc = stop(proc)
p.finish()
restarts = sum(1 for k in p.kinds() if k == ("ctl", 0x01))
prop("hup-during-start", got and alive and restarts == 0 and bool(sent),
     f"SIGHUP while waiting for device info: running {alive} (exit {rc}), frames {images(p)}, panel restarts sent {restarts}")

# ---------------------------------------------------------------- keepalive cadence under reload churn
p = Panel()
use(A)
proc = start(p.path)
p.wait_for(lambda p: images(p) >= 1, 15)
t_end = time.monotonic() + 12
flip = 0
while time.monotonic() < t_end:
    time.sleep(0.35)
    flip ^= 1
    use(B if flip else A)
    proc.send_signal(signal.SIGHUP)
time.sleep(1)
use(A)
rc = stop(proc)
p.finish()
ka = [t for t, k, d in p.events if k == "ctl" and d[0] == 0x11]
gaps = [b - a for a, b in zip(ka, ka[1:])]
bad_img = sum(1 for _, k, d in p.events if k == "img" and not d[1])
prop("keepalive-under-1.5s", bool(gaps) and max(gaps) < 1.5 and bad_img == 0,
     f"{len(ka)} keepalives over {len(gaps) and ka[-1] - ka[0]:.1f} s with a reload every 0.35 s: max gap {max(gaps) if gaps else 0:.3f} s, "
     f"mean {sum(gaps) / max(1, len(gaps)):.3f} s; {images(p)} frames, {bad_img} bad checksums")

# ---------------------------------------------------------------- reload churn under AddressSanitizer, with refused reloads
if len(sys.argv) > 3:
    BIN = sys.argv[3]
    os.makedirs(f"{SHARE}/profiles/broken/panel", exist_ok=True)
    open(f"{SHARE}/profiles/broken/panel/panel.bin", "wb").write(b"ARCPxx")
    p = Panel()
    use(A)
    proc = subprocess.Popen([BIN, "run", "--bundle", f"{SHARE}/current/panel", "--port", p.path],
                            stderr=subprocess.PIPE, text=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
    p.wait_for(lambda p: images(p) >= 1, 20)
    order = [B, "broken", A, "broken", "broken", B, A]
    t_end = time.monotonic() + 10
    k = 0
    while time.monotonic() < t_end:
        use(order[k % len(order)]); k += 1
        proc.send_signal(signal.SIGHUP)
        time.sleep(0.2)
        if k % 5 == 0:  # two signals back to back: one lands while the first reload runs
            proc.send_signal(signal.SIGHUP)
    use("broken"); proc.send_signal(signal.SIGHUP); time.sleep(1)
    n_before = images(p)
    time.sleep(1)
    alive = proc.poll() is None
    rc = stop(proc)
    p.finish()
    err = proc.stderr.read()
    refused, reloaded = err.count("reload refused"), err.count("reloaded ")
    bad = sum(1 for _, k_, d in p.events if k_ == "img" and not d[1])
    prop("reload-churn-asan", alive and rc == 0 and refused > 0 and reloaded > 0 and bad == 0 and images(p) > n_before
         and "AddressSanitizer" not in err,
         f"{k} reloads in 10 s ({reloaded} applied, {refused} refused and kept the old bundle), frames kept flowing after a refusal: "
         f"{images(p) > n_before}, {bad} bad checksums, ASan reports: {err.count('AddressSanitizer')}, exit {rc}")
    # each applied reload sets the new profile's brightness (panel.bin byte 8: ARCP, version, fps, brightness);
    # refused ones send nothing
    level = {n: open(f"{SHARE}/profiles/{n}/panel/panel.bin", "rb").read()[8] for n in (A, B)}
    want = [level[B] if f"/{B}/" in l else level[A] for l in err.splitlines() if l.startswith("reloaded ")]
    got = [d[1][0] for _, k_, d in p.events if k_ == "ctl" and d[0] == 0x03][1:]
    prop("reload-sets-brightness", got == want and len(want) > 0 and level[A] != level[B],
         f"brightness after each applied reload {got[:8]}{'...' if len(got) > 8 else ''} matches the profiles loaded: {got == want}; "
         f"{A} {level[A]}, {B} {level[B]} (must differ: {level[A] != level[B]})")
    use(A)

# ---------------------------------------------------------------- another device: the 428x142 strip
# The bundle names the device (USB id, reported size, framebuffer, rotation); the player has
# no device constants. Proven here on a fake port only: the real strip is unchecked.
PP = os.environ.get("PP")
if PP and all(os.path.isdir(f"{SHARE}/profiles/{n}") for n in ("strip90", "strip270")):
    def decoded(jpegs):
        out = []
        for j in jpegs:
            path = f"{SHARE}/.frame.jpg"
            open(path, "wb").write(j)
            out.append(subprocess.run([PP, "decode", path], capture_output=True, text=True).stdout.strip())
        return out

    for n in ("strip90", "strip270"):
        use(n)
        p = Panel(size=(428, 142))
        proc = start(p.path)
        came = p.wait_for(lambda p: images(p) >= 3, 15)
        alive = proc.poll() is None
        rc = stop(proc)
        p.finish()
        sizes = decoded(p.jpegs)
        bad = sum(1 for _, k_, d in p.events if k_ == "img" and not d[1])
        prop(f"strip-plays-{n}", came and alive and rc == 0 and bad == 0 and sizes and all(x == "142 428 0" for x in sizes),
             f"fake 428x142 screen: {images(p)} frames, {bad} bad checksums, decoded (width height warnings) {sizes}, exit {rc}")

    use("strip90")
    p = Panel()  # the 6.67-inch panel answers 2400x1080: not the strip the bundle names
    proc = start(p.path)
    try:
        rc = proc.wait(20)
    except subprocess.TimeoutExpired:
        rc = "hung"; proc.kill()
    p.finish()
    prop("strip-wrong-size-screen-refused", rc == 1 and images(p) == 0,
         f"strip bundle on a 2400x1080 screen: exit {rc}, frames {images(p)}")

    p = Panel(size=(428, 142))
    proc = start(p.path)
    p.wait_for(lambda p: images(p) >= 3, 15)
    use(A)  # a bundle for the 6.67-inch panel
    proc.send_signal(signal.SIGHUP)
    n_before = images(p)
    time.sleep(1.5)
    alive = proc.poll() is None
    rc = stop(proc)
    p.finish()
    err = proc.stderr.read()
    sizes = decoded([p.last_jpeg])
    prop("reload-other-device-refused", alive and rc == 0 and "reload refused: the bundle is for another device" in err
         and images(p) > n_before and sizes == ["142 428 0"],
         f"SIGHUP onto {A} while playing strip90: refused {'reload refused: the bundle is for another device' in err}, "
         f"frames kept flowing {images(p) > n_before}, the last decoded {sizes}, exit {rc}")
    use(A)

# ---------------------------------------------------------------- idle screens, the off step, shutdown order
LOCK = f"{SHARE}/.screens.lock"


def ctl(p, key):
    return [t for t, k, d in p.events if k == "ctl" and d[0] == key]


def first(p, kind):
    return next((t for t, k, _ in p.events if k == kind), None)


def run_on(port, *extra):
    return subprocess.Popen([BIN, "run", "--bundle", f"{SHARE}/current/panel", "--port", port, "--lock", LOCK, *extra],
                            stderr=subprocess.PIPE, text=True)


def off(*args):
    r = subprocess.run([BIN, "off", "--lock", LOCK, *args], capture_output=True, text=True, timeout=120)
    return r.returncode, r.stderr


def tail_kinds(p, n):
    return [(k, d[0]) if k == "ctl" else (k, None) for _, k, d in p.events[-n:]]


use(A)
a, b = Panel(), Panel(size=(428, 142))  # the screen the bundle names, and another HONGTAI screen nothing drives
proc = run_on(a.path, "--other", b.path)
came = a.wait_for(lambda p: images(p) >= 3, 20)
rc = stop(proc)
a.finish(); b.finish()
live = ctl(a, 0x11)
ok = (came and rc == 0 and len(ctl(b, 0x14)) == 1 and images(b) == 0 and not ctl(b, 0x11) and not ctl(b, 0x01)
      and ("abort", None) in tail_kinds(b, 6) and live and ctl(b, 0x14)[0] < live[0]
      and len(ctl(a, 0x14)) == 1 and ctl(a, 0x14)[0] > first(a, "img"))
prop("idle-screen-off-at-start", ok,
     f"other screen: 0x14 sent {len(ctl(b, 0x14))} time(s) (want 1, before live mode on the driven one: "
     f"{bool(live and ctl(b, 0x14) and ctl(b, 0x14)[0] < live[0])}), frames {images(b)}, 0x11 {len(ctl(b, 0x11))}, 0x01 {len(ctl(b, 0x01))}; "
     f"driven screen: frames {images(a)}, 0x14 only at stop {len(ctl(a, 0x14)) == 1}, exit {rc}")

a, b = Panel(), Panel(size=(428, 142))
proc = run_on(a.path, "--other", b.path, "--keep-others")
came = a.wait_for(lambda p: images(p) >= 3, 20)
rc = stop(proc)
a.finish(); b.finish()
prop("keep-others-leaves-them", came and rc == 0 and not b.events,
     f"--keep-others: the other screen got {len(b.events)} writes (want 0); driven frames {images(a)}, exit {rc}")

a, b = Panel(), Panel()  # b is driven by a second player
pb = run_on(b.path, "--keep-others")
b.wait_for(lambda p: images(p) >= 3, 20)
pa = run_on(a.path, "--other", b.path)
came = a.wait_for(lambda p: images(p) >= 3, 20)
n_b = images(b)
time.sleep(1)
flowing = images(b) > n_b
rc_a, rc_b = stop(pa), stop(pb)
a.finish(); b.finish()
err = pa.stderr.read()
b_off = ctl(b, 0x14)
last_b_img = max((t for t, k, _ in b.events if k == "img"), default=0)
stray = sum(1 for t, k, _ in b.events if k == "clear" and first(b, "img") and t > first(b, "img"))
prop("idle-skips-driven-screen", came and flowing and len(b_off) == 1 and b_off[0] > last_b_img and stray == 0 and "driven by a player" in err,
     f"another player's screen: 0x14 {len(b_off)} (only its own player's at stop), its frames kept flowing {flowing}, "
     f"clear sequences from the other player {stray}, said 'driven by a player' {'driven by a player' in err}; exits {rc_a}, {rc_b}")

# shutdown: the system step (arc-panel off --usb ..., or --screen here) runs while the player may still
# run (it must leave the driven screen alone) and again after the player stopped (it turns everything off);
# in either order every screen ends dark and nothing is drawn after a screen's 0x14
a, b = Panel(), Panel(size=(428, 142))
proc = run_on(a.path, "--keep-others")
a.wait_for(lambda p: images(p) >= 3, 20)
rc1, err1 = off("--screen", a.path, "--screen", b.path)
n = images(a)
time.sleep(0.6)
flowing = images(a) > n
a_off_during = len(ctl(a, 0x14))
rc = stop(proc)
rc2, err2 = off("--screen", a.path, "--screen", b.path)
a.finish(); b.finish()
last_ctl = lambda p: next((d[0] for _, k, d in reversed(p.events) if k == "ctl" and d[0] != 0x06), None)
a14 = ctl(a, 0x14)
drawn_after = sum(1 for t, k, _ in a.events if k == "img" and a14 and t > a14[0])
prop("shutdown-off-order", rc1 == 0 and rc2 == 0 and rc == 0 and a_off_during == 0 and flowing and len(a14) == 2
     and len(ctl(b, 0x14)) == 2 and last_ctl(a) == 0x14 and last_ctl(b) == 0x14 and drawn_after == 0 and images(b) == 0,
     f"off while the player runs: driven screen 0x14 {a_off_during} (want 0), frames kept flowing {flowing}, idle screen off; "
     f"player stopped (exit {rc}), off again: driven screen 0x14 total {len(a14)} (player's + the step's), idle {len(ctl(b, 0x14))}; "
     f"last control on each {last_ctl(a)}, {last_ctl(b)} (want 0x14 = 20), frames after the first 0x14 {drawn_after}; off exits {rc1}, {rc2}")

# flock alone marks a driven screen (root ignores TIOCEXCL, not flock): a holder with only the flock is left alone
b = Panel(size=(428, 142))
holder = os.open(b.path, os.O_RDWR | os.O_NOCTTY)
fcntl.flock(holder, fcntl.LOCK_EX)
rc1, err1 = off("--screen", b.path)
held = len(b.events)
os.close(holder)
rc2, err2 = off("--screen", b.path)
b.finish()
prop("off-honours-flock", rc1 == 0 and held == 0 and "driven by a player" in err1 and rc2 == 0 and len(ctl(b, 0x14)) == 1,
     f"port flocked by another process: {held} writes (want 0), said driven {'driven by a player' in err1}; "
     f"after it let go: 0x14 {len(ctl(b, 0x14))} (want 1); exits {rc1}, {rc2}")


def restart_race(lock):
    """The player restarts its screen (0x01, display off); an off step starts while it waits for the re-enumeration."""
    a = Panel(on=False)
    proc = run_on(a.path, "--keep-others")
    a.wait_for(lambda p: ctl(p, 0x01), 10)
    o = subprocess.Popen([BIN, "off", "--lock", lock, "--screen", a.path], stderr=subprocess.PIPE, text=True)
    came = a.wait_for(lambda p: images(p) >= 3, 30)
    o_rc = o.wait(60)
    alive = proc.poll() is None
    rc = stop(proc)
    a.finish()
    return a, came, alive, o_rc, o.stderr.read(), rc


a, came, alive, o_rc, o_err, rc = restart_race(LOCK)
early = [t for t in ctl(a, 0x14) if t < (first(a, "img") or 1e18)]
a2, came2, alive2, _, _, rc2 = restart_race(f"{SHARE}/.another.lock")  # control: the step does not share the lock
early2 = [t for t in ctl(a2, 0x14) if t < (first(a2, "img") or 1e18)]
prop("off-waits-for-restart", came and alive and not early and "driven by a player" in o_err and o_rc == 0
     and early2 and not came2,
     f"off started after the player's 0x01: 0x14 before the first frame {len(early)} (want 0), frames {images(a)}, "
     f"off said 'driven' {'driven by a player' in o_err} (exit {o_rc}); control without the shared lock: 0x14 early {len(early2)}, "
     f"player found its screen {came2} (exit {rc2}: the race the lock closes)")

# ---------------------------------------------------------------- the off step says why; info is read only
def off_case(**kw):
    q = Panel(size=(428, 142), **kw)
    rc, err = off("--screen", q.path)
    q.finish()
    return q, rc, err.strip()


cases = {}
q, rc, err = off_case()
cases["off"] = (rc == 0 and "screen off (answers display off after 0x14 alone)" in err and not ctl(q, 0x11) and not images(q), rc, err)
q, rc, err = off_case(answer=False); cases["silent"] = (rc == 0 and "no answer to device info after 0x14 alone" in err, rc, err)
q, rc, err = off_case(ignore_off=True)
cases["still-on"] = (rc == 1 and "still answers display on (1 step, 0x14 alone; no frames drawn: it reports 428x142, not a --frames size)" in err
                     and '"diplay_on":true' in err and '"width":428' in err and len(ctl(q, 0x14)) == 1 and not ctl(q, 0x11) and images(q) == 0, rc, err)
q, rc, err = off_case(no_display_key=True)
cases["no-key"] = (rc == 1 and "names no display state (1 step, 0x14 alone; no frames drawn" in err and '"height":142' in err, rc, err)
rc, err = off("--screen", f"{SHARE}/no-such-tty"); err = err.strip()
cases["no-port"] = (rc == 1 and "cannot open it (open: No such file or directory)" in err, rc, err)
prop("off-says-why", all(v[0] for v in cases.values()),
     "; ".join(f"{k}: {'ok' if v[0] else 'WRONG'} rc {v[1]} '{v[2] if not v[0] else v[2][:150]}'" for k, v in cases.items()))

# ---------------------------------------------------------------- no fake off: black frames only where they end in a real off
# A screen that ignores 0x14 (the strip on arc) must never be left showing drawn black as a fake off. The off
# step draws only on a screen that reports a --frames size (the 6.67-inch panel, proven to go off after them);
# the idle step at a player's start never draws.
nf = {}
q, rc, err = off_case(off_needs="frame")  # would go off after frames, but 428x142 is not listed: nothing drawn
nf["unlisted"] = (rc == 1 and images(q) == 0 and not ctl(q, 0x11) and len(ctl(q, 0x14)) == 1
                  and "no frames drawn: it reports 428x142, not a --frames size" in err, rc, err)
q = Panel(size=(428, 142), off_needs="live")  # live mode alone is no longer a step: it never ended in an off
rc, err = off("--screen", q.path); q.finish()
nf["live-not-a-step"] = (rc == 1 and not ctl(q, 0x11) and images(q) == 0, rc, err.strip())
q = Panel(size=(428, 142), off_needs="frame")
rc, err = off("--screen", q.path, "--frames", "428x142"); q.finish(); err = err.strip()
frames = decoded(q.jpegs) if "decoded" in globals() else ["428 142 0"] * 3  # libjpeg, when PP is built
nf["listed"] = (rc == 0 and "answers display off after live mode and black frames, then 0x14 (428x142)" in err and images(q) == 3
                and frames == ["428 142 0"] * 3 and len(ctl(q, 0x14)) == 2, rc, f"{err} decoded {frames}")
q = Panel(size=(428, 142), ignore_off=True)
rc, err = off("--screen", q.path, "--frames", "2400x1080"); q.finish()
nf["ignores-off"] = (rc == 1 and images(q) == 0 and not ctl(q, 0x11) and [k for k, _ in q.kinds()] == ["clear", "abort", "ctl", "ctl"], rc, err.strip())
use(A)
a, b = Panel(), Panel(size=(428, 142), ignore_off=True)  # a player's idle step on a screen that ignores 0x14
proc = run_on(a.path, "--other", b.path)
came = a.wait_for(lambda p: images(p) >= 3, 20)
rc = stop(proc); a.finish(); b.finish()
nf["idle-step"] = (came and rc == 0 and images(b) == 0 and not ctl(b, 0x11) and len(ctl(b, 0x14)) == 1, rc, f"other screen: {b.kinds()}")
prop("off-no-fake-off", all(v[0] for v in nf.values()),
     "; ".join(f"{k}: {'ok' if v[0] else 'WRONG'} rc {v[1]} '{v[2] if not v[0] else v[2][:120]}'" for k, v in nf.items()))

# ---------------------------------------------------------------- off --retry (the boot step): try again, yield to a player
# A screen not off after a round is tried again with the same sequence, the lock released in between; one that
# goes off later ends it as off (exit 0), one a player takes meanwhile as driven (exit 0, nothing more sent to
# it), one that never goes off fails after the bound. No new kind of write: the rounds are the same sequence.
rt = {}
q = Panel(ignore_off=True)  # the panel at +2.8 s: still answers display on after both steps
def takes_later():
    if q.wait_for(lambda p: len(ctl(p, 0x14)) >= 2, 20):
        q.ignore_off = False
threading.Thread(target=takes_later, daemon=True).start()
rc, err = off("--screen", q.path, "--frames", "2400x1080", "--retry", "20"); q.finish()
kinds = {k for _, k, _ in q.events}
rt["goes-off-later"] = (rc == 0 and "trying again in 2 s" in err and "screen off" in err.splitlines()[-1] and len(ctl(q, 0x14)) >= 3
                        and kinds <= {"clear", "abort", "ctl", "img"} and all(d[0] in (0x06, 0x11, 0x14) for _, k, d in q.events if k == "ctl"), rc, err.strip())
q = Panel(size=(428, 142), ignore_off=True)
hfd = []
def player_takes():
    if q.wait_for(lambda p: len(ctl(p, 0x14)) >= 1, 20):
        time.sleep(0.5)
        fd = os.open(q.path, os.O_RDWR | os.O_NOCTTY); fcntl.flock(fd, fcntl.LOCK_EX); hfd.append(fd)
threading.Thread(target=player_takes, daemon=True).start()
rc, err = off("--screen", q.path, "--frames", "2400x1080", "--retry", "20")
n1 = len(q.events); time.sleep(0.5); q.finish()
for fd in hfd:
    os.close(fd)
rt["player-takes-it"] = (rc == 0 and "driven by a player" in err.splitlines()[-1] and len(ctl(q, 0x14)) == 1 and images(q) == 0, rc, err.strip())
q = Panel(size=(428, 142), ignore_off=True)
t0 = time.monotonic(); rc, err = off("--screen", q.path, "--frames", "2400x1080", "--retry", "3"); el = time.monotonic() - t0; q.finish()
rt["never-off-bounded"] = (rc == 1 and len(ctl(q, 0x14)) == 2 and images(q) == 0 and el < 10 and "still answers display on" in err.splitlines()[-1]
                           and "trying again" not in err.splitlines()[-1], rc, f"{el:.1f} s: {err.strip()}")
prop("off-retry", all(v[0] for v in rt.values()),
     "; ".join(f"{k}: {'ok' if v[0] else 'WRONG'} rc {v[1]} '{v[2] if not v[0] else v[2][:100]}'" for k, v in rt.items()))

# ---------------------------------------------------------------- the strip player: a second arc-panel with the profile's strip bundle
# arc-strip.service: run --bundle current/strip --optional --keep-others. Without a strip design it drives
# nothing; a SIGHUP onto one finds and drives the strip; onto a profile without one it gives the strip back.
if os.path.isdir(f"{SHARE}/profiles/duo/strip"):
    def strip_player(*ports, extra=()):
        args = [BIN, "run", "--bundle", f"{SHARE}/current/strip", "--optional", "--keep-others", "--lock", LOCK]
        for x in ports:
            args += ["--port", x]
        return subprocess.Popen(args + list(extra), stderr=subprocess.PIPE, text=True)

    RAW = 142 * 428 * 2  # duo's strip: rgb565le, framebuffer 142x428

    def raw_ok(f):  # the size, and the red landmark rect at landscape (28, 23): framebuffer row 28, column 141 - 23
        i = 2 * (28 * 142 + 141 - 23)
        return len(f) == RAW and f[i:i + 2] == struct.pack("<H", (255 >> 3) << 11 | (32 >> 2) << 5 | 32 >> 3)

    def held(path):
        try:
            fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        except OSError:  # EBUSY: another process holds it with TIOCEXCL
            return True
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return False
        except OSError:
            return True
        finally:
            os.close(fd)

    use(A)  # full: no strip design
    q = Panel(size=(428, 142), ignore_off=True, raw=RAW)  # as the strip on arc: raw frames; display on after 0x14
    proc = strip_player(q.path)
    time.sleep(1.5)
    idle = (proc.poll() is None, len(q.events), held(q.path))
    use("duo"); proc.send_signal(signal.SIGHUP)
    came = q.wait_for(lambda p: images(p) >= 3, 15)
    sizes = raw_ok(q.last_jpeg)
    n = len(q.events); proc.send_signal(signal.SIGHUP); time.sleep(1)  # the same profile again: reloaded, frames go on
    again = images(q) > 0 and len(q.events) > n
    use(A); proc.send_signal(signal.SIGHUP)
    gone = q.wait_for(lambda p: p.events and p.events[-1][1] == "ctl" and p.events[-1][2][0] == 0x14, 10)
    time.sleep(1.2)
    tail = [(k, d[0] if k == "ctl" else None) for _, k, d in q.events[-2:]]
    n = len(q.events); time.sleep(1); quiet = len(q.events) == n
    released = (gone, tail, quiet, held(q.path), proc.poll() is None)
    use("duo"); proc.send_signal(signal.SIGHUP)
    n_img = images(q)
    back = q.wait_for(lambda p: images(p) >= n_img + 3, 15)
    rc = stop(proc)
    q.finish()
    err = proc.stderr.read()
    ok = (idle == (True, 0, False) and came and sizes and again and "reloaded " in err
          and released == (True, [("abort", None), ("ctl", 0x14)], True, False, True) and back and rc == 0
          and "no bundle at" in err and "screen released after" in err)
    prop("strip-player-optional", ok,
         f"no strip design: running, writes, port held {idle} (want True, 0, False); SIGHUP onto duo: frames {came}, raw 142x428 rgb565le with the landmark {sizes}; "
         f"SIGHUP again: reloaded {'reloaded ' in err} and frames kept flowing {again}; onto {A}: 0x14 sent, last writes, quiet, port held, running "
         f"{released} (want True, abort then 0x14, True, False, True); onto duo again: frames {back}; exit {rc}")

    q = Panel(size=(428, 142), raw=RAW)  # a stop while it waits for a design
    use(A); proc = strip_player(q.path); time.sleep(1)
    t0 = time.monotonic(); rc = stop(proc, timeout=5); el = time.monotonic() - t0
    q.finish()
    prop("strip-player-stops-while-idle", rc == 0 and el < 1 and not q.events, f"SIGTERM while waiting: exit {rc} after {el:.2f} s, writes {len(q.events)}")

    # both players: each drives its own screen, found by the size it reports, and leaves the other's alone
    use("duo")
    a, b = Panel(), Panel(size=(428, 142), raw=RAW)
    ps = strip_player(a.path, b.path)  # tries the 6.67-inch screen first: it answers 2400x1080, not the strip's size
    b_came = b.wait_for(lambda p: images(p) >= 3, 15)
    a_before = sorted({k for _, k, _ in a.events}), [d[0] for _, k, d in a.events if k == "ctl"]
    pa = run_on(a.path, "--other", b.path)
    a_came = a.wait_for(lambda p: images(p) >= 3, 20)
    for pr in (pa, ps):
        pr.send_signal(signal.SIGHUP)  # arctl use signals both
    n_a, n_b = images(a), images(b)
    time.sleep(1.5)
    flowing = images(a) > n_a and images(b) > n_b
    b14 = len(ctl(b, 0x14))
    rc_a, rc_s = stop(pa), stop(ps)
    a.finish(); b.finish()
    ea, es = pa.stderr.read(), ps.stderr.read()
    sz = raw_ok(b.last_jpeg)
    last = lambda p: next((d[0] for _, k, d in reversed(p.events) if k == "ctl" and d[0] != 0x06), None)
    prop("two-players-own-screens", b_came and a_came and a_before == (["clear", "ctl"], [0x06]) and "driven by a player" in ea
         and flowing and b14 == 0 and "reloaded " in ea and "reloaded " in es and sz and rc_a == 0 and rc_s == 0
         and last(a) == 0x14 and last(b) == 0x14,
         f"strip player given both ports: strip frames {b_came} (raw with the landmark {sz}); the 6.67-inch screen got only {a_before} from it (want the clear "
         f"sequence and device info); panel player: frames {a_came}, left the strip alone {'driven by a player' in ea}; both reloaded on SIGHUP "
         f"{'reloaded ' in ea and 'reloaded ' in es}, frames kept flowing {flowing}; 0x14 on the strip while driven {b14}; "
         f"exits {rc_a}, {rc_s}; last control on each {last(a)}, {last(b)} (want 20)")
    use(A)

# ---------------------------------------------------------------- the panel player on a profile whose panel is off
# arc-panel.service: run --optional (current/panel). A profile with [panel] kind = "off" has no panel bundle:
# a SIGHUP onto it stops the panel (abort, then 0x14 [0,0]) and releases the port, nothing else is sent
# (no frame, no 0x11, no restart), the other screen gets nothing more; back onto a designed profile it wakes
# the panel and plays again. Started on the off profile it writes nothing to any screen.
if os.path.isdir(f"{SHARE}/profiles/off") and os.path.isdir(f"{SHARE}/profiles/duo"):
    use(A)
    a, b = Panel(), Panel(size=(428, 142), ignore_off=True, raw=RAW)
    proc = run_on(a.path, "--other", b.path, "--optional")
    came = a.wait_for(lambda p: images(p) >= 3, 20)
    n_b = len(b.events)
    use("off"); proc.send_signal(signal.SIGHUP)
    gone = a.wait_for(lambda p: p.events and p.events[-1][1] == "ctl" and p.events[-1][2][0] == 0x14, 10)
    time.sleep(1.2)
    n_off = len(a.events)
    tail = [(k, d[0] if k == "ctl" else None) for _, k, d in a.events[-2:]]
    last14 = a.events[-1][2] if a.events and a.events[-1][1] == "ctl" else None
    time.sleep(1); quiet = len(a.events) == n_off and len(b.events) == n_b
    state = (gone, tail, last14 == (0x14, b"\0\0", True), quiet, held(a.path), proc.poll() is None, a.on)
    use(A); proc.send_signal(signal.SIGHUP)
    back = a.wait_for(lambda p: sum(1 for _, k, _ in p.events[n_off:] if k == "img") >= 3, 30)
    woke = sum(1 for _, k, d in a.events[n_off:] if k == "ctl" and d[0] == 0x01)
    rc = stop(proc)
    a.finish(); b.finish()
    err = proc.stderr.read()
    use("off")
    c, d = Panel(), Panel(size=(428, 142), raw=RAW)
    p2 = run_on(c.path, "--other", d.path, "--optional")
    time.sleep(1.5)
    fresh = (p2.poll() is None, len(c.events), len(d.events), held(c.path))
    t0 = time.monotonic(); rc2 = stop(p2, timeout=5); el = time.monotonic() - t0
    c.finish(); d.finish()
    use(A)
    ok = (came and state == (True, [("abort", None), ("ctl", 0x14)], True, True, False, True, False) and back and woke == 1
          and rc == 0 and "screen released after" in err and fresh == (True, 0, 0, False) and rc2 == 0 and el < 1)
    prop("panel-player-off-profile", ok,
         f"{A} frames {came}; SIGHUP onto off: 0x14 sent, last writes, 0x14 [0,0] valid, quiet on both screens, port held, running, display on "
         f"{state} (want True, abort then 0x14, True, True, False, True, False); SIGHUP onto {A}: frames {back} after {woke} restart(s) (want 1); exit {rc}; "
         f"started on off: running, writes to panel and strip, port held {fresh} (want True, 0, 0, False); SIGTERM there: exit {rc2} after {el:.2f} s")

q = Panel(size=(428, 142))
r = subprocess.run([BIN, "info", "--screen", q.path], capture_output=True, text=True, timeout=60)
q.finish()
keys = [d[0] for _, k, d in q.events if k == "ctl"]
kinds = sorted({k for _, k, _ in q.events})
holder = Panel(size=(428, 142))
hfd = os.open(holder.path, os.O_RDWR | os.O_NOCTTY); fcntl.flock(hfd, fcntl.LOCK_EX)
r2 = subprocess.run([BIN, "info", "--screen", holder.path], capture_output=True, text=True, timeout=60)
os.close(hfd); holder.finish()
prop("info-read-only", r.returncode == 0 and keys == [0x06, 0x06] and kinds == ["clear", "ctl"] and '"width":428' in r.stderr
     and "device info (0x06 alone, 3 s): " in r.stderr and r2.returncode == 0 and "driven by a player" in r2.stderr and not holder.events,
     f"commands sent {[hex(k) for k in keys]} (want 0x6 twice), kinds {kinds} (want clear and ctl), answer shown {'\"width\":428' in r.stderr}, "
     f"exit {r.returncode}; a held port: {len(holder.events)} writes, said driven {'driven by a player' in r2.stderr}, exit {r2.returncode}")


# ---------------------------------------------------------------- SIGHUP at READY (Type=notify)
# arctl signals only an active unit, and the unit is active from READY=1 on. The notify queue is
# full, so the player blocks inside its READY send: the handlers must already be there, a SIGHUP
# then must not end it nor lose READY, and the profile switched with it is the one it loads.
from notify_hold import HeldNotify, caught

use(A)
p = Panel()
held = HeldNotify(f"{SHARE}/.notify")
proc = subprocess.Popen([BIN, "run", "--bundle", f"{SHARE}/current/panel", "--port", p.path, "--lock", LOCK],
                        stderr=subprocess.PIPE, text=True, env=dict(os.environ, NOTIFY_SOCKET=held.path))
time.sleep(1)
waiting = proc.poll() is None and not p.events
hup, term = caught(proc.pid) if proc.poll() is None else (False, False)
use(B)
proc.send_signal(signal.SIGHUP)
time.sleep(0.3)
survived = proc.poll() is None
msgs = held.release()
came = p.wait_for(lambda p: images(p) >= 3, 20)
time.sleep(0.5)
alive = proc.poll() is None
rc = stop(proc)
p.finish()
use(A)
level = open(f"{SHARE}/profiles/{B}/panel/panel.bin", "rb").read()[8]
bright = [d[1][0] for _, k, d in p.events if k == "ctl" and d[0] == 0x03]
prop("hup-at-ready", held.full and waiting and hup and term and survived and msgs == [b"READY=1"] and came and alive
     and rc == 0 and bright and bright[-1] == level,
     f"notify queue full {held.full}; blocked in its READY send, port untouched {waiting}, SIGHUP/SIGTERM handled {hup}/{term}; "
     f"switched to {B} and SIGHUP there: survived {survived}, sent {msgs} (want READY=1 once), frames {images(p)}, "
     f"brightness {bright} ends at {B}'s {level}, exit {rc}")

sys.exit(1 if failures else 0)

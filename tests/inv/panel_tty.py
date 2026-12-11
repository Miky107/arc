"""arc-panel against a pseudo-terminal standing in for the HONGTAI panel (run as root in the test container).

    python3 panel_tty.py ARC_PANEL SHARE_DIR [ARC_PANEL_ASAN [PROFILE_A PROFILE_B]]

SHARE_DIR holds profiles/{PROFILE_A,PROFILE_B} (default: the fixtures full and dim, which
differ in brightness) and a `current` link. Prints one PASS/FAIL line per property.
With PP set (tests/inv/panel_props.c built) and profiles/strip90 and strip270 present, the
428x142 strip fixtures also run against a fake 428x142 screen, their frames decoded by libjpeg.
"""
import os, pty, signal, struct, subprocess, sys, termios, threading, time, tty

BIN, SHARE = sys.argv[1], sys.argv[2]
A, B = sys.argv[4:6] if len(sys.argv) > 5 else ("full", "dim")
failures = 0


def prop(name, ok, detail):
    global failures
    print(f"{'PASS' if ok else 'FAIL'} {name} {detail}", flush=True)
    failures += 0 if ok else 1


class Panel:
    """A fake panel on a pty master: parses what arc-panel writes, optionally answers device info."""

    def __init__(self, answer=True, answer_delay=0.0, on_info=None, size=(2400, 1080), on=True, answer_after_restart=True):
        self.master, self.slave = pty.openpty()
        tty.setraw(self.slave)
        self.path = os.ttyname(self.slave)
        self.answer, self.answer_delay, self.on_info = answer, answer_delay, on_info
        self.size, self.on, self.answer_after_restart = size, on, answer_after_restart
        self.events = []  # (time, kind, detail)
        self.jpegs, self.last_jpeg = [], b""  # the first few images and the latest, for decoding
        self.buf = b""
        self.done = False
        threading.Thread(target=self.reader, daemon=True).start()

    def info(self):
        """Device info as fw 3.4 sends it: a control frame whose payload is JSON."""
        j = ('{"cmd":"info","data":{"uid":"TEST","width":%d,"height":%d,"diplay_on":%s,"brightness":80}}'
             % (*self.size, "true" if self.on else "false")).encode()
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
                if key == 0x06:
                    if self.on_info:
                        self.on_info()
                    if self.answer:
                        threading.Timer(self.answer_delay, lambda: os.write(self.master, self.info())).start()
                b = b[ln:]
            elif b[:4] == b"\xff\xd9\xff\xd9":
                if len(b) >= 8 and b[4:8] == b"\0\0\0\0":
                    self.events.append((now, "clear", None)); b = b[8:]
                elif len(b) >= 6 or (eof and len(b) == 4):
                    self.events.append((now, "abort", None)); b = b[4:]
                else:
                    break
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

sys.exit(1 if failures else 0)

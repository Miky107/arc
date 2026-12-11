"""Measure one player run inside the linux/amd64 test container (bench/local.sh drives it).

    python3 local_measure.py MODE BIN_DIR PROFILE_DIR SECS [WARMUP]

MODE: panel-file (--port is a regular file), panel-pty (a pty answering device info,
drained like the panel), lights-file (--hidraw is a regular file).
Prints one JSON object: CPU over the window (schedstat ns, the exact on-CPU time; user/sys
split from the tick counters), and memory at the end of the window.

Memory: on this Mac the amd64 container runs under Rosetta, whose own runtime and
translation cache (mapped at and above 0x800000000000) add ~5 MB to VmRSS. `rss_kb`,
`anon_kb` and `file_kb` count only the guest's mappings (start below 0x800000000000,
from /proc/PID/smaps), which on a native x86-64 kernel is every mapping. The player
runs with PR_SET_THP_DISABLE: the Docker VM has transparent huge pages "always", which
fills a 2 MB huge page for the stack; Ubuntu's default is "madvise". `peak_kb` is
the largest guest RSS of samples taken every 0.25 s. VmRSS/VmHWM are kept as reported.
"""
import ctypes, json, os, pty, struct, subprocess, sys, threading, time, tty

mode, bindir, prof, secs = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4])
warmup = float(sys.argv[5]) if len(sys.argv) > 5 else 3.0
HZ = os.sysconf("SC_CLK_TCK")


def snap(pid):
    st = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
    s = {l.split(":")[0]: l.split(":")[1].split()[0] for l in open(f"/proc/{pid}/status") if ":" in l and l.split(":")[1].split()}
    io = {l.split(":")[0]: int(l.split(":")[1]) for l in open(f"/proc/{pid}/io")}
    return dict(ns=int(open(f"/proc/{pid}/schedstat").read().split()[0]), ut=int(st[11]), st=int(st[12]),
                rss=int(s["VmRSS"]), hwm=int(s["VmHWM"]), anon=int(s["RssAnon"]), file=int(s["RssFile"]),
                syscw=io["syscw"], wchar=io["wchar"])


def guest_rss(pid):
    rss = anon = 0
    start = None
    for l in open(f"/proc/{pid}/smaps"):
        f = l.split()
        if "-" in f[0] and len(f) >= 5 and ":" not in f[0]:
            start, name = int(f[0].split("-")[0], 16), (f[5] if len(f) > 5 else "")
        elif f[0] == "Rss:" and start is not None and start < 0x800000000000:
            rss += int(f[1])
        elif f[0] == "Anonymous:" and start is not None and start < 0x800000000000:
            anon += int(f[1])
    return rss, anon


def fake_panel():
    master, slave = pty.openpty()
    tty.setraw(slave)
    j = b'{"cmd":"info","data":{"uid":"BENCH","width":2400,"height":1080,"diplay_on":true,"brightness":80}}'
    f = b"\x55\xaa" + struct.pack("<H", len(j) + 7) + b"\x06" + j
    info = f + struct.pack("<H", sum(f) & 0xFFFF)
    got = [0]

    def drain():
        tail = b""
        while True:
            try:
                c = os.read(master, 1 << 16)
            except OSError:
                return
            got[0] += len(c)
            tail = (tail + c)[-16:]
            if b"\x55\xaa\x07\x00\x06" in tail:  # device info request
                os.write(master, info); tail = b""
    threading.Thread(target=drain, daemon=True).start()
    return os.ttyname(slave), got


env = dict(os.environ, TZ="America/Bogota")
if mode == "panel-file":
    open("/tmp/port.bin", "wb").close()
    cmd = [f"{bindir}/arc-panel", "run", "--bundle", f"{prof}/panel", "--port", "/tmp/port.bin"]
elif mode == "panel-pty":
    port, got = fake_panel()
    cmd = [f"{bindir}/arc-panel", "run", "--bundle", f"{prof}/panel", "--port", port, "--keep-on-exit"]
elif mode == "lights-file":
    open("/tmp/hid.bin", "wb").close()
    cmd = [f"{bindir}/arc-lights", "--bundle", f"{prof}/lights", "--hidraw", "/tmp/hid.bin"]
else:
    sys.exit(f"unknown mode {mode}")

libc = ctypes.CDLL(None, use_errno=True)
p = subprocess.Popen(cmd, env=env, stderr=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                     preexec_fn=lambda: libc.prctl(41, 1, 0, 0, 0))  # PR_SET_THP_DISABLE
time.sleep(warmup)
a = snap(p.pid)
peak, end = 0, time.monotonic() + secs
while time.monotonic() < end:
    peak = max(peak, guest_rss(p.pid)[0])
    time.sleep(0.25)
b = snap(p.pid)
g, ga = guest_rss(p.pid)
p.terminate(); p.wait(10)
print(json.dumps(dict(mode=mode, bin=bindir, secs=secs, cpu_ms_per_s=(b["ns"] - a["ns"]) / 1e6 / secs,
                      user_ticks=b["ut"] - a["ut"], sys_ticks=b["st"] - a["st"], hz=HZ,
                      writes_per_s=(b["syscw"] - a["syscw"]) / secs, bytes_per_s=(b["wchar"] - a["wchar"]) / secs,
                      rss_kb=g, peak_kb=max(peak, g), anon_kb=ga, file_kb=g - ga, vmrss_kb=b["rss"], vmhwm_kb=b["hwm"])))

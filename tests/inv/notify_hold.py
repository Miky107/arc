"""A NOTIFY_SOCKET whose queue is full, so a player blocks inside its READY=1 send.

While it is blocked there it has sent READY as far as it can: a SIGHUP sent then
must find the handler in place (the handlers come first in main) and must not
lose READY (the send is retried after EINTR). Release empties the queue and
returns what the player sent.
"""
import os, socket, time


class HeldNotify:
    def __init__(self, path):
        if os.path.exists(path):
            os.unlink(path)
        self.path = path
        self.rx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.rx.bind(path)
        self.fillers, self.full = [], False
        for _ in range(512):  # each sender also has its own buffer limit: a fresh one refused at once means the queue is full
            s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
            self.fillers.append(s)
            sent = 0
            while True:
                try:
                    s.sendto(b".", socket.MSG_DONTWAIT, path)
                    sent += 1
                except BlockingIOError:
                    break
            if not sent:
                self.full = True
                break

    def release(self, timeout=10):
        """Empty the queue until READY=1 arrives (or the timeout); the player's messages."""
        got, end = [], time.time() + timeout
        self.rx.settimeout(0.2)
        while time.time() < end and b"READY=1" not in got:
            try:
                m = self.rx.recv(64)
            except socket.timeout:
                continue
            if m != b".":
                got.append(m)
        for s in self.fillers:
            s.close()
        self.rx.close()
        os.unlink(self.path)
        return got


def caught(pid):
    """Signals the process has handlers for, from /proc: (SIGHUP, SIGTERM)."""
    with open(f"/proc/{pid}/status") as f:
        cgt = int(next(l for l in f if l.startswith("SigCgt:")).split()[1], 16)
    return bool(cgt & 1 << 0), bool(cgt & 1 << 14)

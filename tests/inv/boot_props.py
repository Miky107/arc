"""Exercise the installed clip uploader against a fake UART only."""
import fcntl
import os
import pty
import select
import struct
import subprocess
import tempfile
from pathlib import Path

master, slave = pty.openpty()
port = os.ttyname(slave)
exe = "out/bin/arc-boot"
info = b'{"width":2400,"height":1080}'


def expect(data):
    while data:
        assert select.select([master], [], [], 6)[0], "serial timeout"
        part = os.read(master, len(data))
        assert part and data.startswith(part), part[:16]
        data = data[len(part):]


def packet(key, body=b""):
    data = struct.pack("<2sHB", b"\x55\xaa", len(body)+7, key) + body
    expect(data + struct.pack("<H", sum(data) & 65535))


with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "clip"
    clip = bytes(range(256)) * 16 + b"!"
    path.write_bytes(clip)
    fcntl.flock(slave, fcntl.LOCK_EX)
    assert subprocess.run([exe, "info", port], timeout=2).returncode == 1
    fcntl.flock(slave, fcntl.LOCK_UN)
    for op, key, answer in [("info", 0, info), ("start", 0, b'{"width":428}'),
                            ("start", 18, info), ("sleep", 19, info)]:
        args = [exe, op, port] + ([] if op == "info" else [path])
        with subprocess.Popen(args, stdout=subprocess.PIPE) as child:
            expect(bytes.fromhex("ffd9ffd900000000"))
            packet(6)
            os.write(master, answer)
            if key:
                packet(key, struct.pack("<I", len(clip)))
                os.write(master, b"ok")
                for seq, data in enumerate([clip[:4096], clip[4096:]], 1):
                    packet(10, struct.pack("<HH", seq, len(data)) + data)
                packet(6)
                os.write(master, info)
            assert child.wait(timeout=3) == int(answer != info)
            assert not select.select([master], [], [], 0)[0]
print("PASS arc-boot lock, info, wrong width, start and sleep with chunk checksums")

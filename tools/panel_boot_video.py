#!/usr/bin/env python3
"""Upload a start or sleep video to the Jungle Leopard / Hongtai 6.67" panel.

Run on arc with the panel player stopped (it holds the port):
    python3 -I panel_boot_video.py info  PORT
    python3 -I panel_boot_video.py start PORT FILE      # /data/video/start_video.mp4 (0x12)
    python3 -I panel_boot_video.py sleep PORT FILE      # /data/video/sleep_video.mp4 (0x13)
Frames (static analysis, fw 3.6): 55 AA len_le16 key payload sum16_le.
Arm: key 0x12/0x13, payload size_le32. Body: key 0x0A, payload [seq_le16][len_le16][bytes],
seq from 1; the panel closes the file when the byte count reaches size.
Sends only 0x06, 0x12/0x13 and 0x0A. Never 0x0C (OTA).
"""
import fcntl, os, select, sys, termios, time, tty

def frame(key, payload=b""):
    body = b"\x55\xaa" + (len(payload) + 7).to_bytes(2, "little") + bytes([key]) + payload
    return body + (sum(body) & 0xFFFF).to_bytes(2, "little")

def read_all(fd, wait):
    out, end = b"", time.time() + wait
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], max(0, end - time.time()))
        if not r:
            break
        chunk = os.read(fd, 4096)
        if not chunk:
            break
        out += chunk
        end = max(end, time.time() + 0.15)
    return out

def show(label, data):
    txt = data.decode("latin-1")
    print(f"{label}: {len(data)} B  hex={data[:48].hex(' ')}{' ...' if len(data) > 48 else ''}")
    if "{" in txt:
        print("   text:", txt[txt.index("{"):][:400])

def main():
    if len(sys.argv) < 3 or sys.argv[1] not in ("info", "start", "sleep"):
        print(__doc__); return 2
    op, port = sys.argv[1], sys.argv[2]
    fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        print("port is locked by another program (stop arc-panel first)"); return 1
    tty.setraw(fd)
    os.write(fd, bytes([0xFF, 0xD9, 0xFF, 0xD9, 0, 0, 0, 0])); time.sleep(0.3)
    read_all(fd, 0.2)
    os.write(fd, frame(0x06))
    info = read_all(fd, 3)
    show("info", info)
    if b'"width":2400' not in info:
        print("not the 2400x1080 panel (or no answer): stopping"); return 1
    if op == "info":
        return 0
    data = open(sys.argv[3], "rb").read()
    if not data:
        print("empty file: refusing"); return 1
    key = 0x12 if op == "start" else 0x13
    os.write(fd, frame(key, len(data).to_bytes(4, "little")))
    show(f"arm 0x{key:02x} size {len(data)}", read_all(fd, 2))
    seq, off, chunk = 1, 0, 4096
    while off < len(data):
        piece = data[off:off + chunk]
        os.write(fd, frame(0x0A, seq.to_bytes(2, "little") + len(piece).to_bytes(2, "little") + piece))
        termios.tcdrain(fd)
        rep = read_all(fd, 0.05)
        if rep:
            show(f"  after seq {seq}", rep)
        seq += 1; off += chunk
    show("end", read_all(fd, 3))
    os.write(fd, frame(0x06))
    show("info after", read_all(fd, 3))
    print(f"sent {seq - 1} chunks, {len(data)} bytes")
    return 0

if __name__ == "__main__":
    sys.exit(main())

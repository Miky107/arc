#!/bin/sh
# Compare identical, unpaced workloads after make native-test.
# bench/lights.sh OLD_BIN_DIR NEW_BIN_DIR
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cp "$1/arc-lights" "$tmp/base"
cp "$2/arc-lights" "$tmp/candidate"
cp build/native-profiles/full/lights/lights.bin "$tmp/"
COPYFILE_DISABLE=1 tar --no-xattrs -cf - -C "$tmp" base candidate lights.bin |
docker run --rm -i --platform linux/amd64 arc-test:24.04 sh -euc '
cd /tmp && tar xf -
python3 - <<PY
from pathlib import Path
from statistics import median
from subprocess import run, DEVNULL
from os import times
def cpu():
    t = times()
    return t.children_user + t.children_system
samples = {"base": [], "candidate": []}
for i in range(8):
    for exe in list(samples)[::1 if i % 2 else -1]:
        Path(exe+".hid").write_bytes(b"")
        start = cpu()
        run(["./"+exe, "--bundle", ".", "--hidraw", exe+".hid", "--frames", "30000"],
            check=True, stderr=DEVNULL)
        elapsed = cpu() - start
        if i:
            samples[exe].append(round(elapsed, 3))
    assert Path("base.hid").read_bytes() == Path("candidate.hid").read_bytes()
for exe, values in samples.items():
    print(exe, values, "median CPU seconds", median(values))
print("identical bytes", Path("base.hid").stat().st_size)
PY
'

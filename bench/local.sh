#!/bin/sh
# Before/after on this machine, in Docker linux/amd64 (arc itself is not needed).
#
#   bench/local.sh BASE_BIN_DIR CAND_BIN_DIR [ROUNDS] [SECS]
#
# Each BIN_DIR holds arc-panel and arc-lights, and optionally its own profile/
# (a built profile: panel/ and lights/; needed when the two sides read
# different bundle versions); without one, $PROFILE is used (default
# build/test/profiles/full, the fixture tests/run.sh builds). Rounds alternate
# baseline and candidate; each round runs $MODES (default panel-file, panel-pty
# and lights-file; bench/local_measure.py). Prints one JSON line per run,
# then a median table. CPU is schedstat on-CPU time over a fixed wall window
# (the players are paced: 12 panel frames/s, 25 lights frames/s), so equal work.
# RSS is the guest's own mappings (see bench/local_measure.py: Rosetta adds ~5 MB
# of its own on this Mac); VmRSS is printed as the kernel reports it.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
base=$1 cand=$2 rounds=${3:-3} secs=${4:-20}
prof=${PROFILE:-$here/build/test/profiles/full}
modes=${MODES:-panel-file panel-pty lights-file}
[ -f "$prof/panel/panel.bin" ] || { echo "$prof missing: tests/run.sh builds the fixtures (or set PROFILE)" >&2; exit 2; }
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/base" "$tmp/cand"
for v in base cand; do
  eval d=\$$v
  cp "$d"/arc-panel "$d"/arc-lights "$tmp/$v/"
  if [ -d "$d/profile" ]; then cp -R "$d/profile" "$tmp/$v/profile"; else cp -R "$prof" "$tmp/$v/profile"; fi
done
COPYFILE_DISABLE=1 tar --no-xattrs -cf - -C "$tmp" base cand -C "$here" bench/local_measure.py |
docker run --rm -i --platform linux/amd64 arc-test:24.04 sh -euc "
  mkdir -p /w && cd /w && tar -xf -
  for r in \$(seq $rounds); do for v in base cand; do for m in $modes; do
    python3 bench/local_measure.py \$m /w/\$v /w/\$v/profile $secs
  done; done; done" | tee "$tmp/runs.jsonl"
python3 - "$tmp/runs.jsonl" "$modes" <<'PY'
import json, sys, statistics as st
runs = [json.loads(l) for l in open(sys.argv[1])]
print(f"\n{'mode':12} {'side':5} {'cpu ms/s':>9} {'sys %':>6} {'writes/s':>9} {'RSS kB':>7} {'peak kB':>8} {'anon kB':>8} {'file kB':>8} {'VmRSS':>6}")
for m in sys.argv[2].split():
    for side in ("base", "cand"):
        rs = [r for r in runs if r["mode"] == m and r["bin"].endswith(side)]
        med = lambda k: st.median(r[k] for r in rs)
        ticks = sum(r["user_ticks"] + r["sys_ticks"] for r in rs) or 1
        print(f"{m:12} {side:5} {med('cpu_ms_per_s'):9.2f} {100 * sum(r['sys_ticks'] for r in rs) / ticks:6.0f} {med('writes_per_s'):9.1f} "
              f"{med('rss_kb'):7.0f} {max(r['peak_kb'] for r in rs):8.0f} {med('anon_kb'):8.0f} {med('file_kb'):8.0f} {med('vmrss_kb'):6.0f}")
PY

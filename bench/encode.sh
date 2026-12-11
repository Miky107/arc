#!/bin/sh
# Stats-strip CPU and output identity: panel/ at git revision REV against the
# working tree, in Docker linux/amd64 (bench/encode_bench.c).
#
#   bench/encode.sh REV [SECONDS] [ROUNDS]
#
# The panel bundle is $PROFILE/panel (default build/test/profiles/full, the
# fixture tests/run.sh builds); REV reads $BASE_PROFILE/panel when set, for
# a revision that reads an older bundle version.
# Alternates the two builds ROUNDS times (default 5) over SECONDS simulated
# seconds (default 600). Equal hashes mean every encoded stats scan was
# byte-identical between the two.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
rev=$1 secs=${2:-600} rounds=${3:-5}
prof=${PROFILE:-$here/build/test/profiles/full}
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/base/panel" "$tmp/cand"
cp -R "${BASE_PROFILE:-$prof}/panel" "$tmp/base/bundle"; cp -R "$prof/panel" "$tmp/cand/bundle"
git -C "$here" archive "$rev" panel | tar -C "$tmp/base" -xf -
cp -R "$here/panel" "$tmp/cand/"
COPYFILE_DISABLE=1 tar --no-xattrs -cf - -C "$tmp" base cand -C "$here" bench/encode_bench.c |
docker run --rm -i --platform linux/amd64 -e TZ=America/Bogota arc-test:24.04 sh -euc "
  mkdir -p /w && cd /w && tar -xf -
  for v in base cand; do gcc -O2 -w -I\$v/panel -o eb-\$v bench/encode_bench.c -l:libjpeg.a -lm; done
  for r in \$(seq $rounds); do for v in base cand; do printf '%s ' \$v; ./eb-\$v \$v/bundle $secs; done; done" | tee "$tmp/out"
python3 - "$tmp/out" <<'PY'
import json, sys, statistics as st
rows = [(l.split(" ", 1)[0], json.loads(l.split(" ", 1)[1])) for l in open(sys.argv[1])]
for side in ("base", "cand"):
    r = [j for s, j in rows if s == side]
    print(f"{side}: median {st.median(j['ms_per_s'] for j in r):.3f} ms per simulated second "
          f"(min {min(j['ms_per_s'] for j in r):.3f}), {r[0]['encodes']} encodes, hash {r[0]['hash']}")
print("identical output" if len({j["hash"] for _, j in rows}) == 1 else "OUTPUT DIFFERS")
PY

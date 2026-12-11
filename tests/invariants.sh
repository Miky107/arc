#!/bin/sh
# Re-check every invariant in docs/invariants.md. Needs Docker and the built
# profiles (build/profiles/{winter,night,glacier}; `./arctl build` or tests/run.sh makes them).
# Players are compiled from the current sources in a linux/amd64 container.
# Prints one PASS/FAIL line per property and exits 1 if any fails.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
img=arc-test:24.04
if ! docker image inspect "$img" >/dev/null 2>&1; then
  "$here/arctl" bin >/dev/null # makes arc-build:24.04
  printf 'FROM --platform=linux/amd64 arc-build:24.04\nRUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends python3 systemd >/dev/null && rm -rf /var/lib/apt/lists/*\n' \
    | docker build --platform linux/amd64 -q -t "$img" - >/dev/null
fi
for p in winter night glacier; do [ -f "$here/build/profiles/$p/panel/panel.bin" ] || { echo "build/profiles/$p missing: run ./arctl build themes/$p" >&2; exit 2; }; done
out=$(mktemp)
trap 'rm -f "$out"' EXIT
COPYFILE_DISABLE=1 tar --no-xattrs -C "$here" -cf - panel/arc-panel.c lights/arc-lights.c arc/arctl tests/inv build/profiles/winter build/profiles/night build/profiles/glacier |
docker run --rm -i --platform linux/amd64 -e TZ=America/Bogota "$img" sh -euc '
  mkdir -p /w && cd /w && tar -xf -
  F="-O2 -Wall -Wno-unused-parameter -Wno-format-truncation"
  gcc $F -o arc-panel panel/arc-panel.c -l:libjpeg.a -lm
  gcc $F -o arc-lights lights/arc-lights.c
  gcc $F -w -o pp tests/inv/panel_props.c -l:libjpeg.a -lm
  gcc -O1 -g -w -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o ppa tests/inv/panel_props.c -l:libjpeg.a -lm
  gcc -O1 -g -w -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o arc-panel-asan panel/arc-panel.c -l:libjpeg.a -lm
  gcc -shared -fPIC -o late.so tests/inv/late_signal.c -ldl
  chmod +x arc/arctl
  W=build/profiles/winter/panel
  S=/w/share; mkdir -p $S/profiles; cp -R build/profiles/winter build/profiles/night $S/profiles/; ln -sfn profiles/winter $S/current
  run() { "$@" 2>/dev/null | grep -E "^(PASS|FAIL)" || true; }
  run ./pp splice
  run ./pp anim $W
  ./pp size $W 2>/dev/null | grep -E "^(PASS|FAIL)" | sort -u || true
  run ./pp sample
  run ./pp envelope
  if ! ASAN_OPTIONS=detect_leaks=0 ./ppa fuzz $W 3000 1 2> fz.err | grep -E "^(PASS|FAIL)"; then
    echo "FAIL load-refuses-malformed $(grep CASE fz.err | tail -1 | cut -c6-): $(grep -m1 -E "ERROR: AddressSanitizer|runtime error" fz.err | sed "s/^.*ERROR: //;s/ on address.*//") at $(grep -m1 -E "#1 .* in " fz.err | sed "s/.* in //;s|tests/inv/../../||")"
  fi
  run python3 tests/inv/panel_tty.py /w/arc-panel $S /w/arc-panel-asan
  run python3 tests/inv/lights_props.py /w/arc-lights /w/build/profiles/winter/lights/lights.bin /w/late.so /w/build/profiles/glacier/lights/lights.bin
  run sh tests/inv/arctl_props.sh arc/arctl
' | tee "$out"
uv run -q --python '>=3.12' --with 'pillow==13.0.0' python "$here/tests/inv/builder_props.py" | tee -a "$out" || true
uv run -q --python '>=3.12' --with 'pillow==13.0.0' python "$here/tests/inv/layers_props.py" | tee -a "$out" || true
[ -x "$here/arc/arctl" ] && echo "PASS arctl-executable arc/arctl keeps its exec bit, so deploy's scp ships a runnable arctl" | tee -a "$out" \
  || echo "FAIL arctl-executable arc/arctl is not executable: deploy copies it as mode 644 and the profile timers cannot run it" | tee -a "$out"
pass=$(grep -c '^PASS' "$out" || true); fail=$(grep -c '^FAIL' "$out" || true)
echo "invariants: $pass passed, $fail failed"
[ "$fail" = 0 ]

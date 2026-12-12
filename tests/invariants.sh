#!/bin/sh
# Re-check every invariant in docs/invariants.md. Needs Docker and the built
# fixture profiles (build/test/profiles/{full,dim,aurora,sources,strip90,strip270,left,duo,off,marks,rise,orbit} from tests/fixtures/themes; tests/run.sh makes them).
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
for p in full dim aurora sources strip90 strip270 left duo off marks rise orbit; do [ -f "$here/build/test/profiles/$p/manifest.json" ] || { echo "build/test/profiles/$p missing: run tests/run.sh (it stages and builds the fixtures)" >&2; exit 2; }; done
out=$(mktemp)
trap 'rm -f "$out"' EXIT
# A second screen ([strip]) adds <profile>/strip and changes nothing else: duo is full plus a strip.
P=$here/build/test/profiles
d=$(diff -r "$P/full/panel" "$P/duo/panel" 2>&1; diff -r "$P/full/lights" "$P/duo/lights" 2>&1)
if [ -z "$d" ] && [ ! -e "$P/full/strip" ] && [ -f "$P/duo/strip/panel.bin" ] \
   && [ "$(ls "$P/duo" | tr '\n' ' ')" = "lights manifest.json panel strip " ] && grep -q '"strip"' "$P/duo/manifest.json" && ! grep -q '"strip"' "$P/full/manifest.json"; then
  echo "PASS strip-adds-only-strip duo (full plus a [strip]): panel/ and lights/ byte-identical to full's, strip/ added and in the manifest; full (no [strip]) has neither" | tee "$out"
else
  echo "FAIL strip-adds-only-strip duo vs full: ${d:-same panel and lights}; entries $(ls "$P/duo" | tr '\n' ' '); full/strip exists: $([ -e "$P/full/strip" ] && echo yes || echo no)" | tee "$out"
fi
# [panel] kind = "off": no panel bundle (and no preview), the manifest says so, lights off; the panel
# unit runs the player with --optional, so such a profile releases the panel (panel-player-off-profile).
m=$(tr -d ' \n' < "$P/off/manifest.json")
if [ "$(ls "$P/off" | tr '\n' ' ')" = "lights manifest.json " ] && echo "$m" | grep -q '"panel":{"kind":"off"}' \
   && echo "$m" | grep -q '"lights":{"kind":"off"' && [ ! -e "$P/.previews/off.jpg" ] \
   && grep -q '^ExecStart=%h/.local/bin/arc-panel run --optional$' "$here/arc/units/arc-panel.service"; then
  echo "PASS panel-off-builds-no-panel off (full with [panel] kind = \"off\"): only lights/ and the manifest, which says panel off; no preview; arc-panel.service runs the player with --optional" | tee -a "$out"
else
  echo "FAIL panel-off-builds-no-panel off: entries $(ls "$P/off" | tr '\n' ' '); manifest panel $(echo "$m" | grep -o '"panel":{[^}]*}' | head -1); unit $(grep '^ExecStart' "$here/arc/units/arc-panel.service")" | tee -a "$out"
fi
# The lights player before it skipped unchanged windows: frame by frame, the controller must
# show what it showed with this one (lights-same-frames-as-reference).
mkdir -p "$here/build/test/ref"
git -C "$here" show 2fc9f8b:lights/arc-lights.c > "$here/build/test/ref/arc-lights.c"
COPYFILE_DISABLE=1 tar --no-xattrs -C "$here" -cf - panel tools/arc-swap.c lights/arc-lights.c build/test/ref arc/arctl arc/units arc/udev tests/inv build/test/profiles/full build/test/profiles/dim build/test/profiles/aurora build/test/profiles/sources/panel build/test/profiles/strip90/panel build/test/profiles/strip270/panel build/test/profiles/left/panel build/test/profiles/duo/strip build/test/profiles/off build/test/profiles/marks/panel build/test/profiles/rise/panel build/test/profiles/orbit/panel |
docker run --rm -i --platform linux/amd64 -e TZ=America/Bogota "$img" sh -euc '
  mkdir -p /w && cd /w && tar -xf -
  F="-O2 -Wall -Wno-unused-parameter -Wno-format-truncation"
  gcc $F -o arc-panel panel/arc-panel.c -lm
  gcc $F -o arc-lights lights/arc-lights.c
  gcc $F -o arc-lights-ref build/test/ref/arc-lights.c
  gcc $F -w -o pp tests/inv/panel_props.c -l:libjpeg.a -lm
  gcc -O1 -g -w -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o ppa tests/inv/panel_props.c -l:libjpeg.a -lm
  gcc -O1 -g -w -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o arc-panel-asan panel/arc-panel.c -lm
  gcc -shared -fPIC -o late.so tests/inv/late_signal.c -ldl
  chmod +x arc/arctl
  W=build/test/profiles/full/panel
  S=/w/share; mkdir -p $S/profiles; cp -R build/test/profiles/full build/test/profiles/dim $S/profiles/; for t in strip90 strip270; do mkdir -p $S/profiles/$t; cp -R build/test/profiles/$t/panel $S/profiles/$t/; done; ln -sfn profiles/full $S/current
  # duo: full plus a strip design (its panel is full'"'"'s, checked above)
  mkdir -p $S/profiles/duo; cp -R build/test/profiles/full/panel build/test/profiles/duo/strip $S/profiles/duo/
  cp -R build/test/profiles/off $S/profiles/   # panel off: lights and the manifest only
  # a property command that crashes (exit > 1) is a FAIL, not a missing line
  run() { out=$("$@" 2>/dev/null) && rc=0 || rc=$?; printf "%s\n" "$out" | grep -E "^(PASS|FAIL)" || true; [ $rc -le 1 ] || echo "FAIL crashed: $* (exit $rc)"; }
  run ./pp jpeg $W
  run ./pp splice
  run ./pp anim $W
  ./pp size $W 2>/dev/null | grep -E "^(PASS|FAIL)" | sort -u || true
  run ./pp sample
  run ./pp envelope
  run ./pp textfmt glibc
  run ./pp sources build/test/profiles/sources/panel tests/inv/source_paths.txt
  run ./pp graph $W build/test/profiles/sources/panel
  run ./pp graph build/test/profiles/strip270/panel build/test/profiles/strip90/panel -strips
  ./pp size build/test/profiles/sources/panel -sources 2>/dev/null | grep -E "^(PASS|FAIL)" | sort -u || true
  # bars drawn as marks (sprites at the value, repeated marks for the rest)
  run ./pp marks build/test/profiles/marks/panel
  ./pp size build/test/profiles/marks/panel -marks 2>/dev/null | grep -E "^(PASS|FAIL)" | sort -u || true
  # bars that fill upwards and texts that travel with their value
  run ./pp rise build/test/profiles/rise/panel
  ./pp size build/test/profiles/rise/panel -rise 2>/dev/null | grep -E "^(PASS|FAIL)" | sort -u || true
  # rings with a head, texts that follow them, turned fonts
  run ./pp orbit build/test/profiles/orbit/panel
  ./pp size build/test/profiles/orbit/panel -orbit 2>/dev/null | grep -E "^(PASS|FAIL)" | sort -u || true
  # the 428x142 strip, framebuffer 142x428 at rotation 90 and 270 (and left: the stats region first): device geometry from the bundle
  for t in strip90 strip270 left; do
    T=build/test/profiles/$t/panel
    ./pp jpeg $T 2>/dev/null | grep -E "^(PASS|FAIL) jpeg-stats" | sed "s/^\(PASS\|FAIL\) \(jpeg-stats[a-z-]*\)/\1 \2-$t/" || true
    ./pp anim $T 2>/dev/null | grep -E "^(PASS|FAIL)" | sed "s/^\(PASS\|FAIL\) anim-splice/\1 anim-splice-$t/" || true
    ./pp size $T -$t 2>/dev/null | grep -E "^(PASS|FAIL)" | sort -u || true
  done
  # a profile'"'"'s strip bundle, for the strip as arc has it: bare little-endian RGB565 frames
  export VIDEO_BUNDLE=build/test/profiles/strip90/panel; run python3 tests/inv/raw_props.py /w/arc-panel build/test/profiles/duo/strip
  run ./pp orient build/test/profiles/strip90/panel -strip90 188,23,ff2020 180,126,2020ff
  run ./pp orient build/test/profiles/strip270/panel -strip270 200,23,ff2020 192,126,2020ff
  run ./pp orient build/test/profiles/left/panel -left 28,23,ff2020 20,126,2020ff
  if ! ASAN_OPTIONS=detect_leaks=0 ./ppa fuzz $W 3000 1 2> fz.err | grep -E "^(PASS|FAIL)"; then
    echo "FAIL load-refuses-malformed $(grep CASE fz.err | tail -1 | cut -c6-): $(grep -m1 -E "ERROR: AddressSanitizer|runtime error" fz.err | sed "s/^.*ERROR: //;s/ on address.*//") at $(grep -m1 -E "#1 .* in " fz.err | sed "s/.* in //;s|tests/inv/../../||")"
  fi
  ASAN_OPTIONS=detect_leaks=0 ./ppa fuzz build/test/profiles/marks/panel 1500 2 > fzm.out 2> fzm.err || true
  if grep -qE "^(PASS|FAIL)" fzm.out; then grep -E "^(PASS|FAIL)" fzm.out | sed "s/^\(PASS\|FAIL\) load-refuses-malformed/\1 load-refuses-malformed-marks/"
  else echo "FAIL load-refuses-malformed-marks $(grep CASE fzm.err | tail -1 | cut -c6-): $(grep -m1 -E "ERROR: AddressSanitizer|runtime error" fzm.err | sed "s/^.*ERROR: //;s/ on address.*//")"; fi
  ASAN_OPTIONS=detect_leaks=0 ./ppa fuzz build/test/profiles/rise/panel 1500 3 > fzr.out 2> fzr.err || true
  if grep -qE "^(PASS|FAIL)" fzr.out; then grep -E "^(PASS|FAIL)" fzr.out | sed "s/^\(PASS\|FAIL\) load-refuses-malformed/\1 load-refuses-malformed-rise/"
  else echo "FAIL load-refuses-malformed-rise $(grep CASE fzr.err | tail -1 | cut -c6-): $(grep -m1 -E "ERROR: AddressSanitizer|runtime error" fzr.err | sed "s/^.*ERROR: //;s/ on address.*//")"; fi
  ASAN_OPTIONS=detect_leaks=0 ./ppa fuzz build/test/profiles/orbit/panel 1500 3 > fzo.out 2> fzo.err || true
  if grep -qE "^(PASS|FAIL)" fzo.out; then grep -E "^(PASS|FAIL)" fzo.out | sed "s/^\(PASS\|FAIL\) load-refuses-malformed/\1 load-refuses-malformed-orbit/"
  else echo "FAIL load-refuses-malformed-orbit $(grep CASE fzo.err | tail -1 | cut -c6-): $(grep -m1 -E "ERROR: AddressSanitizer|runtime error" fzo.err | sed "s/^.*ERROR: //;s/ on address.*//")"; fi
  export PP=/w/pp; run python3 tests/inv/panel_tty.py /w/arc-panel $S /w/arc-panel-asan full dim
  export REF_LIGHTS=/w/arc-lights-ref; run python3 tests/inv/lights_props.py /w/arc-lights /w/build/test/profiles/full/lights/lights.bin /w/late.so /w/build/test/profiles/aurora/lights/lights.bin
  gcc $F -o arc-swap tools/arc-swap.c
  mkdir staging && touch staging/old
  ./arc-swap staging live && mkdir staging && touch staging/new
  if ./arc-swap staging live && test -f live/new && test -f staging/old &&
     ! ./arc-swap missing live 2>/dev/null && test -f live/new; then
    echo "PASS deploy-exchange first install, exchange and failed install preserve a complete profile"
  else echo "FAIL deploy-exchange"; fi
  run sh tests/inv/arctl_props.sh arc/arctl full dim
' | tee -a "$out"
# the player is shipped against musl: its own formatting and parsing are also checked against musl
docker image inspect arc-musl:3.20 >/dev/null 2>&1 || "$here/arctl" bin >/dev/null
COPYFILE_DISABLE=1 tar --no-xattrs -C "$here" -cf - panel tests/inv/panel_props.c |
docker run --rm -i --platform linux/amd64 arc-musl:3.20 sh -euc '
  mkdir -p /w && cd /w && tar -xf -
  gcc -O2 -w -o pp tests/inv/panel_props.c -l:libjpeg.a -lm
  ./pp textfmt musl 2>/dev/null | grep -E "^(PASS|FAIL)" || true
' | tee -a "$out"
for suite in builder_props layers_props video_cache; do
  { uv run -q --python '>=3.12' --with 'pillow==13.0.0' python "$here/tests/inv/$suite.py" ||
    echo "FAIL $suite exited unsuccessfully"; } | tee -a "$out"
done
(cd "$here" && sh tests/inv/deploy_props.sh || echo "FAIL deploy_props exited unsuccessfully") | tee -a "$out"
[ -x "$here/arc/arctl" ] && echo "PASS arctl-executable arc/arctl keeps its exec bit, so deploy's scp ships a runnable arctl" | tee -a "$out" \
  || echo "FAIL arctl-executable arc/arctl is not executable: deploy copies it as mode 644 and the profile timers cannot run it" | tee -a "$out"
pass=$(grep -c '^PASS' "$out" || true); fail=$(grep -c '^FAIL' "$out" || true)
echo "invariants: $pass passed, $fail failed"
[ "$fail" = 0 ]

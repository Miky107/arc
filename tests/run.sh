#!/bin/sh
# The one command: build everything from source and show behaviour is unchanged.
#   tests/run.sh           check against tests/pin.sha256
#   tests/run.sh --repin   record the current outputs as the pin
# 1. players for linux/amd64; 2. the fixture themes (tests/fixtures/themes: full,
# dim, aurora, sources, strip90, strip270, left; duo: full plus a [strip], not pinned, its panel and
# lights checked equal to full's; off: full with its panel and fans off, not pinned;
# marks: bars drawn as marks, not pinned, checked by its own invariants;
# rise: bars that fill upwards and texts that travel with their value, likewise; orbit: rings with a
# head, texts that follow them and turned fonts, likewise), staged into build/test/fixtures with a test clip made by ffmpeg
# (no network, no real theme); 3. every invariant in Docker
# (tests/invariants.sh: packet replay, panel stream, reloads and refusals, ...);
# 4. byte-for-byte pin of the built bundles and of a frame written by the
# --once path (write_once) with fixed metrics and time.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
cd "$here"
step() { printf '== %s\n' "$*"; }
tests/reference.sh
step "build regressions"; uv run -q --python '>=3.12' --with 'pillow==13.0.0' python tests/inv/build_props.py
step "players";  ./arctl bin >/dev/null
step "reference profiles"; tests/fixtures/stage.sh >/dev/null
for t in full dim aurora sources strip90 strip270 left duo off marks rise orbit; do uv run -q --python '>=3.12' --with pillow==13.0.0 python build/reference/arctl_build.py build/test/fixtures/themes/$t --out build/test/profiles >/dev/null; done
now=$(mktemp); log=$(mktemp); trap 'rm -f "$now" "$log"' EXIT
step "invariants"; tests/invariants.sh > "$log" 2>&1 || { cat "$log"; exit 1; }; tail -1 "$log"
pin=tests/pin.sha256
if [ "$(uname -s)" = Linux ]; then pin=tests/pin.linux.sha256; fi
step "pin $pin"
(cd build/test/profiles && find full dim aurora sources strip90 strip270 left -type f ! -name manifest.json | sort | xargs shasum -a 256) > "$now"
# The frame comes from the sources (glibc, the test image); the shipped static
# player (musl) must produce the same bytes for the same fixed metrics.
COPYFILE_DISABLE=1 tar --no-xattrs -cf - panel tests/inv/panel_props.c build/test/profiles/full/panel out/bin/arc-panel |
docker run --rm -i --platform linux/amd64 -e TZ=America/Bogota arc-test:24.04 sh -euc '
  mkdir -p /w && cd /w && tar -xf -
  gcc -O2 -w -o pp tests/inv/panel_props.c -l:libjpeg.a -lm
  ./pp frame build/test/profiles/full/panel frame.jpg >/dev/null
  out/bin/arc-panel run --bundle build/test/profiles/full/panel --once shipped.jpg --metrics 37.4,54.2,61.0,48.3,12.3,4.5,123.4,0,0,1796958000 --graphs 3 >/dev/null
  cmp -s frame.jpg shipped.jpg || { echo "shipped out/bin/arc-panel renders a different frame than the sources" >&2; exit 1; }
  sha256sum frame.jpg | sed "s/  frame.jpg/  frame (--once path, fixed metrics, graphs --graphs 3)/"' >> "$now"
echo "shipped player: same frame as the sources"
if [ "${1:-}" = --repin ]; then cp "$now" "$pin"; echo "pinned $(wc -l < "$pin") outputs"; exit 0; fi
if diff "$pin" "$now"; then echo "pin: $(wc -l < "$now" | tr -d ' ') outputs identical"; else echo "pin: outputs changed" >&2; exit 1; fi

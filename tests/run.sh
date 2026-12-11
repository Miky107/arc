#!/bin/sh
# The one command: build everything from source and show behaviour is unchanged.
#   tests/run.sh           check against tests/pin.sha256
#   tests/run.sh --repin   record the current outputs as the pin
# 1. players for linux/amd64; 2. the fixture themes (tests/fixtures/themes: full,
# dim, aurora), staged into build/test/fixtures with a test clip made by ffmpeg
# (no network, no real theme); 3. every invariant in Docker
# (tests/invariants.sh: packet replay, panel stream, reloads and refusals, ...);
# 4. byte-for-byte pin of the built bundles and of a frame written by the
# --once path (write_once) with fixed metrics and time.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
cd "$here"
step() { printf '== %s\n' "$*"; }
step "players";  ./arctl bin >/dev/null
step "profiles"; tests/fixtures/stage.sh >/dev/null
for t in full dim aurora; do ./arctl build build/test/fixtures/themes/$t --out build/test/profiles >/dev/null; done
now=$(mktemp); log=$(mktemp); trap 'rm -f "$now" "$log"' EXIT
step "invariants"; tests/invariants.sh > "$log" 2>&1 || { cat "$log"; exit 1; }; tail -1 "$log"
step "pin"
(cd build/test/profiles && find full dim aurora -type f ! -name manifest.json | sort | xargs shasum -a 256) > "$now"
COPYFILE_DISABLE=1 tar --no-xattrs -cf - panel/arc-panel.c tests/inv/panel_props.c build/test/profiles/full/panel |
docker run --rm -i --platform linux/amd64 -e TZ=America/Bogota arc-test:24.04 sh -euc '
  mkdir -p /w && cd /w && tar -xf -
  gcc -O2 -w -o pp tests/inv/panel_props.c -l:libjpeg.a -lm
  ./pp frame build/test/profiles/full/panel frame.jpg >/dev/null
  sha256sum frame.jpg | sed "s/  frame.jpg/  frame (--once path, fixed metrics)/"' >> "$now"
if [ "${1:-}" = --repin ]; then cp "$now" tests/pin.sha256; echo "pinned $(wc -l < tests/pin.sha256) outputs"; exit 0; fi
if diff tests/pin.sha256 "$now"; then echo "pin: $(wc -l < "$now" | tr -d ' ') outputs identical"; else echo "pin: outputs changed" >&2; exit 1; fi

#!/bin/sh
# Stage the fixture themes into build/test/fixtures and make the video they play.
#   tests/fixtures/stage.sh      then: ./arctl build build/test/fixtures/themes/<name> --out build/test/profiles
# The clip is ffmpeg's testsrc2 pattern, encoded losslessly (FFV1), so the test
# needs no network and the repo carries no video. Profiles: full, dim, aurora, sources,
# strip90, strip270 (a 428x142 screen at both rotations), left (strip90 with the stats region first),
# off (full with [panel] kind = "off" and its fans off);
# fx is refused by design (tests/inv/layers_props.py).
set -eu
here=$(cd "$(dirname "$0")/../.." && pwd)
dst=$here/build/test/fixtures
rm -rf "$dst"
mkdir -p "$dst"
cp -R "$here/tests/fixtures/fonts" "$here/tests/fixtures/themes" "$dst/"
ffmpeg -v error -f lavfi -i testsrc2=size=400x360:rate=12:duration=2 -c:v ffv1 -pix_fmt yuv444p \
  -fflags +bitexact -flags:v +bitexact -map_metadata -1 "$dst/themes/full/clip.mkv"
echo "$dst/themes"

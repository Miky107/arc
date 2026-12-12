#!/bin/sh
# Native profiles must pass the actual player check and render a preview.
set -eu
cd "$(dirname "$0")/.."
out=build/native-profiles
[ -f build/test/fixtures/themes/full/clip.mkv ] || tests/fixtures/stage.sh
for name in full dim aurora sources strip90 strip270 left duo off marks rise orbit; do
    ./arctl build "build/test/fixtures/themes/$name" --out "$out" >/dev/null
    test -s "$out/$name/manifest.json"
    if [ "$name" = off ]; then
        test ! -e "$out/$name/panel"
        test ! -e "$out/.previews/$name.jpg"
    else
        test -s "$out/.previews/$name.jpg"
    fi
    # Compare the portable records with the historical builder. Font outlines
    # and curve edges use a different rasterizer, tested by rendering above.
    ref=build/test/profiles/$name
    if [ -f "$ref/manifest.json" ]; then
        for f in "$ref"/*/*.bin; do
            case "$f" in */glyphs.bin|*/rings.bin) continue;; esac
            cmp "$f" "$out/$name/${f#"$ref"/}"
        done
    fi
    echo "PASS native $name"
done
test -s "$out/.previews/duo.strip.jpg"
diff -r "$out/full/panel" "$out/duo/panel"
if ./arctl build build/test/fixtures/themes/fx --out "$out" >build/native-fx.log 2>&1; then
    echo 'Unexpected executable Python theme' >&2
    exit 1
fi
grep -qF effect.py build/native-fx.log
test ! -e build/test/fixtures/themes/fx/ran
echo "PASS native refuses executable theme code"

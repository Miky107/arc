#!/bin/sh
# Smoke test the distributed runtime without a network, toolchain or Python.
set -eu
COPYFILE_DISABLE=1 tar --no-xattrs -cf - out/dist/arc-runtime.tar.gz build/native-profiles/full |
docker run --rm -i --network none --platform linux/amd64 alpine:3.20 sh -euc '
cd /tmp; tar xf -; tar xzf out/dist/arc-runtime.tar.gz
for tool in python python3 gcc cc clang cargo rustc zig docker ffmpeg; do
    if command -v "$tool"; then exit 1; fi
done
export HOME=/tmp/test
arc-runtime/install.sh
bin=$HOME/.local/bin
profile=$HOME/.local/share/arc/profiles/full
mv build/native-profiles/full "$profile"
"$bin/arctl" list
"$bin/arc-panel" check "$profile/panel"
"$bin/arc-panel" run --bundle "$profile/panel" --once frame.jpg
touch hid
"$bin/arc-lights" --bundle "$profile/lights" --hidraw hid --frames 3
test -s frame.jpg
test -s hid
echo "PASS runtime in a toolchain-free container"'

# Check the distributed compiler offline, including fonts, rings and backgrounds.
# Reuse the baked video cache so the test image needs no media tools.
COPYFILE_DISABLE=1 tar --no-xattrs -cf - out/dist/arc-builder.tar.gz build/test/fixtures build/cache/strips-*.bin build/native-profiles |
docker run --rm -i --network none --platform linux/amd64 arc-build:24.04 sh -euc '
cd /tmp; tar xf -; tar xzf out/dist/arc-builder.tar.gz
for tool in python python3 uv; do
    if command -v "$tool"; then exit 1; fi
done
for name in full dim aurora sources strip90 strip270 left duo off marks rise orbit; do
    arc-builder/arctl build "build/test/fixtures/themes/$name" --out packaged >/dev/null
    diff -qr -x manifest.json "build/native-profiles/$name" "packaged/$name"
    echo "PASS packaged builder without Python: $name"
done'

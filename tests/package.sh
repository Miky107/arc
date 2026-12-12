#!/bin/sh
# Linux, extracted archives only. Use an isolated home and regular files for IO.
set -eu
root=$(pwd)
(cd out/dist && sha256sum -c SHA256SUMS)
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
cd "$t"
export HOME="$t/home"
tar xzf "$root/out/dist/arc-runtime.tar.gz"
tar xzf "$root/out/dist/arc-builder.tar.gz"
test ! -e arc-runtime/bin/arc-compile
test ! -e arc-runtime/bin/arc-bake
arc-runtime/install.sh
bin=$HOME/.local/bin
test -x "$bin/arc-boot"
test -s "$HOME/.config/systemd/user/arc-strip.service"
arc-builder/arctl build "$root/tests/fixtures/themes/off" --out profiles >/dev/null
test -f profiles/off/lights/lights.bin
p=$root/build/native-profiles/full
"$bin/arc-panel" check "$p/panel"
"$bin/arc-panel" run --bundle "$p/panel" --once frame.jpg
test -s frame.jpg
touch hid
"$bin/arc-lights" --bundle "$p/lights" --hidraw hid --frames 3
test -s hid
mkdir staged
"$bin/arc-swap" staged live
mkdir staged
touch staged/new
"$bin/arc-swap" staged live
test -f live/new
"$bin/arctl" list
echo 'PASS prebuilt installation, off compiler, panel, HID replay and profile exchange'

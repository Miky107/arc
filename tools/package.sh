#!/bin/sh
# Two archives: the build host gets the compiler. Arc only gets players,
# profile management, and the service definitions.
set -eu
cd "$(dirname "$0")/.."
mkdir -p out/dist
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
runtime=$stage/arc-runtime
builder=$stage/arc-builder
mkdir -p "$runtime/bin" "$builder/out/bin"
cp out/bin/arc-panel out/bin/arc-lights out/bin/arc-swap out/bin/arc-boot arc/arctl "$runtime/bin/"
cp -R arc/units arc/udev "$runtime/"
cp tools/install.sh "$runtime/"
cp out/bin/arc-panel out/bin/arc-lights out/bin/arc-swap out/bin/arc-boot "$builder/out/bin/"
cp "${COMPILER:-out/bin/arc-compile}" "$builder/out/bin/arc-compile"
cp out/bin/arc-bake out/bin/linux-run "$builder/out/bin/"
cp arctl "$builder/"
cp -R arc "$builder/"
for kit in arc-runtime arc-builder; do
    COPYFILE_DISABLE=1 tar --no-xattrs -czf "out/dist/$kit.tar.gz" -C "$stage" "$kit"
done
cd out/dist
if command -v sha256sum >/dev/null; then sha256sum arc-*.tar.gz; else shasum -a 256 arc-*.tar.gz; fi > SHA256SUMS

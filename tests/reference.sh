#!/bin/sh
# Use the last pre-Rust builder as the compatibility oracle. Like the
# reference player in invariants.sh, this requires a full Git checkout.
set -eu
cd "$(dirname "$0")/.."
mkdir -p build/reference
src=$(mktemp build/reference/source.XXXXXX)
trap 'rm -f "$src" "$src.py"' EXIT
git show a1f2b42aa61e4684eef9a29d1f82086273627f14:tools/arctl_build.py >"$src"
# The staged module lives one directory deeper than the historical file.
sed 's/^ROOT = Path(__file__).resolve().parent.parent$/ROOT = Path(__file__).resolve().parents[2]/' "$src" >"$src.py"
mv "$src.py" build/reference/arctl_build.py

#!/bin/sh
# Linux with the native fixtures from make native-test.
set -eu
cd "$(dirname "$0")/.."
COPYFILE_DISABLE=1 tar --no-xattrs -cf - panel lights out/player.o tests/inv/alloc.c build/native-profiles/full |
docker run --rm -i --platform linux/amd64 arc-build:24.04 sh -euc '
    cd /tmp && tar xf -
    profile=build/native-profiles/full
    touch port hid
    probe() {
        gcc -O2 tests/inv/alloc.c "$@" -lm -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=clock_nanosleep -o probe
    }
    probe lights/arc-lights.c out/player.o
    timeout 15 ./probe --bundle "$profile/lights" --hidraw hid
    probe panel/arc-panel.c
    timeout 15 ./probe run --bundle "$profile/panel" --port port
    echo "PASS no direct malloc/calloc/realloc in 40 paced frames per player"
'

# Native build measurements

Local development samples against the players from `a1f2b42`. Linux amd64
ran under Rosetta in Docker on Apple Silicon. Both players used the same
native `full` fixture with file outputs. Other tests ran concurrently.
These results do not predict USB latency or CPU usage on Arc.

| Measurement | Previous | Native |
| --- | ---: | ---: |
| Stripped lights executable, bytes | 38,128 | 29,848 |
| Stripped panel executable, bytes | 124,176 | 124,176 |
| Lights guest RSS, KiB | 68 | 56 |
| Paced lights CPU, ms per second | 6.87 | 8.60 |
| Unpaced lights CPU, seconds for 30,000 frames | 0.26 | 0.23 |
| Production source, physical lines | 6,013 | 7,082 |

The panel executable was byte-identical. Guest RSS excludes translation
overhead. Paced figures are medians of five eight-second samples after
three seconds of warmup. CPU samples spanned 2.32–17.81 and 2.92–11.30
ms/s respectively. The unpaced run alternated the order of the two
executables, discarded the warmup pair and compared all 15,600,325 bytes
in each of seven pairs. The two workloads give different directions for
CPU. Repeat on native hardware before inferring a performance gain.

The source count includes both arctl scripts, C sources and headers in
panel, lights and tools, developer and packaging scripts under tools,
the historical production Python scripts on the baseline, and Zig and
Rust source on the candidate. It excludes tests, manifests, service
configuration, documentation, CI and vendored dependencies.

## Reproduction

Save the baseline players under `build/baseline`. With both Docker images
prepared by `make test`, run

```sh
make native-test
MODES=lights-file PROFILE="$PWD/build/native-profiles/full" bench/local.sh build/baseline out/bin 5 8
bench/lights.sh build/baseline out/bin
tests/alloc.sh
uv run --python '>=3.12' --with pillow==13.0.0 python bench/builder.py
```

The allocation probe observed zero direct calls to malloc, calloc or
realloc per player over 40 frames after the first. It links instrumented
Linux binaries with GNU ld. Library internals, loading and profile changes
are outside the observation window. The builder benchmark includes Docker
startup on macOS. On a warm strip90 video cache, five paired samples gave
median wall times of 2.02 seconds for Python and 1.76 seconds for Rust.

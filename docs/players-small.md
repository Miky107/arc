# Small players: RSS, CPU and the compiler's output

What changed in `arc-panel` and `arc-lights` to bring both under 0.5 MB RSS
with less CPU and the same pixels, how it was measured, and what reading the
compiler's output changed. "Same pixels" is the gate: `make test` green and
the frame line of `tests/pin.sha256` unchanged through every step.

## Method

All numbers come from Docker linux/amd64 on an Apple-silicon Mac (Rosetta).
The host `arc` was not used.

- **RSS** (`bench/local_measure.py`): the guest's own mappings, which start below
  0x800000000000, summed from `/proc/PID/smaps`. Rosetta's translation cache is
  mapped above that address and adds about 5 MB to VmRSS. VmRSS is printed
  alongside. The player runs with `PR_SET_THP_DISABLE`, because the Docker VM has
  transparent huge pages set to "always". On a native x86-64 kernel every mapping
  is the guest's, so the figure should carry over. That is inferred: it was not
  measured on arc.
- **CPU**: on-CPU time from `/proc/PID/schedstat` over a fixed 30 s wall window.
  The players are paced (12 panel frames/s, 25 lights frames/s), so both sides do
  the same work. Rosetta translates the code, so absolute CPU is not arc's;
  only the ratios are comparable.
- **Runs**: `bench/local.sh BASE CAND 5 30` alternates the baseline and the
  candidate, 5 rounds × 30 s per mode. Modes:
  - `panel-file`: the panel writes to a regular file.
  - `panel-pty`: the panel writes to a pty, as with the real CDC-ACM port.
  - `lights-file`: the lights player writes to a regular file.
  The tables show medians. Each side plays its own build of the real theme
  `winter` (arc-themes).
- **Stats encode** (`bench/encode.sh`): time to encode the stats strip per
  simulated second of metric changes, with a hash of the output, so both sides
  are seen producing the same bytes.
- **Per-band microbenchmark**: an earlier `bench/encode_bench.c` variant timed
  one band of winter's stats background (75 bands, 20 250 Y blocks). Of those
  blocks, 16 647 are uniform.

## Before and after (main → this branch)

The final run (5 rounds × 30 s, real `winter`) is in the table below, along
with the earlier run of the same comparison.

Final run (this branch at its last commit; 5 rounds × 30 s, medians; per-round
CPU ranges in brackets):

| mode | main CPU ms/s | branch CPU ms/s | main RSS kB (file + anon) | branch RSS kB (file + anon) |
|---|---|---|---|---|
| panel → file | 15.39 [7.6–19.9] | 4.91 [4.3–6.3] | 2 336 (1 652 + 684) | 412 (96 + 316) |
| panel → pty | 13.78 [6.2–18.1] | 6.18 [3.6–6.7] | 2 336 | 412 |
| lights → file | 2.13 [0.9–3.0] | 2.61 [2.2–3.2] | 764 (680 + 84) | 68 (40 + 28) |

Earlier run of the same comparison (panel at 5b60492, lights before it lost stdio; before metric sources and device ports): panel → file 12.63 →
4.13 ms/s and 2 340 → 392 kB; panel → pty 15.75 → 5.13 ms/s; lights 2.65 → 2.55
ms/s and 764 → 84 kB.

Reading it:
- **Panel CPU** is 2.2–3× lower at the median, and every candidate round is
  below almost every main round. Writes per second went from 13 to 37: a frame
  is now writev + sendfile pieces, not one buffer.
- **Lights CPU** shows no measurable change. The rounds overlap entirely, and
  the frame loop was already one pread and a few writes; only its RSS went down.
- **Panel RSS since the earlier run.** It rose 392 → 412 kB with metric sources,
  device geometry and check's time sweep: 12 kB of file pages for the larger
  binary and 8 kB of anon.
- **A measurement trap found on the way.** A first build of Goal 3 measured
  516 kB, because a static band buffer sized for the widest screen and check's
  candidate arrays sat in bss. Here the static players' data, bss and heap
  mapping is resident in full (144 kB mapped, 144 kB resident on the older
  build). The band buffer is now heap memory sized for the bundle's
  framebuffer, and check's arrays exist only while check runs: bss went
  267 → 104 kB.

Binary sizes (static, stripped):
- `arc-panel` 1.73 MB → 91 kB.
- `arc-lights` 748 kB → 38 kB (text 25 kB).
- `arc-bake` is a separate build-machine tool with glibc and libjpeg, at 1.5 MB.

Stats encode (`bench/encode.sh`, winter): libjpeg-turbo took 4.14 ms per
simulated second; this branch takes 1.34 ms, with the same output hash
(f22af544dde1c1a3).

### Steps and what each bought

| Commit | Change | Effect (Docker, guest RSS unless noted) |
|---|---|---|
| f0c6613 | bake split into `arc-bake`; the player stops linking the JPEG decoder | panel 2 348 → 2 232 kB, all file pages |
| aaac5bc | static musl build (Alpine 3.20) | panel 2 232 → 1 026 kB (file pages 1 544 → 404); lights 764 → 88 kB |
| 3f1a357 | own libjpeg-exact encoder (`panel/jpegenc.h`); libjpeg only in arc-bake and the tests | panel 1 026 → 676 kB; binary 444 → 125 kB; stats strip 4.15 → 2.40 ms per full encode |
| d82bceb | per-band cache: only the bands a changed widget touches are re-encoded | stats work 2.34 → 1.18 ms per simulated second |
| 8f43c9d | animation strips go file → port by sendfile; stats spliced in place with an 8 KB gap | no 260 KB frame buffer; a fallback through the band buffer where sendfile is refused |
| f84a239 | glyphs as row RLE, rings as spans, kept compact in memory (bundle v3) | panel 640 → 452 kB; real themes' glyphs 148–168 → 36–38 kB, rings 79 → 12 kB |
| 5b60492 | no stdio: own number formatter, strftime subset, procfs parsing; readdir instead of glob | text+rodata 115.5 → 69 kB. With fault-around, a static binary's file RSS follows its size |
| a7f94d5 | arc-lights without stdio | 51 → 30 kB binary |

Two attempts that did not help:
- mmap of glyphs and rings: the touched pages stayed resident. The compact
  format replaced it.
- Keeping libjpeg for the stats strip.

## The hot loops and the compiler's output

The encoder was built so that libjpeg-turbo's bytes come out for the player's
one setting:
- 4:2:0, ISLOW DCT, quality Q, standard Huffman tables;
- one restart interval per MCU row.

Each change below was kept only if `jpeg-header`, `jpeg-scan` and `jpeg-stats`
still passed against libjpeg. The figures are µs per band from the per-band
microbenchmark on winter's background.

1. **Uniform blocks.** The first counts showed that 16 647 of 20 250 Y blocks
   are one colour. A block of one value has only a DC coefficient, which is
   exact, so it skips the DCT and the quantizer: 72.9 → 37.7 µs.
2. **Quantizer.** `-fopt-info-vec-missed` reported "couldn't vectorize loop:
   would need a runtime alias check" for `je_quant`, a check that -O2's cheap
   cost model will not add. Adding `restrict` gave "loop vectorized using 16 byte
   vectors". The quantizer was then written with SSE2 (`pmulhuw`, libjpeg's
   reciprocal multiply), keeping the scalar form as a fallback: 24.8 → 5.4 µs
   per 408 blocks. The band total barely moved, which pointed elsewhere.
3. **MCU flatness test.** gprof put about half the band time in `je_band`
   itself, in the per-byte flatness check (a `c % 3` per byte). It was
   rewritten as row compares of constant length: 45 bytes within a row, 48
   bytes between rows. GCC then inlines them as 16-byte loads and `pcmpeqb`,
   and objdump showed no `memcmp` calls left: 35.7 → 20.5 µs per band. A full
   strip went to 1.53 ms, against 3.9 ms for libjpeg-turbo.
4. **Colour conversion.** libjpeg's fixed-point RGB→YCbCr is now done with SSE2
   `pmaddwd` on 16-bit pairs, keeping the scalar form as a fallback:
   20.5 → 17.8 µs per band.
5. **Drawing with a rotation (Goal 3).** `at()` now reads per-band strides from
   statics set by `band_cols()`, so the objdump of `draw_bar` and `draw_ring`
   was checked. GCC loads both strides once outside the loops and
   strength-reduces the inner loop to one pointer add per pixel, so rotation
   adds no per-pixel work. The same dump showed the colour bytes reloaded from
   `p->col` on every pixel: a `char` store may alias them. Copying them to
   locals makes the bar loop 5 instructions per pixel (two stores, a pointer
   add, a compare and branch), down from 9 with three loads.

## Metric sources and device ports

- **Metric sources** (bundle v4, `[panel.sources.NAME]`) and **device geometry**
  (bundle v5, `[panel.device]`) are described in the README.
- **Display ports.** The player compiles in a table of ports (`display_ports[]`,
  HONGTAI over CDC-ACM). Each port provides open by identity, start,
  brightness, frame, keepalive and off.
- **Lights ports.** arc-lights does the same (`lights_ports[]`, ASUS Aura USB),
  with find, setup, zone window and blank.
- There is no runtime plugin loading: both players stay single static binaries.
- **Older bundles.** A bundle of an older version is refused with the version it
  has and the one the player reads.

The 428x142 strip is proven on a fake port only:
- the fixtures `strip90` and `strip270`;
- frames decoded by libjpeg;
- landmarks at the places the rotation gives.

Before trusting it on the device, check:
1. The raw `width` and `height` of the strip's 0x06 reply. The fixtures assume
   428 and 142.
2. One test frame at each rotation (90 and 270): is the image upright, and
   which rotation does the strip actually need?
3. One JPEG whose height is not a multiple of 16 (428 rows): does the firmware
   accept a partial last MCU row?

The 6.67" panel's path depends on none of this. Its bundle carries the same
values the player had as constants, and its frame is pinned.

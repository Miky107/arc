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

## arc-lights: only the windows that changed

On arc, arc-lights used about 8 ms/s of CPU, 91 % of it kernel time in about
200 hidraw writes per second. Each write is one 65-byte report, and 25 fps ×
4 strips × 2 windows of 20 LEDs makes 200. The player already skipped a strip
equal to what the controller held. It now also skips a strip's windows that
are equal, except the last one. The last window carries the apply flag, and
OpenRGB only ever applies there (`SendDirect` in `AsusAuraUSBController.cpp`).
Every 5 s it sends every window once. The `[lights] fps` key now also takes
values such as 12.5 (ARCL version 2, only for fps that are not whole). See
`docs/lights.md`, "Frame rate" and "What the player sends".

**Nothing visible changes.** `lights-same-frames-as-reference` replays both
this player and the one at `2fc9f8b` through a fake hidraw onto a controller
model. After every frame the two leave the controller showing identical
colours, which are also the table's frame. `lights-packets` checks the exact
stream over a whole loop (`docs/invariants.md`).

**Writes per second over a whole loop** (exact, from the replay):

| table | main | this branch |
|---|---|---|
| fixture `full` (every window changes every frame) | 200.0 | 200.0 |
| fixture `aurora` = real `winter` (byte-identical table, `da029f94…`) | 198.5 | 188.3 (−5.1 %) |
| real `blossom` (simulated from its table, without the refresh) | 199.3 | 191.3 (−4.0 %) |

At 25 fps a moving effect changes nearly every window every frame, so the
window diff saves little. The frame rate is the lever. It is the theme's
choice (`docs/lights.md`).

**Local measurement** (`MODES=lights-file PROFILE=… bench/local.sh BASE CAND 5 30`,
Docker linux/amd64 under Rosetta, 5 rounds × 30 s, medians with the round
range; base = main `2fc9f8b`):

| table, candidate | main writes/s | branch writes/s | main CPU ms/s | branch CPU ms/s |
|---|---|---|---|---|
| `full`, 25 fps | 201.1 | 200.8 | 1.20 [0.39–3.14] | 2.33 [0.39–3.14] |
| `aurora`, 25 fps | 200.9 | 190.2 | 0.83 [0.67–1.31] | 1.13 [0.66–1.46] |
| `aurora` rebuilt at 12.5 fps | 200.9 | 95.9 | 2.90 [2.68–3.33] | 1.53 [1.12–1.65] |
| `aurora` rebuilt at 10 fps | 200.9 | 77.0 | 1.82 [1.23–2.97] | 0.61 [0.39–1.26] |

How to read the table:
- The writes/s figures cover seconds 3–33 of the loop. That is why `aurora`
  at 25 fps reads 190 here and 188.3 over the whole loop.
- The CPU column does not resolve a 5 % change. Main's own median moves from
  0.83 to 2.90 ms/s between runs of the same binary and table. Writing to a
  regular file is also far cheaper than a hidraw write through USB.
- Only the large reductions, at 10 and 12.5 fps, show up in CPU.

**Expected on arc** (inferred, not measured: arc was not used). Kernel time
there is 91 % and follows the writes, and user time follows the frames. The
estimates are 8 ms/s × (0.91 × write ratio + 0.09 × frame ratio):
- `winter` at 25 fps: about 7.6 ms/s, 0.4 ms/s less.
- A theme at 12.5 fps: about 3.9 ms/s.
- A theme at 10 fps: about 3.1 ms/s.

**Not done (unproven on hardware).** Setting the apply flag on the last
*changed* window, instead of always sending the strip's last window, would
bring `winter` to 177.3 writes/s (−10.7 %). OpenRGB never applies on any other
window, so whether the controller shows the strip after such a packet is
unknown. One look at the fans with such a build would settle it.

## History graphs (bundle v6)

A graph keeps its samples in 16 bits, two series per graph, in a ring of
`window / period` entries: `winter`'s three graphs hold 3 × 2 × 60 × 2 B =
720 B. Each sample scrolls the whole graph, so every band its box spans is
drawn and encoded again. That cost is paid once per period, so the period is
the theme's lever.

**Stats encode** (`bench/encode.sh`, 600 simulated seconds × 5 rounds,
medians, ms of CPU per simulated second). An earlier layout of `winter`
(three 1040 × 150 graphs) against main with the old `winter` (rings and a
list), the period forced with `encode_bench`'s third argument:

| Side | ms/s |
|---|---|
| main, old `winter` | 1.19–1.24 |
| graphs every 1 s | 2.45–2.54 |
| graphs every 2 s | 1.53–1.59 |
| graphs every 3 s | 1.30–1.35 |

So one scroll of three 1040-wide graphs costs about 1.3 ms. The final
`winter` (three 976 × 150 graphs every 3 s, stats on x 0..1104) against
main f89319f with the old `winter`: 1.254 against 1.213 ms/s (+3 %).

**Frame budget.** A graph's worst history (a value swinging between bottom
and top every few samples) is what sizes the frame, and it, not the CPU,
chose `winter`'s period. `arc-panel check`, worst frame in bytes of 266 240:

| `winter` layout | every 2 s | every 3 s |
|---|---|---|
| stats 0..1296, graphs 1168 wide, video 1104 | 258 840 (3 %) | 236 123 (11 %) |
| stats 0..1104, graphs 976 wide, video 1296 (shipped) | 244 247 (8 %) | 227 684 (14 %) |

The moonlit grade of the video costs about 9 KB over a grey one (249 886
against 258 840 at the first layout, every 2 s).

**Player** (`bench/local.sh`, real `winter` on each side):
3 rounds × 30 s, main f89319f's player with the old `winter` against this
branch with the final one, medians:

| Mode | Side | CPU ms/s | RSS kB (anon + file) |
|---|---|---|---|
| panel-file | main | 5.53 | 412 (316 + 96) |
| panel-file | graphs | 6.06 | 408 (304 + 104) |
| panel-pty | main | 6.42 | 412 (316 + 96) |
| panel-pty | graphs | 6.27 | 408 (304 + 104) |

RSS is 4 kB lower: 12 kB less anonymous memory (the new `winter` loads no
ring tables, 12 kB in the old one, and 7 kB fewer glyphs; a graph's own ring
is under 1 kB) and 8 kB more file pages (the graph code). The CPU column does not resolve the +3 % the
encode bench shows: within one side the three runs spread from 3.15 to 6.77
ms/s (another container was benchmarking at the same time). An earlier
5 × 30 s run with the 1168-wide layout every 2 s gave the same RSS.

## Ring heads, following texts, turned fonts, marks with prints (night, glacier)

The astral chart (`night`: four rings with a planet as head, eight texts
following them) and the expedition notebook (`glacier`: four marked bars of
filled and outline prints, a turned stamp) against main c5442f5 with the
themes before them. Docker linux/amd64 on the Mac, `bench/local.sh`, panel-pty,
2 rounds × 30 s, medians; another worker's containers ran at the same time, so
the CPU column is noisy (the same base gave 15.1 and 20.8 ms/s in two runs).

| Run | base CPU ms/s | cand CPU ms/s | base RSS kB (anon + file) | cand RSS kB (anon + file) |
|---|---|---|---|---|
| night, old page → astral chart | 20.77 | 21.17 | 452 (328 + 124) | 620 (496 + 124) |
| glacier, ice cards → notebook | 7.37 | 9.52 | 454 (330 + 124) | 610 (486 + 124) |
| the old glacier on both players (1 round) | 5.35 | 5.16 | 456 (332 + 124) | 492 (368 + 124) |

**Stats encode** (`bench/encode.sh c5442f5 600 3`, ms of CPU per simulated
second): night 2.99 → 4.50, glacier 4.67 → 5.09.

Reading it:
- **The engine** costs 36 kB of RSS on an unchanged theme and no CPU: the
  bundle struct, zeroed whole at load, grew by the rings' per-threshold x
  ranges (800 B a ring), the heads' 101 centres (408 B a ring) and a baseline
  per laid-out glyph (turned fonts), and the player keeps two bundles.
- **The themes' content** is the rest: night loads 56 kB of ring thresholds
  (four rings up to radius 450), 47 kB of planet sprites, and its starry sky
  encodes to a larger stats scan (worst frame 177 035 B against 134 465);
  glacier loads 38 kB of prints and 13 kB more glyphs (Caveat 84 and Special
  Elite 150 against Inter).
- **CPU.** A ring used to re-encode its whole box (night's net orbit: 57 of 86
  bands) on every change of value. The first night build measured 15.1 → 21.4
  ms/s that way. A ring now marks only the columns of the pixels whose
  threshold lies between the old and the new value (each threshold's x range is
  found once, at load), plus the head's box at both values, and its whole box
  only when its colour changes (a ramp); the texts that follow it re-encode
  their old and new extents. After that change night's player is level with
  the old page. Glacier's +2 ms/s comes from its content: a textured page
  (ruled lines and contours under the prints) costs more per band than flat
  cards, and seven prints sit under each value change.

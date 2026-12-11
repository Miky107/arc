# arctl invariants

Every rule the players, arctl and the builder rely on without saying so, how
each is established, and what broke. Re-check all of them with one command:

    tests/invariants.sh        # Docker (linux/amd64) + uv on the Mac; ~5 min; exit 1 on any FAIL

It compiles `arc-panel` and `arc-lights` from the current sources, so it checks
the code as it stands, not the binaries in `out/bin`. It needs the fixture
profiles built into `build/test/profiles` (`tests/run.sh` stages
`tests/fixtures/themes` and builds `full`, `dim`, `aurora`, `sources`,
`strip90`, `strip270` and `left`). The player is shipped against musl, so the
properties about its own formatting and parsing also run in `arc-musl:3.20`. No property
depends on a real theme: themes are an input (README), and the fixtures
exercise every region, static, widget and layer kind (graphs: two series on an
auto scale in `full`, a source on a fixed scale every 2 s in `sources`, a small
one on both strips; `left` is `strip90` with the stats region first, its split
and the widgets' region index given as `[vars]`).

Status words: **proved** = argument over all inputs, backed by a check;
**exhaustive** = every input of a finite domain checked; **checked** = property
test over chosen or random inputs (bounded, not a proof); **fixed** = a
counterexample was found, reproduced by the test at commit `6fc0b3e`, and the
named commit fixes it.

## Panel (arc-panel)

| Rule | Status | How | Counterexample → fix |
|---|---|---|---|
| **splice-rst**: in a spliced frame the restart marker after framebuffer MCU row *j* is RST(*j* mod 8), for any layout of ≤ 8 regions tiling 2400 px on 16-px steps | proved + checked | Region *i* (start row *s*, *r* rows) is encoded alone with `restart_in_rows=1`, so its scan holds *r*−1 markers, renumbered from *s* (`renumber(scan, n, s)`, also in `bake`); `assemble` puts RST((*s*+*r*−1) mod 8) between regions. By induction over regions every row boundary *j* gets *j* mod 8. Checked on 222 layouts (every 1- and 2-region split, 72 random 3–8-region) and every frame of the fixture `full` (24): markers in sequence, libjpeg decodes with 0 warnings, each region's pixels equal its own strip decoded alone | — |
| **splice-tables**: every strip shares DQT/DHT/SOF/DRI except the SOF height | proved (enforced) | `load_strips` and `render_region` compare each header with `same_tables` and refuse the bundle (reload) or stop on a mismatch; strips baked by another libjpeg cannot be spliced silently. All 150 strip heights 16…2400 give equal tables | — |
| **frame-budget**: every frame ≤ 266 240 B | checked | Worst frame = header + markers + largest animation strip (exact, every frame) + stats strip. Fixture `full` (with its two-series graph): stats strip at domain extremes, per-metric most-ink values and the largest graph history found 92 265 B; envelope (every text widget's widest box filled with random pixels, rings and bars full, the graph at that history) 131 411 B, a frame of 192 221 B, 28 % under budget. The envelope is the bound this rests on; it is not a proof: it assumes no text content compresses worse than noise in its box, and a graph's part is the largest of an adversarial search, not noise (a graph box filled with noise would not fit any budget, and a graph cannot draw noise: its pixels are the background, its fill and its line). **check-covers-worst**: `arc-panel check` sizes the stats strip as the largest over its candidate vectors (the two `sample_worst` vectors; then every metric, built-in or source, at each class: unavailable, domain top, domain bottom, full ring or bar, each text widget's most-ink value), then sweeps the time by bytes for the largest (every minute of its day, every day of the year from there, the same day in each of 100 years) and re-sizes every vector at that time. Graphs first get their worst history, graph by graph: the largest of 77 shapes (`graph_shape`: full; square waves with the second series in and out of phase and sawtooths with it rising and falling, periods 2..12 samples; 24 seeds of uniform noise, 8 of noise at 0 or 1). The property: check's figure in bytes ≥ every adversarial candidate the test builds (domain ends, the exhaustive most-ink vector, unavailable; for graphs 200 random histories, each graph its own kind with random parameters: noise, binary noise, gaps, square waves of period 2..16 at random levels and phases, sawtooth, triangle, random walk, lone samples, half empty, check's own shapes; the 3 largest with every vector). Fixtures: `full` 92 407 ≥ 92 265, `sources` 76 510 ≥ 76 368, `strip90` 8 110 ≥ 8 086, `strip270` 8 218 ≥ 8 215, `left` 8 042 ≥ 8 018. The search runs only in `check` (build time), never on load or reload | `check` under-reported (77 378 vs 81 326 B of stats) → `b58e3db`; a single vector tuned to one theme's font under-reported others (fixture `full`: 74 164 vs 74 403 B) → two candidates; on the 428x142 strip the domain top at 06:00 encoded 11 B more than both (ink is not bytes) → classes for built-ins and the time sweep; graphs sized at 5 fixed histories (bottom/top alternating, every two samples, noise, full) under-reported (`full`: 90 130 vs 91 601 B): a sawtooth with the second series falling costs more than the alternation → the 77 shapes per graph. Seeded fault: check with only the full history gives 77 554 B against 92 265 |
| **text-glyphs-and-bounds**: every string a text widget can print has a glyph for each character, stays inside its region, and fits the 48-byte buffer | exhaustive | All 3 076 562 strings: cpu/ram/disk 0…100, temp unavailable or −50…150, net 0…100 000 at 0.1, uptime 0…10⁶ h, every day 2026–2125, every minute and second of a day; geometry identical to `draw_text`. Drawing is also clipped to the canvas, so no input writes out of bounds | builder baked only 2026's digits for `%Y` and `0` for `%S` → `16ba89e`; `+` flag not baked → `1abaabe` |
| **jpeg-header** / **jpeg-scan** / **jpeg-any-size**: `panel/jpegenc.h` writes libjpeg-turbo's bytes for the player's setting (RGB, 4:2:0, ISLOW, quality Q, standard tables, one restart interval per MCU row) | checked | Header for quality 1…100; 264 random and adversarial 1080-wide images (noise, 0/255 extremes, checkerboard, flat, near-flat dark, gradient, busy right edge, ink blobs), 16…400 rows; 352 more at widths 1…2400 (edge cases 1, 7, 8, 9, 15, 16, 17, 24, 142, 428) and heights 1…400, so partial last MCUs and last bands of 1…15 rows. Seeded faults (h2v2 bias swapped, quantizer rounding, bottom dummy rule, right dummy rule, odd-row chroma padding) each fail one of them | — |
| **jpeg-stats** / **jpeg-stats-no-gap**: the stats strip the player keeps (re-encoding only the bands a changed widget touches, spliced in place) equals libjpeg encoding the whole drawn region | checked | 300 renders over random metric changes (all metrics every 3rd step, else one or two), every step a graph sample (the graphs scroll), every 50 steps a new history (one of check's shapes, a demo walk), with the shipped 8 KB splice gap and with gap 0 (every growth moves the tail to the end); on `full` and both strips (rotation 90 and 270, a partial last band). A seeded fault (forgetting a widget's old extent) fails it | — |
| **textfmt-number-***, **textfmt-time-***, **parse-numbers-***: the player's own formatter, strftime subset and procfs parsing equal libc | checked | Against glibc and musl: random number formats and values (ties, −0, subnormal, huge, inf, nan); random clock/date formats over 1970…2106 in 6 POSIX zones and every new year's ISO week 1970…2099; procfs-style numbers against sscanf/strtoll/strtod (value, bits and end) | mutants caught: ties rounded up, ISO week off by one, decimal parse by multiplying with 1/10^k |
| **source-path-rule** / **source-read** / **source-sample**: a theme's metric source is read as declared, and a missing file shows the widget's `missing` text | checked | `tests/inv/source_paths.txt` (28 paths) gives the same verdicts in builder and player; 100 000 texts built from known tokens; the `sources` fixture over files the test writes: absent → missing, appearing → read on the next sample, key and field, clamp, scale and offset, a counter's rate (none on its first reading, 0 when it goes back), a key that disappears → missing | — |
| **old-bundle-refused**: a panel.bin of the previous version is refused, saying so | checked | Version 5 → "panel.bin has version 5 (this player reads 6; rebuild the theme)" | — |
| **graph-code-exhaustive** / **graph-code-error**: a graph sample in 16 bits (`g_enc`: 0, or 2^-12 ≤ s < 2^19 with 12 significant bits, in units of the scale) is within 2^-12 of the graph's height | exhaustive + checked | Every code `g_enc` makes (0, 2048…65534) decodes to an increasing value that encodes back to it; 2 000 000 values 2^-30…2^20 (powers of two and their neighbours, random): error ≤ 2^-12 below 1, ≤ 2^-12 relative above, the largest code (524 032) from there on. The top a sample is drawn against is ≥ 1 and ≥ every sample, so the line is within 2^-12 of the box's height (0.26 px at 1080). Only frexp, ldexp, lround: the musl player draws the glibc tests' pixels (the pin's shipped-player frame has graphs) | — |
| **graph-ring**: after k samples, graph sample j (oldest first) is the mean of the available values of period k/period − n + j; none before the first | checked | 400 runs on `full` and `sources`: random sample count n (2…the graph's), period 1…5, values none, below the scale, far above it, tiny, ordinary; up to 3n periods. Seeded fault (the mean over the period instead of the available values) fails it | — |
| **graph-carry**: a reload onto a graph of the same metrics, period and scale keeps the newest min(n_old, n_new) samples in order; onto another metric, nothing | checked | 200 reloads (random sizes, random codes, random head; every 5th with the second series changed). Seeded fault (the oldest samples kept) fails it | — |
| **graph-scale**: the top is 1 on a fixed scale (values clamped to lo…hi), the smallest power of two that holds every sample on an auto scale | checked | 2 000 histories of samples 0…2^20 with gaps, auto and fixed. Seeded fault (top = the largest sample, not a power of two) fails it | — |
| **graph-bounds**: a graph draws nothing outside its box, and its pixels do not depend on how the columns are split into bands | checked | 300 random graphs on `full` and `sources` (box up to 400x300 anywhere in the region, line 0.25…16 px, 2…width samples, auto or fixed, 10 kinds of history): every pixel outside the box equals the background; drawing in random chunks of 1…16 columns equals one pass (388 800 000 pixels compared); also on both strips. Seeded fault (no column clip) crashes the test, which `tests/invariants.sh` reports as a FAIL | — |
| **device-geometry**: the bundle names the screen (display port, USB id, reported size, framebuffer, rotation 90 or 270); the player keeps no device constants; regions come in any order | checked | Fixtures `strip90` and `strip270` (428x142, framebuffer 142x428, a partial last MCU row in the stats region at 90 and in the video strips at 270) and `left` (stats region first, landscape 0..256; video 256..428 with the partial MCU row): **rotation-landmarks** decodes the `--once` frame as 142x428 and finds a static rect and a player-drawn bar where the declared rotation puts them, their mirror images not (seeded faults: 270 drawn with the 90 mapping, regions left in landscape order at 270); **anim-splice-strip***/**-left**, **jpeg-stats-strip***/**-left** and the frame-budget and check-covers-worst lines for each; pty **strip-plays-strip90/270** (found by its reported size, every frame decodes as 142x428 with no warnings), **strip-wrong-size-screen-refused** (a strip bundle on a 2400x1080 screen) and **reload-other-device-refused** (SIGHUP onto a bundle for another device is refused, frames keep flowing). Fake port only: no real strip was driven | — |
| **sample-in-domain**: sampled cpu ∈ 0…100, net ≥ 0 | fixed | Fake /proc: iowait going backwards gave cpu 200 %; an interface disappearing gave 1.7·10¹⁴ Mb/s | `b8fe4bb` |
| **control-envelope**: `55 AA len16 key payload ck16`, len = payload+7, ck = byte sum mod 65 536 | exhaustive | Every key × payloads 0…57 B (the 64-byte buffer's limit; callers use ≤ 2) | — |
| **image-envelope**: `len32 jpeg ck16`, ck = sum(len bytes + JPEG) mod 65 536 | proved + checked | The 32-bit sum of ≤ 266 244 bytes ≤ 67 892 220 cannot wrap. Every frame of the pty runs parsed with a valid length and checksum | — |
| **keepalive**: gap between 0x11 keepalives < 1.5 s, including stats encodes and reloads | fixed (argued + measured) | Sent when `since + 1/fps ≥ 1 s`, so a gap is < 1 s + one iteration's overrun. Measured max 1.048 s with a reload every 0.35 s. Assumes an iteration overruns its period by < 0.5 s on arc | gaps were always ≥ 1.5 s (1.58 s measured) → `2ea7ec7` |
| **reload**: SIGHUP swaps bundles between frames; a bad bundle is refused and the old one keeps playing; no use-after-free | proved + checked | Single thread; the handler only sets a flag; the spare bundle is fully loaded and primed before the swap; on failure only the spare is freed; iovecs are rebuilt each frame. Under ASan: 49 reloads in 10 s (29 applied, 23 refused, back-to-back signals), 0 reports, frames kept flowing; each applied reload sets that profile's brightness (read from each profile's panel.bin: fixtures dim 30, full 70) | — |
| **signals during start-up**: SIGHUP while loading or waiting for the panel neither kills the player nor restarts the panel | fixed | pty: SIGHUP when device info is asked | killed by SIGHUP's default action; with only the handler, EINTR looked like a silent panel → `9f290bd` |
| **load-refuses-malformed**: a corrupt bundle is refused without a memory error | checked | 3 000 (suite) and 48 000 (six seeds, once, before graphs) mutations of panel.bin, glyphs.bin, rings.bin and the strips header under ASan + UBSan; an accepted bundle's graphs are drawn with one of check's shapes, so mutated graph records are drawn too | truncated rings.bin read past the buffer → `e2d5ea0` |
| **screen-off-on-stop**: SIGTERM ends with `FF D9 FF D9`, pause, 0x14 [0,0]; `--keep-on-exit` ends with the clear sequence instead | checked | pty | — |
| **wake-once-and-terminates**: a silent panel gets at most one 0x01 per process, and start-up ends | proved + checked | `woke` is set before `wake_panel`, so `open_panel → wake_panel → open_panel` recurses once; the wait is ≤ 2 s + 60 × 0.25 s, then exit 1 (19.1 s measured; systemd restarts it) | — |

## Lights (arc-lights)

| Rule | Status | How | Counterexample → fix |
|---|---|---|---|
| **packets**: ≤ 20 LEDs per `EC 40`, apply flag (0x80) only on a strip's last window, offsets in order; a changed strip sends its changed windows and its last window; every window again every 5 s | proved + checked | `n = min(20, leds−off)`, flag iff `off+n ≥ leds`; a window is skipped only if it is not the last and equals what was sent; `frames % refresh == 0` forgets what was sent (`refresh` = ⌈5 s / frame period⌉, 125 frames at 25 fps). The replay of one full loop + wrap is compared packet by packet with the stream derived from the table, on a controller model where only the apply flag shows a strip, and the model shows the table's frame after every frame (fixture `aurora`: 6 001 frames, 45 202 packets, 2 446 unchanged windows skipped, 48 refreshes; `full`: 301 frames, 2 408 packets, every window changes every frame) | — |
| **same-frames-as-reference**: after every frame the controller shows exactly what it showed with the player before the window diff (`2fc9f8b`) | checked | Fake hidraw (a regular file); frame boundaries from runs of `--frames 1…N` (each stream is a prefix of the next); both players replayed on the model, states compared frame by frame and with the table. `full`: the whole loop and its wrap (301 frames); `aurora`: its first 400 frames (the whole loop is covered by **packets**). Seeded faults: skipping an unchanged last window (no apply) fails from frame 2 on `aurora`; no periodic refresh fails **packets** at frame 125 | — |
| **writes-per-second**: never more colour writes than the reference player | checked | Over one loop + wrap: `full` 200.0 writes/s both; `aurora` 188.3 against 198.5 (−5.1 %) | — |
| **fps-from-header**: the player paces at the header's rate, whole (version 1) or in hundredths (version 2) | checked | Paced runs: 10 fps (v1) 9.99/s, 12.5 fps (v2, rate 1250) 12.49/s, 25 fps 24.97/s; refused: version 3, v2 rate 50 and 10 001, v1 rate 101. Builder side, **lights-fps-steps**: fps 10 bakes v1, 12.5 bakes v2 with 150 frames for `full`; 25.0 bakes the fps = 25 file byte for byte; 12.345, 0.5, 100.5, `true` and a fractional frame count are refused | — |
| **offset-8-bit**: no 8-bit offset overflow (OpenRGB's 0x10 flag never needed) | proved | `load` refuses > 120 LEDs, so the largest offset is 100 < 256; 120 accepted (offsets 0…100), 121 refused | — |
| **nothing-when-unchanged**: an unchanged strip sends nothing (outside the 5 s refresh) | checked | 180 unchanged strips in the `aurora` loop sent nothing; `off` sends 8 zero packets then 0 B in 3 s, process asleep (state S) | — |
| **refused-reload**: a broken lights bundle on SIGHUP is refused and the old one keeps playing | checked | `ARCL` with nothing after it: 'reload refused', packets keep flowing | — |
| **seamless-loop**: frame *n*−1 → frame 0 is no bigger a step than steps inside the loop | checked | Build check: frame(loop) equals frame 0 within 1 LSB. Table: wrap step 9 ≤ largest step 12 (`aurora`), 21 ≤ 26 (`full`) | — |
| **off-not-lost**: a stop or reload signal before the off-mode sleep is not lost | fixed | LD_PRELOAD shim raises SIGTERM on entry to `sigsuspend` | hung → `596fb9b` |
| **shrink-blank**: after a reload to fewer zones or LEDs nothing keeps the old colours | fixed | Model replay 4×40 → 1×20 | zones 1–3 and LEDs 20–39 stayed lit → `09d5242` |
| **signals during start-up** | fixed | pty as the hidraw node, SIGHUP before the config reply | killed → `cc2f76b` |

## arctl and the builder

| Rule | Status | How | Counterexample → fix |
|---|---|---|---|
| **use-atomic**: `current` always resolves to a complete profile | proved + checked | `mv -T` is one rename(2) over the old link. 2.5 M reads during 800 switches: 0 misses | — |
| **use-concurrent**: two `use` at once both succeed and the last rename wins | fixed | stub `mv` runs a second `use` inside the first one's swap | shared `.current.new` → `0821412` |
| **bad-input**: profile names that are paths and times that are not HH:MM are refused and change nothing | fixed | `use`/`schedule add` with `../profiles/full`, `./full`, spaces, leading `-`/`.`; `schedule remove` with a path | path names accepted; `remove` deleted a file outside the units dir → `ed391ee` |
| **schedule-bogota**: `HH:MM` means Bogota wall-clock time | checked | `systemd-analyze calendar` of the generated `OnCalendar=*-*-* 07:30:00 America/Bogota` fires at 12:30 UTC. Bogota is UTC−5 with no DST | — |
| **arctl-executable**: deploy ships a runnable arctl | fixed | tracked mode | 100644 → `6208c66` |
| **builder-static-kinds**: every static kind (text, line, rect, image) is baked into the stats background at its position | fixed | `build_panel` on a stats-only theme with one of each; pixels checked at each element | a static `image` crashed the build (a local dict shadowed `used()`); found by the `full` fixture → this split's builder commit |
| **builder-vars**: `[vars]` and `${...}` resolve after `extends`; a whole-string expression is a number (an integral one an int), one inside a string is replaced by it; anything but numbers, vars declared above, `+ - * / // %`, unary minus and brackets is refused | checked | Two themes on disk, the child changing only `split`: the regions, a widget's `at` and the ffmpeg filter follow it; 9 malformed uses (a var used above its declaration, a non-number var, a call, an attribute, division by zero, a syntax error, a bad name, an undeclared name in a list and in a longer string) refused. Seeded fault (resolving each file before merging) fails it | — |

## Light layers (builder, `tests/inv/layers_props.py`)

| Rule | Status | How | Counterexample → fix |
|---|---|---|---|
| **layers-period-snap**: every snapped period fits the loop a whole number of times (the nearest count, sign kept, 0 stays still), so a stack ends where it began | checked | 20 000 random (loop, period) pairs; 200 random wave + gradient + breath stacks on 4×40 equal at t = 0 and t = loop within 1e-6 | — |
| **layers-palette** / **layers-blend-modes**: palettes and over/add/multiply/max compute what `docs/lights.md` states | checked | Hand-computed values on one LED; over at amount 0, multiply by white and `off` leave the colour below bit-exact; add past 255 bakes 255 | — |
| **layers-seeded-glints**: the same seed bakes the same table | checked | Two bakes with seed 5 identical, seed 6 differs, a layer without `seed` uses `[lights] seed` | — |
| **layers-refuse-malformed**: unknown kinds, keys, blends, unsorted stops, missing palettes and out-of-range values fail the build | checked | 10 malformed stacks | — |
| **layers-aurora-exact**: the aurora preset with its original parameters (fixture `aurora`) bakes the table the pre-layer code baked, and so does the same stack written as `[[lights.layers]]` | proved + checked | Same floating-point operations in the same order (`docs/lights.md`, "Aurora as layers"); both hash to `da029f94…`, the table pinned before light layers (then as the first theme's lights.bin; now as `aurora/lights/lights.bin`) | — |
| **effect-py-needs-opt-in**: a theme's effect.py runs only with `run_effect_py = true` in the theme's own theme.toml | checked | Without the key, with it only in the extended theme, and with `"yes"`: refused and the script (which writes a marker when executed) never runs; with it: runs and bakes exactly `frame(t, ctx)`, no `__pycache__` written. A wrong colour count, an unclosed loop and a missing `frame` are refused | — |
| **effect-py-fixture-refused**: a real theme folder that sets `effect = "effect.py"` and ships one, without the opt-in, is refused | checked | Fixture `fx` (extends `full`): refused naming `run_effect_py`, its effect.py (which leaves a marker when run) never runs, no table is written | — |
| **layers-example-builds**: the layered fixture (`full`: every layer kind, an `off` layer and every blend) builds a valid ARCL table that loops | checked | Header, size and player limits; last→first step ≤ largest step inside; rebuild byte-identical; the stack uses every kind in `LAYER_KEYS` and every blend in `BLENDS`. In Docker, `lights-packets` and `lights-seamless-loop` replay it through arc-lights (and `[aurora]` the preset's table) | — |

## Assumptions and what is not covered

- Nothing here ran on arc or the real panel/controller: the panel is a pty and
  the Aura controller a model of OpenRGB's protocol. The firmware decoder is
  assumed to accept what libjpeg-turbo decodes without warnings.
- frame-budget is a measurement against a noise envelope, not a bound; for
  graphs not even that: their part is the largest history an adversarial
  search found, and check's figure is the largest of its 77 shapes per graph.
  A history no search tried could encode larger, and graph boxes dominate a
  graph theme's worst frame, so keep a margin (`winter` in arc-themes:
  227 684 B, 14 % under budget).
- The 428x142 strip support is proven on a fake port only. Unchecked on the
  device: the raw width and height fields of its 0x06 reply, one frame per
  rotation (is 90/270 the turn the strip applies?), and one JPEG whose height
  is not a multiple of 16 (does the firmware accept a partial last MCU row?).
  The 6.67" path does not depend on any of it.
- keepalive assumes an iteration (writev of one frame, plus a reload or a stats
  encode) overruns its frame period by less than 0.5 s on arc.
- A newly appearing interface with large byte counters can show one second of
  traffic above 100 000 Mb/s (only drops are treated as discontinuities).
- A bundle whose animation strips exceed the budget is accepted on reload and
  stops the player at its first frame; bundles are assumed to come from
  `arctl build`, which runs `arc-panel check`.
- Dates are checked for 2026–2125 in the C locale with TZ=America/Bogota. The
  build image (`arc-build:24.04`) has no tzdata, so the `check` that `arctl build`
  runs renders the clock in UTC, so its worst-frame figure can differ slightly
  from the one measured in Bogota time;
  arc, the unit and this suite use Bogota time.
- The properties are a script, not registered as a Haydn lever.

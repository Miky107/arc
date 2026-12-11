# arctl invariants

Every rule the players, arctl and the builder rely on without saying so, how
each is established, and what broke. Re-check all of them with one command:

    tests/invariants.sh        # Docker (linux/amd64) + uv on the Mac; ~5 min; exit 1 on any FAIL

It compiles `arc-panel` and `arc-lights` from the current sources, so it checks
the code as it stands, not the binaries in `out/bin`. It needs the built
profiles (`./arctl build themes/winter`, `themes/night`).

Status words: **proved** = argument over all inputs, backed by a check;
**exhaustive** = every input of a finite domain checked; **checked** = property
test over chosen or random inputs (bounded, not a proof); **fixed** = a
counterexample was found, reproduced by the test at commit `6fc0b3e`, and the
named commit fixes it.

## Panel (arc-panel)

| Rule | Status | How | Counterexample → fix |
|---|---|---|---|
| **splice-rst**: in a spliced frame the restart marker after framebuffer MCU row *j* is RST(*j* mod 8), for any layout of ≤ 8 regions tiling 2400 px on 16-px steps | proved + checked | Region *i* (start row *s*, *r* rows) is encoded alone with `restart_in_rows=1`, so its scan holds *r*−1 markers, renumbered from *s* (`renumber(scan, n, s)`, also in `bake`); `assemble` puts RST((*s*+*r*−1) mod 8) between regions. By induction over regions every row boundary *j* gets *j* mod 8. Checked on 222 layouts (every 1- and 2-region split, 72 random 3–8-region) and all 204 winter frames: markers in sequence, libjpeg decodes with 0 warnings, each region's pixels equal its own strip decoded alone | — |
| **splice-tables**: every strip shares DQT/DHT/SOF/DRI except the SOF height | proved (enforced) | `load_strips` and `render_region` compare each header with `same_tables` and refuse the bundle (reload) or stop on a mismatch; strips baked by another libjpeg cannot be spliced silently. All 150 strip heights 16…2400 give equal tables | — |
| **frame-budget**: every frame ≤ 266 240 B | checked | Worst frame = header + markers + largest animation strip (exact, all 204) + stats strip. Stats strip at domain extremes and per-metric most-ink values: 147 085 B. Noise envelope (every text widget's widest box filled with random pixels, rings full): 203 057 B, 24 % under budget. Not a proof: assumes no text content compresses worse than noise in its box. **check-covers-worst**: `arc-panel check` sizes the stats strip as the largest over `N_WORST` candidate vectors (`sample_worst`), and that equals the exhaustive most-ink sweep | `check` under-reported (77 378 vs 81 326 B of stats) → `b58e3db`; a single vector tuned to one theme's font under-reported others (fixture `full`: 74 164 vs 74 403 B) → two candidates |
| **text-glyphs-and-bounds**: every string a text widget can print has a glyph for each character, stays inside its region, and fits the 48-byte buffer | exhaustive | All 3 076 562 strings: cpu/ram/disk 0…100, temp unavailable or −50…150, net 0…100 000 at 0.1, uptime 0…10⁶ h, every day 2026–2125, every minute and second of a day; geometry identical to `draw_text`. Drawing is also clipped to the canvas, so no input writes out of bounds | builder baked only 2026's digits for `%Y` and `0` for `%S` → `16ba89e`; `+` flag not baked → `1abaabe` |
| **sample-in-domain**: sampled cpu ∈ 0…100, net ≥ 0 | fixed | Fake /proc: iowait going backwards gave cpu 200 %; an interface disappearing gave 1.7·10¹⁴ Mb/s | `b8fe4bb` |
| **control-envelope**: `55 AA len16 key payload ck16`, len = payload+7, ck = byte sum mod 65 536 | exhaustive | Every key × payloads 0…57 B (the 64-byte buffer's limit; callers use ≤ 2) | — |
| **image-envelope**: `len32 jpeg ck16`, ck = sum(len bytes + JPEG) mod 65 536 | proved + checked | The 32-bit sum of ≤ 266 244 bytes ≤ 67 892 220 cannot wrap. Every frame of the pty runs parsed with a valid length and checksum | — |
| **keepalive**: gap between 0x11 keepalives < 1.5 s, including stats encodes and reloads | fixed (argued + measured) | Sent when `since + 1/fps ≥ 1 s`, so a gap is < 1 s + one iteration's overrun. Measured max 1.048 s with a reload every 0.35 s. Assumes an iteration overruns its period by < 0.5 s on arc | gaps were always ≥ 1.5 s (1.58 s measured) → `2ea7ec7` |
| **reload**: SIGHUP swaps bundles between frames; a bad bundle is refused and the old one keeps playing; no use-after-free | proved + checked | Single thread; the handler only sets a flag; the spare bundle is fully loaded and primed before the swap; on failure only the spare is freed; iovecs are rebuilt each frame. Under ASan: 49 reloads in 10 s (29 applied, 23 refused, back-to-back signals), 0 reports, frames kept flowing; each applied reload sets that profile's brightness (night 30, winter 70) | — |
| **signals during start-up**: SIGHUP while loading or waiting for the panel neither kills the player nor restarts the panel | fixed | pty: SIGHUP when device info is asked | killed by SIGHUP's default action; with only the handler, EINTR looked like a silent panel → `9f290bd` |
| **load-refuses-malformed**: a corrupt bundle is refused without a memory error | checked | 3 000 (suite) and 48 000 (six seeds, once) mutations of panel.bin, glyphs.bin, rings.bin and the strips header under ASan + UBSan | truncated rings.bin read past the buffer → `e2d5ea0` |
| **screen-off-on-stop**: SIGTERM ends with `FF D9 FF D9`, pause, 0x14 [0,0]; `--keep-on-exit` ends with the clear sequence instead | checked | pty | — |
| **wake-once-and-terminates**: a silent panel gets at most one 0x01 per process, and start-up ends | proved + checked | `woke` is set before `wake_panel`, so `open_panel → wake_panel → open_panel` recurses once; the wait is ≤ 2 s + 60 × 0.25 s, then exit 1 (19.1 s measured; systemd restarts it) | — |

## Lights (arc-lights)

| Rule | Status | How | Counterexample → fix |
|---|---|---|---|
| **packets**: ≤ 20 LEDs per `EC 40`, apply flag (0x80) only on a strip's last packet, offsets in order | proved + checked | `n = min(20, leds−off)`, flag iff `off+n ≥ leds`. Replay of one full loop + wrap (6 001 frames, 47 648 packets) on a controller model equals the table | — |
| **offset-8-bit**: no 8-bit offset overflow (OpenRGB's 0x10 flag never needed) | proved | `load` refuses > 120 LEDs, so the largest offset is 100 < 256; 120 accepted (offsets 0…100), 121 refused | — |
| **nothing-when-unchanged**: an unchanged strip sends nothing | checked | 180 unchanged strips in the loop sent nothing; `off` sends 8 zero packets then 0 B in 3 s, process asleep (state S) | — |
| **refused-reload**: a broken lights bundle on SIGHUP is refused and the old one keeps playing | checked | `ARCL` with nothing after it: 'reload refused', packets keep flowing | — |
| **seamless-loop**: frame *n*−1 → frame 0 is no bigger a step than steps inside the loop | checked | Build check: frame(loop) equals frame 0 within 1 LSB. Table: wrap step 9 ≤ largest step 12 | — |
| **off-not-lost**: a stop or reload signal before the off-mode sleep is not lost | fixed | LD_PRELOAD shim raises SIGTERM on entry to `sigsuspend` | hung → `596fb9b` |
| **shrink-blank**: after a reload to fewer zones or LEDs nothing keeps the old colours | fixed | Model replay 4×40 → 1×20 | zones 1–3 and LEDs 20–39 stayed lit → `09d5242` |
| **signals during start-up** | fixed | pty as the hidraw node, SIGHUP before the config reply | killed → `cc2f76b` |

## arctl and the builder

| Rule | Status | How | Counterexample → fix |
|---|---|---|---|
| **use-atomic**: `current` always resolves to a complete profile | proved + checked | `mv -T` is one rename(2) over the old link. 2.5 M reads during 800 switches: 0 misses | — |
| **use-concurrent**: two `use` at once both succeed and the last rename wins | fixed | stub `mv` runs a second `use` inside the first one's swap | shared `.current.new` → `0821412` |
| **bad-input**: profile names that are paths and times that are not HH:MM are refused and change nothing | fixed | `use`/`schedule add` with `../profiles/winter`, `./winter`, spaces, leading `-`/`.`; `schedule remove` with a path | path names accepted; `remove` deleted a file outside the units dir → `ed391ee` |
| **schedule-bogota**: `HH:MM` means Bogota wall-clock time | checked | `systemd-analyze calendar` of the generated `OnCalendar=*-*-* 07:30:00 America/Bogota` fires at 12:30 UTC. Bogota is UTC−5 with no DST | — |
| **arctl-executable**: deploy ships a runnable arctl | fixed | tracked mode | 100644 → `6208c66` |

## Light layers (builder, `tests/inv/layers_props.py`)

| Rule | Status | How | Counterexample → fix |
|---|---|---|---|
| **layers-period-snap**: every snapped period fits the loop a whole number of times (the nearest count, sign kept, 0 stays still), so a stack ends where it began | checked | 20 000 random (loop, period) pairs; 200 random wave + gradient + breath stacks on 4×40 equal at t = 0 and t = loop within 1e-6 | — |
| **layers-palette** / **layers-blend-modes**: palettes and over/add/multiply/max compute what `docs/lights.md` states | checked | Hand-computed values on one LED; over at amount 0, multiply by white and `off` leave the colour below bit-exact; add past 255 bakes 255 | — |
| **layers-seeded-glints**: the same seed bakes the same table | checked | Two bakes with seed 5 identical, seed 6 differs, a layer without `seed` uses `[lights] seed` | — |
| **layers-refuse-malformed**: unknown kinds, keys, blends, unsorted stops, missing palettes and out-of-range values fail the build | checked | 10 malformed stacks | — |
| **layers-aurora-exact**: winter's lights.bin is byte-identical to the pre-layer aurora | proved + checked | Same floating-point operations in the same order (`docs/lights.md`, "Aurora as layers"); the preset and the written-out stack both hash to the pin | — |
| **effect-py-needs-opt-in**: a theme's effect.py runs only with `run_effect_py = true` in the theme's own theme.toml | checked | Without the key, with it only in the extended theme, and with `"yes"`: refused and the script (which writes a marker when executed) never runs; with it: runs and bakes exactly `frame(t, ctx)`, no `__pycache__` written. A wrong colour count, an unclosed loop and a missing `frame` are refused | — |
| **layers-example-builds**: the layered example (`themes/glacier`, not pinned) builds a valid ARCL table that loops | checked | Header, size and player limits; last→first step ≤ largest step inside; rebuild byte-identical. In Docker, `lights-packets[glacier]` and `lights-seamless-loop[glacier]` replay it through arc-lights | — |

## Assumptions and what is not covered

- Nothing here ran on arc or the real panel/controller: the panel is a pty and
  the Aura controller a model of OpenRGB's protocol. The firmware decoder is
  assumed to accept what libjpeg-turbo decodes without warnings.
- frame-budget is a measurement against a noise envelope, not a bound.
- keepalive assumes an iteration (writev of one frame, plus a reload or a stats
  encode) overruns its frame period by less than 0.5 s on arc.
- A newly appearing interface with large byte counters can show one second of
  traffic above 100 000 Mb/s (only drops are treated as discontinuities).
- A bundle whose animation strips exceed the budget is accepted on reload and
  stops the player at its first frame; bundles are assumed to come from
  `arctl build`, which runs `arc-panel check`.
- Dates are checked for 2026–2125 in the C locale with TZ=America/Bogota. The
  build image (`arc-build:24.04`) has no tzdata, so the `check` that `arctl build`
  runs renders the clock in UTC and reports 145 466 B instead of 147 085 B;
  arc, the unit and this suite use Bogota time.
- The properties are a script, not registered as a Haydn lever.

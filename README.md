# arc display stack

Drives the cooler LCD (HONGTAI 6.67", 2400x1080) and the ARGB fans (ASUS Aura
USB, Direct mode) of a headless Linux server, with two small static C players
and a theme builder that runs on another machine.

- `panel/arc-panel.c`: plays a bundle on the LCD. Animation strips are
  pre-encoded and sent by sendfile; the stats strip's bands are re-encoded only
  when a value they show changes (or a history graph scrolls). A static musl
  binary, about 0.4 MB RSS (docs/players-small.md).
- `panel/arc-bake.c`: build-machine tool that bakes video frames into
  animation strips; only it links the JPEG decoder.
- `lights/arc-lights.c`: plays a baked colour loop on the Aura controller
  through hidraw. About 0.07 MB RSS.
- `tools/arctl_build.py`: compiles a theme folder (`<dir>/theme.toml`, kept
  anywhere) into a profile.
- `arc/arctl`: on the server, `arctl use|list|status|schedule`.

## Build and deploy (from the build machine)

Needs Docker (linux/amd64), `uv` and `ffmpeg`.

```sh
make                        # static players, then one profile per theme folder in ../arc-themes
make THEMES=~/my-themes     # or any folder of theme folders
make test                   # invariants and the byte-for-byte pin (on test fixtures)
make deploy HOST=arc        # players, units and profiles (only changed files travel);
                            # a running player whose binary changed is restarted
ssh arc 'arctl list'        # the deployed profiles; then: arctl use PROFILE
```

`make` stops with an error if `THEMES` holds no folder with a `theme.toml`.
From a themes checkout: `make -C ../arc THEMES=$PWD` and
`make -C ../arc deploy THEMES=$PWD`.

## Themes

arc is the engine; it ships no themes and depends on none. Themes are an
input, kept in their own repository (the owner's collection is the private
`arc-themes`, checked out next to this one) or anywhere else.

A theme is a folder with a `theme.toml` and the assets it names (fonts,
images, video); the profile takes the folder's name. Paths are relative to the
file that names them, and a remote source is `{ url, sha256 }`, fetched once
into the build cache and checked. `extends = "../base/theme.toml"` inherits a
sibling theme and overrides parts of it. Numbers named in `[vars]` can be
used anywhere as `${expression}` (numbers, vars, `+ - * / // %`, brackets): a
string that is only `${...}` becomes the number, one inside a longer string
(an ffmpeg filter) is replaced by it. They resolve after `extends`, so a child
that changes a var moves everything computed from it; a var may use the vars
above it. Build one folder with
`./arctl build path/to/theme --out build/profiles`, or a folder of them with
`make THEMES=path/to/themes`.

The schema, by example: `tests/fixtures/themes/full/theme.toml` uses every
region, static, widget and layer kind, a graph with two series among them
(`dim` and `aurora` show `extends`, lights off and the aurora preset; `sources`
declares metric sources and graphs one; `strip90` and `strip270` are a 428x142
screen at both rotations, `left` the same with the stats region first and its
split a var).

```toml
[vars]                 # name = number or "${expression}", used elsewhere as "${...}"
[panel]                # fps, brightness 0..100, JPEG quality, size (the device's landscape), font_dir
[panel.device]         # the screen: port, usb, reports, framebuffer, rotation (default: the 6.67")
[panel.fonts]          # name = { file, size, weight?, tabular? }
[[panel.regions]]      # left to right, in any order and widths, each starting on a 16-row framebuffer boundary:
                       # kind = "video" (source, start, duration, ffmpeg filter)
                       # or "stats" (gradient = [top, bottom])
[panel.sources.NAME]   # a metric read from a file: path, key?, field?, scale?, offset?, rate?, range
[[panel.static]]       # baked into a stats region: text, line, rect, image
[[panel.widgets]]      # live: text (printf or strftime format, missing), ring, bar, graph;
                       # metric: cpu temp ram disk net_down net_up uptime_h clock date, or a source
[lights]               # kind = "baked" or "off"; effect = layers | aurora | effect.py
[[lights.layers]]      # docs/lights.md
```

Fonts take `file` and `size`, plus `weight` (a variable font's weight axis)
and `tabular = true` (every digit as wide as the widest, so changing numbers
don't shift). Static elements are `text`, `line`, `rect` (`at`, `size`,
`radius`, `color`) and `image`; the build stops if a font lacks a character
that a static text or a widget can print.

The device defaults to arc's HONGTAI 6.67" panel and states how the player
finds and drives the screen; nothing about a screen is compiled into the player:

```toml
[panel.device]
port = "hongtai-cdc"        # the display port (the player's only one: HONGTAI over CDC-ACM)
usb = "33c3:7792"           # vendor:product of the ttyACM ports to try
reports = [2400, 1080]      # the width and height the screen answers in device info (0x06)
framebuffer = [1080, 2400]  # width x height of the JPEG it takes
rotation = 90               # 90: landscape x is framebuffer row x, y is column W-1-y; 270: row H-1-x, column y
```

The landscape is the framebuffer turned, so `size` is `[framebuffer height,
framebuffer width]` (both at most 2400). Regions tile it left to right and each
starts on a 16-row framebuffer boundary (at 270 the framebuffer runs from the
right); only the region at the framebuffer's end may have a width that is not a
multiple of 16. A strip like the 428x142 one is
`reports = [428, 142]`, `framebuffer = [142, 428]`, `size = [428, 142]`.

A metric source reads a number from a file once a second: after the first
`key` (or from the start), skip `field` numbers, then `value * scale + offset`,
or for `rate = true` its change per second; clamped to `range`. A missing file,
key or number shows the widget's `missing` text, and the file is tried again on
the next sample. Paths are absolute, printable, without spaces, `.` or `..`
components, at most 127 bytes; up to 8 sources:

```toml
[panel.sources.pressure]
path = "/proc/pressure/cpu"   # "some avg10=1.25 avg60=..."
key = "avg10="
range = [0, 100]
```

A history graph draws the last `window` seconds of a metric (built-in or a
source; not the clock or the date) as an antialiased line over a translucent
fill, newest at the right, optionally with a second series on the same scale:

```toml
[[panel.widgets]]
region = 1
kind = "graph"
metric = "net_down"
at = [80, 850]                # the box (landscape, region-local); nothing is drawn outside it
size = [1040, 150]
window = 180                  # seconds shown ...
period = 2                    # ... one sample every period s (the mean of the values in it):
                              # window / period samples, 2..the box's width
scale = "auto"                # or [lo, hi]: fixed, values clamped to it
floor = 2                     # auto: the top is lo + (floor - lo) * 2^k, the smallest that holds
                              # every sample shown (lo defaults to 0)
line = "#8fb4ff"
fill = "#8fb4ff"              # default: the line's colour
fill_alpha = 0.3              # 0..1 (0: no fill; default 0.18)
line_width = 2                # 0.25..16 px in steps of 0.25, at most half the height
grid = { count = 5, color = "#141c2b", width = 1 }  # horizontal lines, baked into the background
second = { metric = "net_up", line = "#c9a3ff", fill_alpha = 0.3 }
```

The player keeps each sample in 16 bits (within 2^-12 of the graph's height)
in a ring per graph; a graph starts empty when the player starts and fills
from the right, a sample with no value is a gap, and a reload onto a graph of
the same metrics, period and scale keeps the history. Every sample scrolls the
graph, so every band its box spans is encoded again: on the 6.67" panel about
1.3 ms of CPU for three 1040-wide graphs (docs/players-small.md), which the
period divides (`winter`: three 976-wide graphs every 3 s, 1.25 ms of stats
work per second against 1.21 for its old rings). A graph's worst case for the frame budget is a value that
swings between the bottom and the top every sample or two; `arc-panel check`
sizes every graph at its worst history, so a theme with large graphs may need
a longer period, a lower box or a thinner line to fit (`winter` in
arc-themes is sized this way).

Fan effects are declared in the theme as a stack of layers (solid, gradient,
wave, breath, glints) with palettes, blend modes and periods that snap to the
loop; the `aurora` preset is three of them.
A theme may instead ship `effect.py`, which runs on the build machine only with
`run_effect_py = true` in its own theme.toml. Schema and the trust boundary:
`docs/lights.md`.

## Screens off

The players run as user services; a short system step keeps the HONGTAI
screens from showing their factory animation (docs/screens-off.md). When
`arc-panel` starts it turns off every other screen of its USB id that no player
drives (`--keep-others` in the unit leaves them). A system unit turns every
screen off at poweroff, reboot and halt, and a udev rule turns each screen off
as soon as it appears (boot, hard reset), unless a player drives it. Both need
root once: `make deploy` prints the command when they are missing or changed,

```sh
ssh -t arc 'sudo ~/.local/bin/arctl system install'
```

## Checks

- `tests/run.sh`: builds the players and the fixture themes in
  `tests/fixtures/themes` (no real theme, no network: the test video is made
  with ffmpeg), runs the invariants (`docs/invariants.md`) and compares the
  bundles and a deterministic frame against `tests/pin.sha256`. Test outputs go
  to `build/test/`, never to the deployed `build/profiles`.
- `bench/short.sh`: a 2-minute campaign on the host. It alternates baseline and
  candidate players, measuring panel and lights in parallel, with
  `bench/measure.sh`.

Design notes: `docs/design-profiles.md`.

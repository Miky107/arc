# arc display stack

Arc drives a 2400×1080 cooler LCD, a 428×142 strip and ASUS Aura ARGB fans
on a headless Linux x86-64 PC. GitHub Actions builds two archives on pushes
to main, version tags and manual runs. Download the artifact for the
desired commit and unpack the artifact ZIP on the build host.

## Use the prebuilt packages

On a Linux x86-64 build host (Ubuntu 24.04), with ffmpeg for video, curl
for remote sources and SSH and rsync for deployment, run

```sh
sha256sum -c SHA256SUMS
tar xzf arc-builder.tar.gz
arc-builder/arctl build ../arc-themes/winter --out profiles
arc-builder/arctl deploy arc profiles winter
ssh arc '~/.local/bin/arctl use winter'
```

Deploy copies the players, service templates and selected profiles. It
refreshes changed running players and prints any remaining system setup.
The CI artifact excludes private themes. Supply them only on the build host.

For an offline installation, copy the verified `arc-runtime.tar.gz` to
Arc and run the following as the player user.

```sh
tar xzf arc-runtime.tar.gz
./arc-runtime/install.sh
```

The installer leaves profiles and running services untouched. Import a
built profile under `~/.local/share/arc/profiles/` before selecting it.
The runtime needs a shell and systemd for management. It requires no
compiler, Python, Docker, ffmpeg or theme sources.

## Components

- Rust compiles theme inheritance, expressions, fonts, graphics, animation
  metadata and LED layers into checked bundles. The build host uses
  `arc-bake` (C) for JPEG strips and the shipped panel player for previews.
- Zig handles pacing, reloads and changed HID windows with fixed buffers.
  C handles Linux device access, signals and service notifications.
- The C panel player streams pre-encoded animation and re-encodes only
  dirty bands. A second instance handles the strip. C helpers exchange
  profiles and optionally upload boot clips.

## Build from source

Development requires Rust stable, Zig 0.14.1, Docker (linux/amd64), make
and ffmpeg. Tests use uv and a full Git checkout. `tests/reference.sh` stages
the historical Python/Pillow compiler in `build/reference`. Neither archive includes it.

```sh
make THEMES=../arc-themes
make test                 # reference fixtures, invariants and byte pins
make native-test          # native fixtures and portable record comparisons
make package              # on Linux x86-64, write both kits to out/dist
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
declares metric sources and graphs one; `marks` draws bars as marks; `rise` has
bars that fill upwards and texts that travel with them; `orbit` has rings with a
head, texts that follow them and turned fonts; `strip90` and `strip270` are a 428x142
screen at both rotations, `left` the same with the stats region first and its
split a var; `duo` is `full` plus a design for a second screen, `[strip]`;
`off` is `full` with the panel and the fans off).

```toml
[vars]                 # name = number or "${expression}", used elsewhere as "${...}"
[panel]                # fps, brightness 0..100, JPEG quality, size (the device's landscape), font_dir;
                       # or kind = "off": the panel off (no other key read)
[panel.device]         # the screen: port, usb, reports, framebuffer, rotation (default: the 6.67")
[panel.fonts]          # name = { file, size, weight?, tabular?, angle? }
[[panel.regions]]      # left to right, in any order and widths, each starting on a 16-row framebuffer boundary:
                       # kind = "video" (source, start, duration, ffmpeg filter)
                       # or "stats" (gradient = [top, bottom])
[panel.sources.NAME]   # a metric read from a file: path, key?, field?, scale?, offset?, rate?, range
[[panel.static]]       # baked into a stats region: text, line, rect, image
[[panel.widgets]]      # live: text (printf or strftime format, or a label; missing; travel or follow a ring's head),
                       # ring (any arc, optionally with a head), bar (filled, upwards or marks), graph;
                       # metric: cpu temp ram disk net_down net_up uptime_h clock date, or a source
[strip]                # optional: a second screen, the same keys as [panel] (strip.device required)
[lights]               # kind = "baked" or "off"; effect = layers | aurora
[[lights.layers]]      # docs/lights.md
```

### Everything off

`[panel] kind = "off"` turns the 6.67" panel off for the profile, as `[lights]
kind = "off"` does the fans: the profile has no `panel/` bundle (its manifest
says `"panel": {"kind": "off"}`) and the panel's other keys are not read, so a
child theme can switch off its parent's panel. `arc-panel.service` runs the
player with `--optional`: on `arctl use` onto such a profile it stops the panel
as it does on any stop (abort, `0x14 [0,0]`: a real off, nothing drawn),
releases the port and sleeps until the next `arctl use`, which wakes the panel
and plays again. A profile without `[strip]` does the same to the strip, but
the strip goes off this way only if it was being driven (it ignores `0x14`
while idle; docs/screens-off.md). An everything-off theme:

```toml
[panel]
kind = "off"

[lights]
kind = "off"
```

Fonts take `file` and `size`, plus `weight` (a variable font's weight axis),
`tabular = true` (every digit as wide as the widest, so changing numbers
don't shift) and `angle` (degrees, counterclockwise: every text in the font,
static or live, is turned about its anchor, as a rubber stamp is; the builder
turns each glyph about its origin and the player runs the pen along the turned
baseline, in Q14 steps). A text widget whose `format` has no conversion is a
label: it prints the format as it is (`%%` as `%`; `missing` defaults to it). Static elements are `text`, `line`, `rect` (`at`, `size`,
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
pixels = "jpeg"             # what a frame is: "jpeg" (length, JPEG, checksum), or the bare
                            # framebuffer as RGB565, "rgb565le" or "rgb565be" (stats regions only)
```

The landscape is the framebuffer turned, so `size` is `[framebuffer height,
framebuffer width]` (both at most 2400). Regions tile it left to right and each
starts on a 16-row framebuffer boundary (at 270 the framebuffer runs from the
right); only the region at the framebuffer's end may have a width that is not a
multiple of 16. A strip like the 428x142 one is
`reports = [428, 142]`, `framebuffer = [142, 428]`, `size = [428, 142]`.

### A second screen: `[strip]`

A theme may design a second screen, such as arc's 428x142 strip, in a
`[strip]` table with exactly the keys of `[panel]` (`fps`, `brightness`,
`quality`, `size`, `font_dir`, `fonts`, `regions`, `static`, `widgets`,
`sources`) and its own `[strip.device]`. The builder hands the table to the
same panel builder, unchanged, and writes an ordinary panel bundle to
`<profile>/strip` (its preview is `.previews/<name>.strip.jpg`); `arc-panel
check` sizes its worst frame like the panel's. arc's strip
(`TXW813-NV3007-2.99inch-hor`) does not decode JPEG: it takes the bare
framebuffer as little-endian RGB565 (`pixels = "rgb565le"`, 121 552 B a frame,
seen on arc), so its design has stats regions only (backgrounds, statics,
widgets; no video), drawn as for the panel and packed instead of encoded. A theme without `[strip]`
builds exactly as before: no `strip/`, the same bytes. Chosen over a list of
screens or a `[panel.strip]` sub-table because it needs no new code path in
the builder or the player: a strip bundle is a panel bundle for another
device. Rules: `[strip.device]` is required (the default device is the 6.67"
panel), and it must not report the panel's size on the panel's USB id, since
each player finds its screen by that size. A child theme inherits its parent's
strip; `strip = false` drops it. A still name at 1 frame a second is enough:

```toml
[strip]
fps = 1
size = [428, 142]
font_dir = "fonts"
fonts = { name = { file = "Michroma-Regular.ttf", size = 34 } }
regions = [{ kind = "stats", x = 0, width = 428, gradient = ["#15181d", "#15181d"] }]
static = [{ region = 0, kind = "text", text = "WINTER ARC", font = "name", at = [214, 71],
            anchor = "mm", color = "#8d9aab" }]

[strip.device]
port = "hongtai-cdc"
usb = "33c3:7792"
reports = [428, 142]
framebuffer = [142, 428]
rotation = 90          # arc's strip: the picture turned clockwise into the buffer (seen on arc)
pixels = "rgb565le"
```

On arc, `arc-strip.service` (a user unit, a second `arc-panel` with `--bundle
~/.local/share/arc/current/strip --optional --keep-others`) plays it: it finds
the screen by the size the bundle names, reloads on `arctl use` like the
panel, and when a profile has no strip design it drives nothing and leaves the
strip alone. Enable it once: `systemctl --user enable --now arc-strip.service`
(`make deploy` says so while it is not).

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

A bar may instead be drawn as marks (`style = "marks"`; the default, `"fill"`,
is the coloured bar): a small image repeated along the box for the part the
value has not reached, another in the final place, and one at the value, like
a row of beads that something walks along and picks up:

```toml
[[panel.widgets]]
region = 0
kind = "bar"
style = "marks"
metric = "cpu"
at = [190, 420]
size = [1096, 52]             # every image fits in the box, centred on its height
mark = "dot.png"              # RGBA, repeated every `pitch` px
pitch = 38
last = "big-dot.png"          # optional: the final place (default: mark)
head = "walker.png"           # optional: at the value
track = "#101010"             # optional, as for a filled bar
```

The places run from the box's right edge (the last image ends there) back to
its left, `pitch` apart; the head's left edge moves from the box's left edge
at 0 to its right edge minus the head's width at 100. A place keeps its image
while its centre is right of the head's centre (without a head, right of
`x + width * value / 100`); the head is drawn over them. Images are
straight-alpha RGBA, at most 256x256 and 16 per theme (one file is stored
once, in the bundle's `sprites.bin`); the box takes no `colors` or `ramp`. A
change of value re-encodes only the bands between the old and the new head
(plus the widest mark either side). A theme without a marked bar bakes the same
bytes as before; a player older than marks refuses a bundle that has them
(`trailing bytes in panel.bin`).

A filled bar may rise instead (`direction = "up"`; the default is `"right"`),
like the mercury in a thermometer, and a text may travel with its value
(`travel = [dx, dy]`), like the reading beside that mercury:

```toml
[[panel.widgets]]
region = 0
kind = "bar"
direction = "up"
metric = "cpu"
at = [231, 360]               # the box: 0 % at its bottom edge, 100 % fills it
size = [33, 500]
colors = ["#c7372f", "#c7372f"]

[[panel.widgets]]
region = 0
kind = "text"
metric = "cpu"
format = "%d%%"
font = "value"
at = [317, 860]               # where the anchor is at 0 % (here: the bar's bottom edge)
anchor = "lm"
color = "#1f2a3d"
travel = [0, -500]            # its move at 100 %: up by the bar's height, so it rides the top
```

A rising bar of box X, Y, W, H at p % fills the rows from Y + H - floor(H p /
100) to the box's bottom, every column, in its ramp's colour (`colors`, `ramp`
and `track` as for a bar that fills to the right). A travelling text is drawn
as without `travel` with its anchor moved by (dx p / 100, dy p / 100), rounded
toward zero, where p is its own metric's percentage as a bar takes it (0 when
unavailable, clamped to 0..100), so a text and a bar of the same metric, with
dy = -H, move together. The clock and the date do not travel, and bars drawn as
marks run to the right only. Every text stays inside its region: ink that
would lie past the region's right (bottom) edge moves the whole text back in,
and then past its left (top) edge, onto that edge, so a long value or a travel
past an edge is moved rather than cut. A change of value re-encodes the bands of the
bar's box and of the text's ink before and after (a vertical move: the same
columns). A theme without them bakes the same bytes as before; an older player
draws such a bar to the right and such a text still, so deploy the players with
the theme (`make deploy` does).

A marked bar may also show a sprite at the places the value has reached, and
stagger its places, like footprints that fill in as something walks along:
`reached = "print-ink.png"` (drawn at every place whose centre is not right of
the head's; without it those places are empty) and `stagger = 14` (every second
place, the 2nd, 4th, ..., drawn 14 px lower, negative: higher; the places'
sprites and the stagger are centred on the box's height together, so each must
fit in it with the stagger). A theme without them keeps the bytes of a marked
bar from before (the record's last two bytes, `reached` + 1 and `stagger`, were
zero).

A ring draws an arc from `start` over `sweep` degrees (clockwise from 3
o'clock; a negative sweep runs counterclockwise), the part the value has reached
in its colour (`colors`, `ramp`, `track` as before). The defaults, 135 and 270,
are the gauge rings always drew; `start = -90, sweep = 360` is a clock face
from the top. A ring may carry a `head`, an image that moves round it with the
value, and texts may follow the head:

```toml
[[panel.widgets]]
region = 0
kind = "ring"
id = "cpu"                    # what a following text names
metric = "cpu"
center = [900, 560]
radius = 212                  # the arc's outer edge; it is `width` px thick inwards
width = 4
start = -90                   # from the top ...
sweep = 360                   # ... clockwise, all the way round at 100
colors = ["#c2412a", "#c2412a"]
head = "planet-cpu.png"       # RGBA, centred on the arc's centre line at the value

[[panel.widgets]]
region = 0
kind = "text"
metric = "cpu"
format = "cpu"                # a label (no conversion)
follow = "cpu"
at = [40, -6]                 # an offset from the head's centre
anchor = "ls"
font = "name"
color = "#ff8a5c"
```

The head's centre at value `pct` is the point at `start + sweep * pct / 100`
degrees on the arc's centre line (`radius - width / 2` from the centre), rounded
half up; the builder bakes the 101 centres, so the player does no trigonometry,
and refuses a head that would leave its region at any value. The head is drawn
at every value, 0 too (at the arc's start), over the arc. A following text is
laid out from the head's centre plus `at`; when the extent of any text that
follows the same ring would cross the region's left or right edge, they are all
mirrored (the offset's x negated, `l` and `r` anchors swapped), so a planet's
name and value flip together to its other side near the edge; a text still
past an edge after that is moved back inside like any other. A following
text's change key is its text, the followed ring's value and whether its texts
are mirrored, so it moves exactly when the head (or the flip) does; a text
follows or travels, not both. Heads share `sprites.bin` with marks (16
images a theme), at most 8 a theme; a bundle with heads carries them in a
section after the marks (a marks count of 0 when it has none), and a player
older than heads refuses it.

Fan effects are declared in the theme as a stack of layers (solid, gradient,
wave, breath, glints) with palettes, blend modes and periods that snap to the
loop; the `aurora` preset is three of them.
Migrate legacy `effect.py` themes to layers or the aurora preset before
building. The native compiler rejects executable effects even when the
old opt-in is set. See [light effects](docs/lights.md).

## Screens off

The players run as user services; a short system step keeps the HONGTAI
screens from showing their factory animation (docs/screens-off.md); the
6.67" panel's own start and sleep videos are black clips
(docs/panel-boot-video.md). When
`arc-panel` starts it sends 0x14 to every other screen of its USB id that no
player drives, drawing nothing (`--keep-others` in the unit leaves them). The
off step draws black frames only on a screen that reports a `--frames` size
(the units name the 6.67" panel's, 2400x1080, the one screen they are proven to
turn off); the strip ignores 0x14 when idle and is never drawn black as a fake
off. A system unit turns every
screen off at poweroff, reboot and halt, and a udev rule turns each screen off
as soon as it appears (boot, hard reset), unless a player drives it; at boot
it tries again for up to 40 s (the panel can still be on 2.8 s after it
enumerates), so a player that starts meanwhile takes the screen instead of the
step failing. Both need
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

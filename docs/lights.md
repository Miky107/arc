# Light effects in a theme

The fans play a baked loop: `arctl build` samples the effect at `fps` for
`loop_seconds` and writes every LED of every frame into `lights/lights.bin`
(the ARCL table arc-lights plays; the player never computes colour). A theme
describes the effect in one of three ways, chosen by `[lights] effect`:

| `effect` | What runs | Where it is described |
|---|---|---|
| `"layers"` (default) | the builder's layer engine | `[[lights.layers]]` in theme.toml |
| `"aurora"` | the same engine, a built-in stack | `[lights.params]` (kept for older themes) |
| `"effect.py"` | Python shipped in the theme folder | `effect.py`, with `run_effect_py = true` |

`kind = "off"` instead of `"baked"` turns the fans off.

## `[lights]`

```toml
[lights]
kind = "baked"        # or "off"
effect = "layers"     # default
fps = 25              # 1..100, in steps of 0.01 (10 and 12.5 work)
loop_seconds = 240    # the table repeats after this
zones = 4             # 1..8 fans (ARGB headers)
leds = 40             # 1..120 LEDs per fan
level = 1.0           # global brightness applied when quantising
seed = 1              # default seed of glints layers
```

The table is `fps × loop_seconds × zones × leds × 3` bytes (25 fps, 240 s, 4 × 40
LEDs: 2.9 MB). `fps × loop_seconds` must be a whole number of frames, so the
loop plays in exactly `loop_seconds`.

### Frame rate and what it costs on arc

The player sends a strip's 20-LED windows only when they change (see "What the
player sends" below). In a moving effect nearly every window changes every
frame, so the work on arc follows `fps`: about 8 hidraw writes per frame for
4 × 40 LEDs. A slow theme (a breath or a drift over tens of seconds) can set
`fps = 10` or `fps = 12.5`: 60 % or 50 % fewer writes than at 25 fps. Each
colour then holds for 100 or 80 ms, so the motion is less smooth. That is the
theme's choice; the engine does not lower it.

### What the player sends

`lights.bin` is a 16-byte header, `ARCL`, then version (u16), rate (u16), zones (u8),
off (u8), leds (u16), frames (u32), little-endian, then the table. In version 1
the rate is whole frames per second (1..100). In version 2 it is hundredths
(100..10000, so 12.5 fps is 1250). The builder writes version 1 whenever `fps`
is whole, so a table at a whole `fps` is byte-identical to the one older
builders wrote.

Per frame, for each strip that differs from what the controller holds,
arc-lights sends the strip's 20-LED windows that differ and then its last window.
The last window carries the apply flag (0x80) that makes the controller show the
strip. It is sent even when its colours are unchanged, because OpenRGB only ever
applies on a strip's last window. An unchanged strip sends nothing. Every
5 seconds the player sends every window once, so a controller that lost its
colours gets them back. `tests/inv/lights_props.py` replays the packets on a
controller model and checks two things: the frames the controller shows equal
the table, and they equal what the player before this change left it showing.

## Layers

Layers are drawn bottom to top, starting from black. For each frame and each
LED a layer computes a **field** `v` (its shape, usually 0..1); its
**palette** turns `v` into a colour `C`; its **amount** `a` says how strongly
it applies; its **blend** combines `C` with the colour below.

```toml
[[lights.layers]]
kind = "gradient"            # solid | gradient | wave | breath | glints | off
palette = ["#06183a", "#8fd0f0"]
blend = "over"               # over (default) | add | multiply | max
amount = 1.0                 # 0..1, or "field" to use v itself
period = 24.0                # kind-specific keys below
```

Unknown keys are refused, so a typo fails the build instead of being ignored.

### Kinds and their field

| kind | keys (default) | field `v` |
|---|---|---|
| `solid` | — | 1 everywhere; the palette has one colour |
| `gradient` | `axis` (`"leds"`, `"zones"`, `"both"`), `period` (0 = still) | position along the axis, 0 at the first LED (or zone). Still: the last LED is 1. With a period it scrolls `v = (position + t/period) mod 1`, the position runs over `n` steps instead of `n − 1` and the palette wraps back to its first colour, so a fan ring has no seam |
| `wave` | `cycles` (1), `period` (required; 0 = still), `phase_per_zone` (0), `range` (`"full"`) — or `components = [{cycles, period, phase_per_zone}, …]` | the mean `s` of `sin(2π(u·cycles + t/period) + zone·phase_per_zone)` over the components, `u = led/leds`; `range = "full"` maps it to `(s+1)/2`, `"positive"` to `max(0, s)` |
| `breath` | `period` (required), `depth` (0.25, at most 0.5) | `(1 − depth) + depth·sin(2πt/period)`, the same on every LED: it swings between `1 − 2·depth` and 1. Defaults: palette `["#ffffff"]`, blend `multiply`, amount `"field"`, so it dims everything below by `v` |
| `glints` | `mean_interval`, `duration`, `seed` ([lights] `seed`) | 0, or `sin²(π·age/duration)` while a glint is alive. Per frame and per zone a glint is born with probability `(1/fps)/mean_interval` at a random LED, from `random.Random(seed)`: the same seed bakes the same table. Default amount `"field"` |
| `off` | anything | skipped (switch a layer off without deleting it) |

A positive period moves a wave or gradient toward LED 0; a negative one the
other way. Give two glints layers different seeds, or they glint together.

### Periods snap to the loop

Every period is replaced by the nearest period that fits a whole number of
times in the loop, sign kept: `k = max(1, round(loop / |period|))`,
`period' = ±loop / k`. In a 240 s loop, 17 s becomes 17.14 s (14 cycles), 29 s
becomes 30 s and 23 s becomes 24 s. Glints repeat with the loop itself (a
glint born near the end wraps to the start). So every stack ends where it
began, and the builder checks it: `frame(loop_seconds)` must equal frame 0
within one step of 255, or the build fails.

### Palettes

- `["#a", "#b", "#c"]`: evenly spaced over 0..1 (one colour: constant).
- `[[0.0, "#a"], [0.6, "#b"], [0.6, "#c"], [1.0, "#d"]]`: stops at positions;
  rising, in 0..1; two stops at one position make a hard edge.

Between stops `pa` and `pb` the colour is `a + (b − a)·f` with
`f = (v − pa)·(1/(pb − pa))`; below the first stop and above the last the end
colours hold.

### Blends

Per channel, with `x` the colour below (0..255 floats), `C` the layer's
colour and `a` its amount:

| blend | result | note |
|---|---|---|
| `over` | `x + (C − x)·a` | `a` is coverage: 0 leaves `x`, 1 replaces it |
| `add` | `x + C·a` | brightens; the output clamps at 255 |
| `multiply` | `x · (C/255) · a` | a filter: white with `a = 1` leaves `x`, `a` scales the factor (0 = black) |
| `max` | `max(x, C·a)` | lighten |

The result is quantised once, after the last layer: `floor(x·level + 0.5)`
clamped to 0..255.

### Example: a slow ice-blue breathing gradient

A theme that extends another (here a sibling folder `base`) and only replaces
its fans. The test fixture `tests/fixtures/themes/full` has a stack with every
kind and blend.

```toml
extends = "../base/theme.toml"

[lights]
loop_seconds = 48

[[lights.layers]]          # deep blue to ice and back, drifting round each fan
kind = "gradient"
axis = "leds"
period = 24.0
palette = ["#06183a", "#1f5c9e", "#8fd0f0"]

[[lights.layers]]          # a soft brighter crest travelling the other way
kind = "wave"
cycles = 1.0
period = -16.0
phase_per_zone = 1.57
range = "positive"
palette = ["#000000", "#203848"]
blend = "add"

[[lights.layers]]          # brightness between 60 % and 100 % every 8 s
kind = "breath"
period = 8.0
depth = 0.2
```

An `extends` theme that sets `[[lights.layers]]` replaces the parent's whole
stack (TOML arrays are not merged); other `[lights]` keys are inherited.

## Aurora as layers

The aurora effect, formerly Python inside the builder, is three layers; the
`aurora` preset expands `[lights.params]` into exactly these, and a theme can
write them out as `[[lights.layers]]` instead:

| aurora (old code) | layer |
|---|---|
| `v = max(0, (sin₁ + sin₂)/2)` | `wave`, `range = "positive"`, two `components` (`cycles_per_led_span` → `cycles`) |
| `lerp(night, steel, min(1, 1.4·v))`, then `lerp(·, ice, (v − 0.75)/0.25)` above 0.75 | the same wave's palette: stops night @ 0, steel @ 1/1.4, steel @ 0.75, ice @ 1 |
| `c · ((1 − depth) + depth·sin(2πt/P))` | `breath` (multiply by white, amount = field) |
| `lerp(c, glint, sin²(π·age/duration))` | `glints`, palette `[glint]`, over, amount = field, seed = `[lights] seed` |

With the original parameters (the fixture `tests/fixtures/themes/aurora`) the
`lights.bin` is byte-identical to the one the old code baked (its sha256 is in
`tests/pin.sha256` and in `layers-aurora-exact`, which checks both the preset
and the written-out stack). This is exact, not approximate, because every layer
repeats aurora's floating-point operations in the same order:

- Over black at amount 1 is `0 + (C − 0)·1 = C`.
- Over at amount 0 is `x + (C − x)·0 = x`, which is aurora's "no glint".
- Multiply by white is `x · 1.0 · m = x · m`.
- In the palette, the segment from 0 to 1/1.4 computes `v · (1/(1/1.4))`, and
  `1/(1/1.4)` is exactly 1.4 in IEEE double. The segment from 0.75 to 1
  computes `(v − 0.75)·4`, exact because 4 is a power of two. That is why
  a written-out stack gives the stop as `0.7142857142857143` (the shortest
  decimal of 1/1.4).
- Glints draw from the random generator in aurora's order.

## effect.py: theme code (a trust boundary)

When layers are not enough, a theme folder may ship `effect.py`:

```toml
[lights]
kind = "baked"
effect = "effect.py"
run_effect_py = true   # required: I have read effect.py and let the builder run it
fps = 25
loop_seconds = 60
[lights.params]        # free-form, passed to the script as ctx.params
speed = 2.0
```

```python
# <theme folder>/effect.py
import math

def frame(t, ctx):
    """Colours at time t (seconds, 0 <= t <= ctx.loop_seconds).

    Return zones*leds (r, g, b) values, zone by zone, LED by LED, as numbers in 0..255
    (the builder applies level, rounds and clamps). frame(ctx.loop_seconds) must equal
    frame(0): use ctx.snap(period) for every period.
    ctx: fps, loop_seconds, zones, leds, frames, seed, params, snap(period).
    """
    v = 127.5 + 127.5 * math.sin(2 * math.pi * t / ctx.snap(10.0))
    return [(0, v / 3, v)] * (ctx.zones * ctx.leds)
```

**This runs Python from the theme on the build machine**, with your user's
permissions: it can read and write your files and reach the network. A theme
is code once it ships `effect.py`. The builder therefore runs it only when the
theme's **own** `theme.toml` (the folder being built, not a theme it extends)
sets `run_effect_py = true` (the boolean, nothing else); otherwise the build
stops before reading the file. The key makes the choice visible in the theme;
it does not make an untrusted script safe. Read `effect.py` before building a
theme you did not write. Nothing of it reaches arc: only the baked table does.

The script is executed, not imported (no `__pycache__` is written into the
theme), and is a make dependency of the profile. The same checks as for layers
apply: the count of colours per frame, and a loop that closes within one step.

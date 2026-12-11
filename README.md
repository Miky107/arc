# arc display stack

Drives the cooler LCD (HONGTAI 6.67", 2400x1080) and the ARGB fans (ASUS Aura
USB, Direct mode) of a headless Linux server, with two small static C players
and a theme builder that runs on another machine.

- `panel/arc-panel.c`: plays a bundle on the LCD. Animation strips are
  pre-encoded and spliced; the stats strip is re-encoded only when a value
  changes. About 2.3 MB RSS.
- `lights/arc-lights.c`: plays a baked colour loop on the Aura controller
  through hidraw. About 0.8 MB RSS.
- `tools/arctl_build.py`: compiles a theme folder (`themes/<name>/theme.toml`) into a profile.
- `arc/arctl`: on the server, `arctl use|list|status|schedule`.

## Build and deploy (from the build machine)

Needs Docker (linux/amd64), `uv` and `ffmpeg`.

```sh
make                        # static players, then one profile per theme folder
make THEMES=~/my-themes     # themes can live anywhere
make test                   # invariants and the byte-for-byte pin
make deploy HOST=arc        # players, units and profiles (only changed files travel)
ssh arc 'arctl use winter'
```

## Themes

A theme is a folder with a `theme.toml` and the assets it names (fonts,
images); the profile takes the folder's name. Paths are relative to the file
that names them, and a remote source is `{ url, sha256 }`, fetched once into
the build cache and checked. `extends = "../winter/theme.toml"` inherits a
theme and overrides parts of it (see `themes/night`). A theme can live
anywhere: `./arctl build path/to/theme --out build/profiles`.

Fonts take `file` and `size`, plus `weight` (a variable font's weight axis)
and `tabular = true` (every digit as wide as the widest, so changing numbers
don't shift). Static elements are `text`, `line`, `rect` (`at`, `size`,
`radius`, `color`) and `image`; the build stops if a font lacks a character
that a static text or a widget can print.

Fan effects are declared in the theme as a stack of layers (solid, gradient,
wave, breath, glints) with palettes, blend modes and periods that snap to the
loop; winter's aurora is three of them and `themes/glacier` is a small example.
A theme may instead ship `effect.py`, which runs on the build machine only with
`run_effect_py = true` in its own theme.toml. Schema and the trust boundary:
`docs/lights.md`.

## Checks

- `tests/run.sh`: builds everything, runs the invariants (`docs/invariants.md`)
  and compares the bundles and a deterministic frame against `tests/pin.sha256`.
- `bench/short.sh`: a 2-minute campaign on the host. It alternates baseline and
  candidate players, measuring panel and lights in parallel, with
  `bench/measure.sh`.

Design notes: `docs/design-profiles.md`.

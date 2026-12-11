# arc display stack

Drives the cooler LCD (HONGTAI 6.67", 2400x1080) and the ARGB fans (ASUS Aura
USB, Direct mode) of a headless Linux server, with two small static C players
and a theme builder that runs on another machine.

- `panel/arc-panel.c`: plays a bundle on the LCD. Animation strips are
  pre-encoded and spliced; the stats strip is re-encoded only when a value
  changes. About 2.3 MB RSS.
- `lights/arc-lights.c`: plays a baked colour loop on the Aura controller
  through hidraw. About 0.8 MB RSS.
- `tools/arctl_build.py`: compiles a TOML theme (`themes/`) into a bundle.
- `arc/arctl`: on the server, `arctl use|list|status|schedule`.

## Build and deploy (from the build machine)

Needs Docker (linux/amd64) and `uv`.

```sh
mkdir -p media && curl -L -o media/steamboat-willie-1928-720p.webm \
  'https://upload.wikimedia.org/wikipedia/commons/transcoded/5/5f/Steamboat_Willie_%281928%29_by_Walt_Disney.webm/Steamboat_Willie_%281928%29_by_Walt_Disney.webm.720p.vp9.webm'
./arctl bin                      # static players into out/bin
./arctl build themes/winter.toml # bundle into build/profiles/winter
./arctl deploy arc               # binaries, units and profiles to the host
ssh arc 'arctl use winter'
```

## Checks

- `tests/run.sh`: builds everything, runs the invariants (`docs/invariants.md`)
  and compares the bundles and a deterministic frame against `tests/pin.sha256`.
- `bench/short.sh`: a 2-minute campaign on the host. It alternates baseline and
  candidate players, measuring panel and lights in parallel, with
  `bench/measure.sh`.

Design notes: `docs/design-profiles.md`.

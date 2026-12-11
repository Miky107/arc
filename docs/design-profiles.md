# Profiles, themes and schedules for arc's display stack

Status: Shape A approved by the owner (2026-12-10) and built as arctl.

A design record, kept as written. The names it uses are historical:
winterpanel, winterlights and winterctl are today's arc-panel, arc-lights and
arctl, and `~/.local/share/winter` is `~/.local/share/arc`. The "winter" and
"night" profiles are examples of the owner's themes, which now live in their own
repository (arc-themes); arc itself depends on no particular theme.

## Problem

winterpanel and winterlights hard-code one look (layout, colours, text, effect).
The owner wants other styles, theme switching and time rules (for example, lights
off at night) without editing or recompiling C, and without giving back the RSS
and CPU won by moving off Python.

## Scenarios (they become the acceptance criteria)

1. **Switch theme.** `winterctl use <profile>` on arc. Within 2 s the panel and
   fans show the new profile; nothing is compiled; the daemons' RSS stays within
   the budget measured for the current theme (+10%). Check: `winterpanel run
   --once` output matches the builder's reference image; RSS from /proc.
2. **Night rule.** At 22:00 the "night" profile applies (fans off, panel at 30%
   brightness); at 07:00 the day profile returns. Survives reboot. Check:
   `systemctl --user list-timers`, the daemons' log of the switch, a look at the case.
3. **New content.** A new clip (any video, start, length, tint) or a new stats
   layout is a theme-file edit plus a build on the Mac and a deploy; no C change.
   Check: build succeeds; scenario 1 check on the new bundle.
4. **Bad bundle.** A bundle with a frame over the 260 KB budget, a split that is
   not on a 16-row boundary or a missing file is rejected by the builder; if one
   reaches arc anyway, the daemon refuses it on reload and keeps showing the
   previous profile. Check: a seeded bad bundle.
5. **Rollback.** Earlier bundles stay on arc; `winterctl use <old>` restores one.
6. **Cost.** Steady state: no image or effect computation beyond the stats
   strip encode when a value changes, and then only for the bands a changed
   widget touches; per panel frame one writev of the in-memory pieces (header,
   stats scan, markers) and one sendfile of the animation strip from its file
   (a pread + writev fallback where the port refuses sendfile; sendfile to a
   pty works on Linux 6.18, unchecked on arc's ttyACM); at most one hidraw
   packet set per changed lights frame. Check: the `panel-cpu` / `lights-cpu`
   comparisons in run c4345930, and `bench/local.sh` (docs/players-small.md).

## Shape A (recommended): compiled bundles + dumb players + systemd timers

- **Theme file** (TOML, authored on the Mac): regions, widgets, fonts, colours,
  video source and tint, lights effect script and parameters.
- **Builder** (`winterctl build`, Python + Pillow + ffmpeg, Mac only) turns a theme
  into a **bundle**: baked animation strips, per-region backgrounds, glyph atlases
  for exactly the characters the widgets can print, ring maps, a widget table,
  and for lights a baked looping colour table (every LED, every frame). It
  validates the frame budget, MCU alignment and periodicity.
- **winterpanel** becomes a generic player: it plays anim regions and draws a
  small fixed set of widget kinds (text with a metric format, ring, bar) from the
  table. **winterlights** becomes a pure player: it preads frame i of the colour
  table and sends only changed strips. Any effect expressible in Python works.
  (Built: effects are layer stacks declared in the theme, or an opt-in
  `effect.py`; see `docs/lights.md`.)
- **Profile** = a directory on arc (`~/.local/share/winter/profiles/<name>/`) with
  a panel bundle, a lights bundle (or `off`) and settings (brightness, level).
  `current` is a symlink; `winterctl use` swaps it atomically and sends SIGHUP;
  daemons validate the new bundle before switching.
- **Schedules** are systemd user timers that run `winterctl use <profile>`.
  Nothing extra stays resident.

Owners: the builder owns validation and every pixel decision; the daemons own
timing, I/O and live metrics; systemd owns time.

Costs: a build step on the Mac for any new look; new *kinds* of widget or metric
still need C (rare). Bundles cost disk (about 12 MB per video), not RSS.

## Shape B (rejected): runtime config interpreted by C

C parses TOML/JSON at start, renders fonts with FreeType and computes effects from
an expression set. Changes need no build, but the daemon gains a parser, FreeType
and font files (more RSS and code), effect variety is limited to what C
implements, and every new idea is a C change anyway. Rejected: it moves cost into
the always-running process, against the owner's main constraint.

## Shape C (rejected): back to Python with a config file

Most flexible, but returns to ~87 MB RSS and per-frame rendering.

## Open assumptions

- 16-row alignment of panel regions (regions start on 16-row framebuffer
  boundaries) is acceptable.
- A looping lights table of about 4 minutes hides the repeat of random glints.
- Time rules are wall-clock (America/Bogota); sunrise-based rules would need a
  small timer generator, not daemon changes.

## Removal plan on arc (after arctl is verified)

Run only after: BIOS 2604 confirmed, `arctl status` shows arc-panel and
arc-lights active with the winter profile, the owner has seen the panel and
lights, and the bench sets are recorded. Order matters: the udev rule must be
in place before OpenRGB (whose package rule may be what grants hidraw access)
is removed.

| # | What | Why it goes | Command |
|---|------|-------------|---------|
| 1 | udev rule for the Aura hidraw | arc-lights needs it before OpenRGB leaves | from the Mac `scp arc/udev/70-arc-aura.rules arc:arc-70-aura.rules`, then on arc `sudo install -m644 ~/arc-70-aura.rules /etc/udev/rules.d/70-arc-aura.rules && sudo udevadm control --reload && sudo udevadm trigger -s hidraw` then `ls -l /dev/hidraw*` shows group plugdev, `id` shows plugdev |
| 2 | old Python lights service | replaced by arc-lights | `systemctl --user disable --now winter-lights.service && mv ~/.config/systemd/user/winter-lights.service ~/.trash/` |
| 3 | OpenRGB server unit | Python lights used it; arc-lights talks to hidraw directly | `systemctl --user disable --now openrgb-server.service && mv ~/.config/systemd/user/openrgb-server.service ~/.trash/` |
| 4 | OpenRGB package | unused | `sudo apt remove openrgb` (then `sudo apt autoremove` after reading what it lists) |
| 5 | old Python panel service and wrapper | replaced by arc-panel | `systemctl --user disable --now hongtai-panel.service && mv ~/.config/systemd/user/hongtai-panel.service ~/.local/bin/hongtai-panel ~/.trash/` |
| 6 | Python panel data (site-packages, 204 JPEG frames, script) | unused | `mv ~/.local/share/hongtai-panel ~/.trash/` |
| 7 | Python lights data | unused | `mv ~/.local/share/winter-lights ~/.trash/` |
| 8 | C prototype test copies | superseded by arctl players | `mv ~/.local/share/winter ~/.local/bin/winterpanel ~/.local/bin/winterlights ~/.trash/` |
| 9 | preview image | scratch | `rm /tmp/winter_preview.png` |
| 10 | BIOS capsule copy | only after BIOS 2604 is confirmed by `sudo dmidecode -s bios-version` | `rm ~/A5557.CAP` |
| 11 | reload the user manager | drop removed units | `systemctl --user daemon-reload && systemctl --user reset-failed` |
| 12 | empty the trash | after a few days without problems | `rm -r ~/.trash` |

Moving to `~/.trash` first keeps every step reversible until step 12.
`mkdir -p ~/.trash` before step 2.

Not removed: the `dialout` and `plugdev` group memberships (arc-panel and
arc-lights need them), and `~/.ssh` changes on the Mac (`AddressFamily inet6`).

# Screens off: no factory animation

A HONGTAI screen that receives no frames shows its factory animation. arc has
two of them on one USB serial number: the 6.67" panel (2400x1080) and a
428x142 strip. The owner never wants to see the animation. Before the screens-off
work it showed:

1. after a hard reset (the panel boots afresh when USB power returns);
2. from power-on until the user service `arc-panel` starts, about 2 minutes;
3. always on the strip, which nothing drove.

The strip ignores `0x14` while idle (below), so it cannot be turned off from
the host, only driven: `arc-strip.service` plays the profile's strip design
(`[strip]` in the theme, README) on it. A profile without one leaves the strip
alone.

What arc knows about the protocol (fw 3.4, `panel/arc-panel.c`): `0x14 [0,0]`
after an aborted stream turns the screen off (as the vendor app does at
Windows shutdown), and it stays off on standby power; device info (`0x06`)
then answers `"diplay_on":false` (or nothing, on older firmware); `0x01`
restarts a screen, which re-enumerates in about 6 s with its display on.

## What runs, and when

| When | What | Unit |
|---|---|---|
| A screen's port appears: boot, a hard reset, any re-enumeration | `arc-panel off --screen /dev/ttyACMn --frames 2400x1080 --retry 40`: off unless a player drives it; a screen not off yet is tried again for up to 40 s (below) | udev `71-arc-screens.rules` starts `arc-screen-off@ttyACMn.service` (system, `User=` the owner, no default dependencies) |
| `arc-panel run` starts | its own screen is found by USB id and reported size; then every other screen of that USB id that no player drives gets `0x14` alone, before live mode starts; nothing is drawn on it (`--keep-others` leaves them) | `arc-panel.service` (user) |
| `arc-panel run` stops | its screen off (abort, pause, `0x14 [0,0]`), then the port is released | `arc-panel.service`, `arc-strip.service` (user) |
| `arctl use` onto a profile whose panel is off (`[panel] kind = "off"`: no `panel/`) | the panel player's stop (abort, pause, `0x14 [0,0]`), the port released; it sleeps until the next SIGHUP, which wakes the panel (`0x01`) and plays | `arc-panel.service` (user, `run --optional`) |
| the profile has a strip design (`<profile>/strip`) | a second `arc-panel run --optional --keep-others` finds the strip by its reported size and drives it; on `arctl use` onto a profile without one it stops driving it (its stop, then the port is released) and sleeps until the next SIGHUP | `arc-strip.service` (user) |
| poweroff, reboot, halt | `arc-panel off --usb 33c3:7792 --frames 2400x1080`: every screen of the id that is not driven goes off | `arc-screens-off.service` (system, `User=` the owner, does its work on stop, ordered before `user@UID.service` so it stops after it) |

All of it is generic: screens are found by USB id (in the unit and the udev
rule, one line per id) and nothing depends on a theme. The size a screen reports
is used only by `run`, to pick the screen its bundle names.

### Which screens get which command

- **Driven** means a process holds the port with `flock(2)`. The player takes
  it (with `TIOCEXCL`) when it opens a port and keeps it until it exits; `off`
  and the idle step try it without blocking and leave a held port alone,
  printing `driven by a player; left alone`. root honours the flock (it ignores
  `TIOCEXCL`), so this holds whichever user runs the step.
- **The screens lock** (`~/.local/share/arc/screens.lock`, `--lock FILE`)
  serialises finding and claiming screens: `run` holds it from its search
  until the idle step is done; `off` holds it while it works (each waits up to
  60 s, then goes on without it). When the player restarts its own screen
  (`0x01`), the screen re-enumerates and udev starts the off step for the new
  port; that step waits for the lock, then finds the port held and leaves it
  alone. Without the lock it turned the screen off before the player took it
  back, and the player gave up (pty property `off-waits-for-restart`, control
  run).
- **The off sequence** for a screen that is not driven: (1) clear, 300 ms,
  abort, 20 ms, `0x14 [0,0]`, device info; (2) only if it still answers
  display on and it reports a `--frames` size: live mode (`0x11`), three black
  frames of the size it reports, abort, `0x14`, device info. Step 2 is the
  path proven on the panel just after it enumerates (journal at boot: `screen
  off (answers display off after live mode and black frames, then 0x14
  (2400x1080))`); the units list only that size. A screen that reports any
  other size never gets a frame or live mode, so a screen that ignores `0x14`
  is not left showing drawn black as a fake off. None writes a setting. A
  screen that answers nothing, or answers that its display is off, counts as
  off; an answer without the display state does not.
- **Why no fake off.** Earlier versions went on to live mode alone and to
  black frames (also with width and height swapped) on every screen. On the
  strip neither ever turned it off, and what the frames left was black drawn
  on a screen that was still on. The rule now: frames only where they end in
  a real off, named by the size the screen reports (`--frames WxH`, in the
  system units), with no state kept about devices. The trade-off: a new screen
  kind that needs frames to go off gets none until its size is added to the
  units; one that is listed but does not go off after them is left with the
  black frames (the panel never has, and `off` says so if it does).
- **Seen on arc** (`arc-panel info`, fw 3.4 on both): the strip
  (`TXW813-NV3007-2.99inch-hor`, bcdDevice 0200, `angle: 90`) opens and
  answers device info like the panel (281 B, 2 ms, `diplay_on` present), and
  still answered `diplay_on: true` after three rounds of step 1. Which later
  step turns it off is for the device to show (`arc-panel off --screen
  /dev/ttyACM0` names it). With all four steps it still answered
  `diplay_on: true` (fw 3.4, 3f6ada0). By sight (2026-12-11): six rounds of
  clear, abort, `0x14 [0,0]` while it showed the factory animation never
  darkened it; after a live stream and the player's stop (abort, `0x14`) it went
  black and stayed black while device info still said `diplay_on: true`. So the
  flag does not report the strip's display state, and the off results above,
  judged by it, say nothing about what the strip showed.
- **Pixel format.** Driven with arc's JPEG frames (a strip90-like bundle,
  8.6 KB frames) the strip showed coloured static, not the design. The vendor
  app treats every model whose string contains `2.99` as "SPI-class", which
  takes a bare RGB565 frame (no length, no checksum) instead of JPEG
  (kechie/hongtai-panel, `protocol.py`, from the app's `checkIsSPI`; untested
  on hardware there). Our strip is `TXW813-NV3007-2.99inch-hor`. Frame-only
  experiments on arc (2026-12-11, 0x11 and frames only): a 142x428 RGB565 frame
  without envelope shows a clean picture, turned 90 degrees as the JPEG
  framebuffer is; its colours are little-endian (sent big-endian, red, green,
  blue and yellow showed blue, red, green and pink/magenta, exactly the bytes
  read the other way); the landscape picture turned clockwise into the buffer
  reads upright (landscape x is buffer row x, y is column 141 - y). Hence
  `pixels = "rgb565le"`, framebuffer `[142, 428]`, `rotation = 90`.
- **ModemManager** ran on arc. The screens call themselves CDC modems (AT
  commands), so it would probe each one as it appears; the udev rule sets
  `ID_MM_DEVICE_IGNORE=1` for the USB id.

### The boot step tries again

Boot on 2026-12-12 (journal, `arc-screen-off@ttyACM1`): the panel enumerated
at 00:42:41.92; its off step had the screens lock first and, at 00:42:44.71
(+2.8 s), after both steps (`0x14`, then live mode, three black frames and
`0x14`), the panel still answered `diplay_on: true`; the step exited 1 and the
unit showed as failed. The players were already waiting on the lock (they
started at 00:42:44.05) and the panel player took the panel at 00:42:45.54, so
nothing else touched it meanwhile: the panel was not yet ready to go off. On the
boot before (2026-12-11 22:43) the same step turned it off at +3.6 s.

So the udev-started step takes `--retry 40`: a screen that is not off is tried
again with the same sequence 2, 4, 8, 15 and 15 s later while fewer than 40 s
have passed, with the screens lock released in between. It ends as off when the
screen takes it, as `driven by a player; left alone` when a player took the
port meanwhile (exit 0 either way), and fails only after the bound, saying so.
Nothing new is sent: each round is the sequence above, and `--frames` keeps
black frames to the 2400x1080 panel. The shutdown step keeps one round, as
before. A strip that no player drives (a profile without a strip design)
still fails the step after 40 s: it ignores `0x14` while idle and its flag
says display on, which matches what it shows (the factory animation).

### Profiles with the panel off

A theme with `[panel] kind = "off"` builds a profile without `panel/`, and
`arc-panel.service` runs `run --optional`, like the strip player: `arctl use`
onto such a profile makes the panel player stop its screen (abort, pause,
`0x14 [0,0]`, the same stop as at shutdown), release the port and sleep; the
next `arctl use` onto a designed profile wakes the panel (`0x01`) and plays it.
Started on such a profile (boot, a restart), the player writes nothing; the
udev step has turned the panel off. The strip goes off with the same stop when
the profile before had a strip design, since it goes off after a live stream;
when nothing drove it (after a boot into such a profile, or from a profile
without a strip design), it stays on its factory animation, and nothing short
of driving it would change that.

### When a screen is not turned off

`arc-panel off` prints one line per screen saying which case it is: `screen
off (answers display off)` or `(no answer to device info after 0x14)`;
`driven by a player; left alone`; `not turned off: cannot open it (open:
Permission denied)` (the call that failed and its errno); `write failed
(...)`; or `still answers display on after 0x14` / `device info after 0x14
names no display state`, followed by the last answer as it came (bytes
outside printable ASCII as `\xNN`). An answer without the display state is not
counted as off.

`arc-panel info --usb 33c3:7792` (or `--screen /dev/ttyACMn`) shows what a
screen is and answers, read only: its USB attributes (`bcdDevice`, product,
interface), the modem lines, anything it sends unasked, then its answer to
device info alone and after the clear sequence, with the time to the first
byte. It sends nothing else (no `0x14`, no restart, no write opcode) and leaves
a port a player holds alone.

### Shutdown order

At shutdown systemd stops units in the reverse of their start order. The
system unit is ordered `Before=user@UID.service`, so it stops after the
owner's user manager: `arc-panel` has already turned its own screen off and
released the port, and the system step then turns off every screen of the id
(the panel again, which is harmless, the strip, and any screen a player that
was killed left on). If the user manager is still running, or a player still
holds a screen, that screen is skipped and left to its player, which turns it
off when it stops. Either way every screen ends with `0x14`, and nothing is
drawn after it (pty property `shutdown-off-order` runs both orders). USB keeps
power until the kernel powers off, after every unit has stopped.

### Start-up signals (Type=notify)

`arctl use` sends SIGHUP to the players. With `Type=simple`, `systemctl start`
returns at fork, before exec, and a SIGHUP in that window killed the player
(seen on arc: `NRestarts=1`). The players now install their handlers first
thing in `main`, then send `READY=1` (`panel/sdnotify.h`) before loading a
bundle; the units are `Type=notify`. `arctl use` signals only active units
(`systemctl is-active`), and a unit is active from READY on. A switch made
before READY is read by the first load, which comes after it. A SIGHUP that
interrupts the READY send itself makes the player send it again.

Deploy restarts a running player whose binary changed (`arctl restart-changed`,
from the `cksum` recorded at the last deploy); a reload alone kept the old
binary, which refused a profile in a newer bundle version.

## The boot window: the trade-off chosen

The animation shows from power-on until something turns the screen off or
draws on it. Two ways to shorten that:

- **Early off (chosen).** The udev-started step turns each screen off as soon as
  its port appears and the owner's home is mounted, early in boot (no default
  dependencies, so it does not wait for `basic.target`). The user service stays
  as it is: `arctl use`, `status` and the schedule timers keep working, and
  nothing new runs as a system service besides the short off step. The cost:
  the panel is dark, not animated, until `arc-panel` starts (about 2 minutes
  today), and the player must then restart it (`0x01`: the screen re-enumerates in about 6 s and the player
  waits 10 s in all), so the theme appears about 10 s later than it would on a
  screen that was left on. Whether the screen shows
  its boot animation during those 6 s is not known. The same restart already
  happens after every clean reboot, since the screen stays off on standby
  power.
- **The player as a system service with `User=`** would draw sooner and need no
  restart on a cold boot, but `arctl use`, `status` and the timers talk to the
  user manager (`systemctl --user`), so they would all change, and the race
  between the off step and a player that is about to start would need its own
  coordination. Not done.

The 2 minutes are the user manager starting late, and that is the larger
problem. Find what it waits for with
`systemd-analyze critical-chain user@$(id -u).service` (a `network-online`
or `remote-fs` dependency with a timeout is a common cause); with that fixed,
early off costs only the restart.

The first seconds after power-on cannot be covered by anything on the host: the
screen boots into its animation as soon as it has USB power, before the kernel
has enumerated it. Only a setting in the screen itself could change that (see
the research below).

## What is proven, and what needs the device

On the fake port (pty, `tests/inv/panel_tty.py`; `tests/invariants.sh` runs
everything):

- `idle-screen-off-at-start`: the other screen gets exactly one `0x14`, before
  live mode on the driven screen, and no frame, `0x11` or `0x01`.
- `keep-others-leaves-them`: with `--keep-others` the other screen gets nothing.
- `panel-player-off-profile`: the panel player (`--optional`) on a SIGHUP onto
  a profile without `panel/` ends with abort and `0x14 [0,0]`, releases the
  port and sends nothing more to either screen; back onto `full` it restarts
  the panel once and plays; started on the off profile it writes nothing.
- `off-retry`: with `--retry` a screen that ignores `0x14` in the first round
  goes off in the second (exit 0); one a player flocks after the first round is
  left alone (exit 0); one that never goes off fails after the bound.
- `off-no-fake-off`: a screen that would go off only after frames, without
  `--frames` for its size, gets no frame and no `0x11` (one `0x14`); with its
  size listed it goes off after three black frames that decode at its size;
  a screen that ignores `0x14` gets exactly clear, abort, `0x14`, device info;
  a player's idle step draws nothing on it.
- `strip-player-optional`, `strip-player-stops-while-idle`: with no strip
  design the strip player writes nothing and holds no port; a SIGHUP onto one
  drives the strip (raw 142x428 little-endian frames, the landmark where
  rotation 90 puts it), another SIGHUP reloads it, a
  SIGHUP onto a profile without one ends with abort and `0x14`, releases the
  port and stays quiet; back onto one, it drives again; SIGTERM while it waits
  ends it at once.
- `two-players-own-screens`: the strip player, given both screens, sends the
  6.67" one only the clear sequence and device info and drives the strip; the
  panel player then leaves the strip alone as driven; both reload on SIGHUP and
  their frames keep flowing.
- `idle-skips-driven-screen`: a screen another player drives gets no clear and
  no `0x14` from the second player, and its frames keep flowing.
- `off-honours-flock`: a port held only with `flock` (no `TIOCEXCL`) is left
  alone; after it is released, it gets one `0x14`. A seeded fault (the claim
  ignores the flock) fails it.
- `shutdown-off-order`: the off step while the player runs leaves the driven
  screen alone; after the player stopped, it turns everything off; every
  screen's last command is `0x14`, nothing drawn after it.
- `off-waits-for-restart`: an off step started during the player's restart
  sends nothing to that screen; control: with another lock file it turns the
  screen off and the player gives up.
- `hup-at-ready` and `lights-hup-at-ready`: with the notify queue full, the
  player blocks inside its READY send; its SIGHUP and SIGTERM handlers are
  already in place, a SIGHUP sent there does not end it, READY then arrives,
  and the panel loads the profile switched with the signal. Seeded faults
  (READY before the handlers; no retry after EINTR) fail both.
- `deploy-restarts-changed` (`tests/inv/arctl_props.sh`): only a running
  player whose binary changed is restarted.
- `system-install` (`tests/inv/arctl_props.sh`): `sudo arctl system install`
  renders the units for the sudo user (`User=`, `Before=user@UID.service`, the
  `ExecStop` path), installs the udev rule, `systemd-analyze verify` passes,
  and it runs daemon-reload, enable, start and `udevadm control --reload`;
  `system check` is 1 before and 0 after; it refuses to run as non-root,
  without `SUDO_USER`, or for root.

Only on the device:

- a design played by arc-strip on the real strip, and its RSS and CPU on arc;
- whether the panel takes step 1 seconds after it enumerates;
- that `arc-screen-off@.service` starts early enough at boot, and the ordering
  at a real poweroff (`journalctl -b -1 -u arc-screens-off` shows the step);
- what the panel shows during the restart after an early off.

Install: `make deploy` prints the one command when the system units are
missing or changed: `ssh -t arc 'sudo ~/.local/bin/arctl system install'`.
No password is stored. To remove:
`sudo systemctl disable --now arc-screens-off.service` and delete
`/etc/systemd/system/arc-screen*-off*.service` and
`/etc/udev/rules.d/71-arc-screens.rules`.

## Research: a power-on setting in the screen (read only)

Nothing was sent to a screen for this. Sources: the open-source HONGTAI
clients [kechie/hongtai-panel](https://github.com/kechie/hongtai-panel)
(`hongtai_panel/protocol.py`, README),
[dinoyoshi/serial-lcd-panel-client](https://github.com/dinoyoshi/serial-lcd-panel-client)
(`docs/PROTOCOL.md`, `src/devices/hongtai/*.ts`), and
[knec14-sketch/EOne-Screen](https://github.com/knec14-sketch/EOne-Screen)
(`txw818.py`). One write-up (a Medium article on a LovingCool cooler) could not
be read (HTTP 403). turing-smart-screen-python drives other screens (Turing,
XuanFang), not HONGTAI.

**Established (stated by a source that tested it):**

- No documented opcode sets the power-on content, disables the factory
  animation, or stores an image or video in the screen. The vendor app
  (Jungle Leopard Display 1.0.79) has `upload`, `runTheme`, `setStartUpMedia`,
  `showMediaPic` and `playEmptyPic`, and each one is an empty function
  (dinoyoshi PROTOCOL.md).
- Firmware 4.6 (TaiXin TXW818 controller) contains `sys_cfgs.startup_video_addr`,
  `sys_cfgs.sleep_video_addr`, `display_start_video` and `display_sleep_video`,
  and `AT+SAVE_PHOTO` / `AT+SAVE_AVI` / `AT+SAVE_H264` text commands. The AT
  console does not answer on the USB serial port (probably a debug UART), and
  no reachable command was found that sets them. How `sys_cfgs` is stored is
  not known.
- The only confirmed flash write is OTA: `0x0C` with `F2 FF`, a 32-bit size and
  four zeros, then the raw image. A wrong image bricks the screen. **Never send
  `0x0C`.** `0x23` (set serial number, inside a fixed sequence ending in
  `0x01`) is also a write traced in the vendor app; avoid it too.
- Without a fresh frame (or `0x11` in live mode) the screen returns to the
  factory animation in about 3 s (EOne-Screen); polling with `0x06` does not
  reset that watchdog.
- Device info keys seen: `uid`, `width`, `height`, `diplay_on` (sic),
  `brightness`, `i_blocks`, `i_block_size`, `i_block_free`, `i_path`, `model`,
  `version` (a string), `shape`, `region`, `angle`; `i_*` suggest an internal
  file system, and none of these names a startup mode. No source says the
  brightness is stored.

**Opcodes named but not exercised by any source (inferred names only):**

| Opcode | Name in the sources | Gate | Relevance |
|---|---|---|---|
| `0x14` | motion timeout before screen-off | — | arc sends `0x14 [0,0]` and the screen goes off. If the payload is a timeout, `[0,0]` may mean "off now", and a non-zero value may mean "off after N without data" instead of the factory animation. Unknown units; unknown whether it is kept across a USB reset (the hard reset suggests it is not). |
| `0x15` | motion timeout | fw ≥ 2.8 | EOne-Screen sends `0x15 [0x00, 0x03]` on connect, meaning undocumented. |
| `0x21` | close | fw ≥ 3.1 | the dinoyoshi client sends it before closing the port; effect undocumented. |
| `0x26` | realtime-play timeout | fw ≥ 4.1 | possibly what happens when live mode stops; arc's screens are fw 3.4, so probably absent. |

**Risk and what to ask the owner before trying.** None of these is known to
write flash, but none is known not to. The lowest-risk experiment is `0x14`
with a non-zero payload (arc already sends `0x14`): send it once in live mode,
stop sending frames, and see whether the screen goes dark instead of showing
the animation, and whether that survives a `0x01` restart and a USB power
cycle. Next, `0x21` on stop instead of, or before, `0x14`. Each needs the
owner's approval first; `0x0C`, `0x23` and anything AT-like stay off limits.
If none of them persists, the factory animation at power-on (the seconds before
the host can enumerate the screen) cannot be removed from the host side.

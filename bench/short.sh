#!/bin/sh
# Short campaign (~2 min): old stack stopped once; 5 alternating rounds of
# baseline (players in ~/.local/bin with ~/.local/share/arc/profiles) and candidate
# (players and profile in ~/.local/share/arc/cand), panel and lights measured
# concurrently in their own scopes; warmup 2 s, 8 x 1 s windows.
#   short.sh [PROFILE]   the profile both sides play (default: the current one)
set -u
M=$HOME/.local/share/arc/measure.sh
C=$HOME/.local/share/arc/cand
P=${1:-$(basename "$(readlink "$HOME/.local/share/arc/current")")}
[ -n "$P" ] && [ -d "$HOME/.local/share/arc/profiles/$P" ] || { echo "short.sh: no profile '$P'" >&2; exit 2; }
out=$HOME/.local/share/arc/bench/short-$(date +%Y%m%d-%H%M%S)
mkdir -p "$out"
old="hongtai-panel winter-lights openrgb-server" # units of the stack arc replaced (not themes)
for u in $old; do systemctl --user stop "$u"; done
PB="env TZ=America/Bogota $HOME/.local/bin/arc-panel run --bundle $HOME/.local/share/arc/profiles/$P/panel --keep-on-exit"
PC="env TZ=America/Bogota $C/bin/arc-panel run --bundle $C/profiles/$P/panel --keep-on-exit"
LB="$HOME/.local/bin/arc-lights --bundle $HOME/.local/share/arc/profiles/$P/lights"
LC="$C/bin/arc-lights --bundle $C/profiles/$P/lights"
for r in 1 2 3 4 5; do
  $M panel-base-$r --warmup 2 --windows 8 -- $PB > "$out/panel-baseline-$r.json" & $M lights-base-$r --warmup 2 --windows 8 -- $LB > "$out/lights-baseline-$r.json"; wait
  $M panel-cand-$r --warmup 2 --windows 8 -- $PC > "$out/panel-candidate-$r.json" & $M lights-cand-$r --warmup 2 --windows 8 -- $LC > "$out/lights-candidate-$r.json"; wait
done
# memory breakdown of each candidate, outside the timed windows
for p in "$PC" "$LC"; do
  $p >/dev/null 2>&1 & pid=$!; sleep 3
  pp=$(pgrep -P $pid || echo $pid); [ -r /proc/$pp/smaps_rollup ] || pp=$pid
  echo "== $p"; grep -E "^(Rss|Pss|Anonymous|Private_Dirty|Shared_Clean)" /proc/$pp/smaps_rollup
  awk '/^[0-9a-f]+-/{name=$6} /^Rss:/{if($2>0) r[name]+=$2} END{for(n in r) print r[n], n}' /proc/$pp/smaps | sort -rn | head -6
  kill $pid; wait $pid 2>/dev/null
done > "$out/smaps.txt"
for u in $old; do systemctl --user start "$u"; done
echo done > "$out/DONE"; echo "$out"

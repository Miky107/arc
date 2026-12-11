#!/bin/sh
# Measure one stack on arc: run CMD in a transient user scope (its own cgroup),
# discard a warmup, then take N one-second windows of CPU (cgroup cpu.stat
# usage_usec, all processes of the stack together). Prints one JSON object.
#
#   measure.sh LABEL [--warmup S] [--windows N] [--stop "unit unit"] -- CMD...
#
# --stop names user services to stop first (so the device is free) and restart after.
# Counters: peak_rss_kb (sum of VmHWM over the scope's processes at the end),
# rss_kb_end (sum of VmRSS), writes (sum of /proc/PID/io syscw over the windows),
# errors (stack died before the end = 1), cgroup memory.peak (includes page cache).
set -eu
label=$1; shift
warmup=10; windows=60; stop=""
while [ $# -gt 0 ]; do
  case $1 in
    --warmup) warmup=$2; shift 2 ;;
    --windows) windows=$2; shift 2 ;;
    --stop) stop=$2; shift 2 ;;
    --) shift; break ;;
    *) echo "measure.sh: unknown option $1" >&2; exit 2 ;;
  esac
done
[ $# -gt 0 ] || { echo "measure.sh: no command" >&2; exit 2; }

for u in $stop; do systemctl --user stop "$u" 2>/dev/null || true; done
sleep 2
unit="arcbench-$label-$$"
started_ms=$(date +%s%3N)
load_start=$(cut -d' ' -f1 /proc/loadavg)
systemd-run --user --scope --quiet --unit="$unit" -- "$@" >"/tmp/$unit.log" 2>&1 &
i=0
while ! cg=$(systemctl --user show -p ControlGroup --value "$unit.scope" 2>/dev/null) || [ -z "$cg" ]; do
  i=$((i + 1)); [ $i -gt 50 ] && { echo "measure.sh: scope did not start" >&2; exit 1; }; sleep 0.1
done
cgdir=/sys/fs/cgroup$cg

usage() { awk '/^usage_usec/{print $2}' "$cgdir/cpu.stat" 2>/dev/null || echo 0; }
pids() { cat "$cgdir/cgroup.procs" 2>/dev/null; }
sum_field() { # $1 = file under /proc/PID, $2 = field name
  t=0
  for p in $(pids); do v=$(awk -v f="$2" '$1==f":" || $1==f {print $2}' "/proc/$p/$1" 2>/dev/null); t=$((t + ${v:-0})); done
  echo $t
}

sleep "$warmup"
errors=0
w0=$(sum_field io syscw)
prev=$(usage)
next=$(date +%s.%N)
series=""
k=0
while [ $k -lt "$windows" ]; do
  next=$(awk -v n="$next" 'BEGIN{printf "%.6f", n + 1}')
  now=$(date +%s.%N)
  d=$(awk -v n="$next" -v t="$now" 'BEGIN{d=n-t; if (d<0) d=0; printf "%.6f", d}')
  sleep "$d"
  cur=$(usage)
  [ -n "$(pids)" ] || errors=1
  series="$series${series:+,}$((cur - prev))"
  prev=$cur
  k=$((k + 1))
done
w1=$(sum_field io syscw)
peak=$(sum_field status VmHWM)
rss=$(sum_field status VmRSS)
mpeak=$(cat "$cgdir/memory.peak" 2>/dev/null || echo 0)
nprocs=$(pids | wc -l)
load_end=$(cut -d' ' -f1 /proc/loadavg)
finished_ms=$(date +%s%3N)
systemctl --user stop "$unit.scope" 2>/dev/null || true
for u in $stop; do systemctl --user start "$u" 2>/dev/null || true; done

cmdjson=$(printf '%s ' "$@" | sed 's/\\/\\\\/g; s/"/\\"/g; s/ $//')
printf '{"label":"%s","command":"%s","host":"%s","cores":%s,"warmup_s":%s,"window_s":1,"cpu_us":[%s],' \
  "$label" "$cmdjson" "$(hostname)" "$(nproc)" "$warmup" "$series"
printf '"counters":{"peak_rss_kb":%s,"rss_kb_end":%s,"writes":%s,"errors":%s,"processes":%s,"cgroup_memory_peak_kb":%s},' \
  "$peak" "$rss" "$((w1 - w0))" "$errors" "$nprocs" "$((mpeak / 1024))"
printf '"load_start":"%s","load_end":"%s","started_ms":%s,"finished_ms":%s,"log":"/tmp/%s.log"}\n' \
  "$load_start" "$load_end" "$started_ms" "$finished_ms" "$unit"

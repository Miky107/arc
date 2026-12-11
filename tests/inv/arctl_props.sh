#!/bin/sh
# arctl (arc side) properties, with systemctl stubbed (test container: dash, coreutils, systemd-analyze).
#   sh arctl_props.sh ARCTL [PROFILE_A PROFILE_B]   (two profile names; default: the fixtures full and dim)
set -u
ARCTL=$(readlink -f "$1")
A=${2:-full} B=${3:-dim}
fails=0
prop() { if [ "$2" = 0 ]; then echo "PASS $1 $3"; else echo "FAIL $1 $3"; fails=$((fails + 1)); fi; }

T=$(mktemp -d); export HOME=$T/home ARC_HOME=$T/arc; mkdir -p "$HOME" "$T/bin"
for p in "$A" "$B"; do mkdir -p "$ARC_HOME/profiles/$p/panel" "$ARC_HOME/profiles/$p/lights"; : > "$ARC_HOME/profiles/$p/panel/panel.bin"; : > "$ARC_HOME/profiles/$p/lights/lights.bin"; done
cat > "$T/bin/systemctl" <<'EOF'
#!/bin/sh
echo "$*" >> "$HOME/systemctl.log"
case "$*" in *is-active*) exit 1 ;; *is-enabled*) echo enabled ;; esac
exit 0
EOF
chmod +x "$T/bin/systemctl"; export PATH="$T/bin:$PATH"
cur() { readlink "$ARC_HOME/current" 2>/dev/null || echo none; }

# ------------------------------------------------ use: the link always resolves while switching
"$ARCTL" use "$A" >/dev/null
( i=0; while [ $i -lt 150 ] && "$ARCTL" use "$B" >/dev/null && "$ARCTL" use "$A" >/dev/null; do i=$((i + 1)); done; : > "$T/done" ) &
miss=0; reads=0
while [ ! -e "$T/done" ]; do
  [ -e "$ARC_HOME/current/panel/panel.bin" ] || miss=$((miss + 1)); reads=$((reads + 1))
done
wait
prop use-atomic-swap "$miss" "$reads reads of current/panel/panel.bin during 300 switches: $miss failed to resolve"

# ------------------------------------------------ use: two at once (the second lands while the first is between ln and mv)
cat > "$T/bin/mv" <<EOF
#!/bin/sh
if [ -z "\${INNER:-}" ] && [ "\$1" = -T ]; then INNER=1 "$ARCTL" use "$B" >/dev/null 2>&1; fi
exec /bin/mv "\$@"
EOF
chmod +x "$T/bin/mv"
"$ARCTL" use "$A" > "$T/out" 2>&1; rc=$?
rm "$T/bin/mv"
[ $rc = 0 ] && [ "$(cur)" = "profiles/$A" ]; prop use-concurrent $? "outer 'use $A' with 'use $B' run inside its swap: exit $rc, current -> $(cur) ($(tr '\n' ' ' < "$T/out"))"

# ------------------------------------------------ bad names and times are refused and change nothing
"$ARCTL" use "$A" >/dev/null
before=$(cur); ls "$HOME/.config/systemd/user" > "$T/units.before" 2>/dev/null || : > "$T/units.before"
accepted=""
for n in "../profiles/$A" "./$A" "$A $B" "-$A" .hidden '' 'a/b' 'x;y'; do
  "$ARCTL" use "$n" >/dev/null 2>&1 && accepted="$accepted use:'$n'"
  "$ARCTL" schedule add 07:00 "$n" >/dev/null 2>&1 && accepted="$accepted add:'$n'"
done
for t in 7:00 24:00 07:60 '07:00 x' ../../x ''; do
  "$ARCTL" schedule add "$t" "$A" >/dev/null 2>&1 && accepted="$accepted add-time:'$t'"
done
mkdir -p "$HOME/.config/systemd/user/arc-at-"; : > "$T/victim.timer"
"$ARCTL" schedule remove "/../../../../../victim" >/dev/null 2>&1 && accepted="$accepted remove:path"
[ -e "$T/victim.timer" ] || accepted="$accepted (removed a file outside the units dir)"
rmdir "$HOME/.config/systemd/user/arc-at-"
ls "$HOME/.config/systemd/user" > "$T/units.after" 2>/dev/null || : > "$T/units.after"
[ -z "$accepted" ] && [ "$(cur)" = "$before" ] && cmp -s "$T/units.before" "$T/units.after"
prop arctl-rejects-bad-input $? "accepted:${accepted:- none}; current $(cur); units unchanged: $(cmp -s "$T/units.before" "$T/units.after" && echo yes || echo no)"

# ------------------------------------------------ schedule: Bogota wall-clock time, listed back
"$ARCTL" schedule add 07:30 "$B" >/dev/null
tm="$HOME/.config/systemd/user/arc-at-0730.timer"
cal=$(sed -n 's/^OnCalendar=//p' "$tm")
norm=$(TZ=UTC systemd-analyze calendar --iterations=2 "$cal" 2>&1)
utc=$(echo "$norm" | sed -n 's/.*Next elapse: [A-Za-z]* [0-9-]* \([0-9:]*\) UTC.*/\1/p' | head -1)
listed=$("$ARCTL" schedule list | grep 07:30)
"$ARCTL" schedule remove 07:30 >/dev/null
[ "$utc" = 12:30:00 ] && echo "$listed" | grep -q "07:30 America/Bogota -> $B" && [ ! -e "$tm" ]
prop schedule-bogota $? "OnCalendar=$cal fires at $utc UTC (Bogota is UTC-5, no DST); listed as '$listed'; removed"

rm -rf "$T"
exit $fails

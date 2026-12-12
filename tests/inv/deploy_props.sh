#!/bin/sh
# Exercise the build-side deploy with local stand-ins for both transports.
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
mkdir -p "$t/bin" "$t/profiles/new" "$t/profiles/live"
cat > "$t/bin/ssh" <<'EOF'
#!/bin/sh
case "$2" in
    "[ -d "*"/new ]") exit 1 ;;
    "[ -d "*"/live ]") exit 0 ;;
esac
exit 0
EOF
cat > "$t/bin/rsync" <<'EOF'
#!/bin/sh
case "$*" in
    *"/.new.new/"|*"/.live.new/") printf '%s\n' "$*" >> "$TRANSFERS" ;;
esac
EOF
chmod +x "$t/bin/ssh" "$t/bin/rsync"
ln -s "$(command -v dirname)" "$t/bin/dirname"
ln -s "$(command -v basename)" "$t/bin/basename"
PATH="$t/bin" TRANSFERS="$t/log" ./arctl deploy fixture "$t/profiles"
if [ "$(wc -l < "$t/log")" -eq 2 ] &&
    grep '/.live.new/$' "$t/log" | grep -q -- '--link-dest=../live ' &&
    grep '/.new.new/$' "$t/log" | grep -qv -- '--link-dest'; then
    echo 'PASS deploy-link-dest only an existing profile supplies hard links'
else
    echo 'FAIL deploy-link-dest unexpected profile transfers'
    cat "$t/log"
    exit 1
fi

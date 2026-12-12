#!/bin/sh
# Run as the player user. No root writes, service restarts or network access.
set -eu
cd "$(dirname "$0")"
[ "$(uname -sm)" = "Linux x86_64" ] || { echo 'Requires Linux x86_64' >&2; exit 1; }
bin=$HOME/.local/bin
user=$HOME/.config/systemd/user
data=$HOME/.local/share/arc
mkdir -p "$bin" "$user" "$data/system" "$data/profiles"
for f in bin/*; do
    dest=$bin/${f##*/}
    install -m 755 "$f" "$dest.new.$$"
    mv -f "$dest.new.$$" "$dest"
done
install -m 644 units/*.service "$user/"
install -m 644 units/system/*.service udev/*.rules "$data/system/"
echo "Installed to $bin. To refresh running players: systemctl --user daemon-reload && $bin/arctl restart-changed"

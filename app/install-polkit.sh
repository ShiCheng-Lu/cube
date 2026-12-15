#!/bin/sh
# Installs the polkit rules in polkit/ for the user the app runs as: joining
# Wi-Fi networks (50-cube-wifi.rules) and SHUT DOWN (50-cube-poweroff.rules).
# They take effect at once; run it again to change the user.
#
#   sh install-polkit.sh            # for you
#   sh install-polkit.sh <user>     # for someone else
set -eu

user="${1:-${SUDO_USER:-$(id -un)}}"
case "$user" in
    ''|*[!A-Za-z0-9._-]*) echo "not a user name: '$user'" >&2; exit 1 ;;
esac
if ! id "$user" >/dev/null 2>&1; then
    echo "no such user: $user" >&2
    exit 1
fi

dest=/etc/polkit-1/rules.d
if [ ! -d "$dest" ]; then
    # Polkit before 0.106 (e.g. Bullseye) reads .pkla files instead
    echo "$dest doesn't exist: this polkit is too old for .rules files" >&2
    exit 1
fi

sudo=""
[ "$(id -u)" -eq 0 ] || sudo=sudo
here="$(cd "$(dirname "$0")" && pwd)"
for rules in "$here"/polkit/*.rules; do
    name="$(basename "$rules")"
    sed "s|@USER@|$user|g" "$rules" | $sudo tee "$dest/$name" >/dev/null
    $sudo chmod 644 "$dest/$name"
    echo "installed $dest/$name for $user"
done

#!/usr/bin/env bash
# Runs the GTK app as it looks on KDE with the Breeze theme, from any desktop: Breeze's icons,
# and light or dark as Plasma asks for. The desktop's own theme and settings aren't changed.
#
#   scripts/run-breeze.sh [light|dark] [<kithsong>] [the app's arguments...]
#
# With no binary it takes the newest Linux build in build/. With no arguments for the app it
# opens the demo library with a track on show, for the colours behind the top bar and sidebar.
# Settings and library are the test's own, in build/breeze (delete it to start again).
#
# Needs a Wayland session: on X11 the desktop's icon theme wins over this one.
#
# Not all of Plasma: the window's buttons, the accent colour and the fonts are still this
# desktop's. Breeze's icons are the installed ones, or else come from Debian's or Ubuntu's
# package, unpacked into build/breeze without installing it.
set -euo pipefail

[[ -n "${WAYLAND_DISPLAY:-}" ]] || echo "warning: not a Wayland session, so the icons may not be Breeze's." >&2

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
dir="$root/build/breeze"
scheme=light
if [[ "${1:-}" == light || "${1:-}" == dark ]]; then
    scheme="$1"
    shift
fi
if [[ -n "${1:-}" && "$1" != -* ]]; then
    exe="$(realpath -e -- "$1")"
    shift
else
    exe="$(ls -t "$root"/build/*/desktop/linux/kithsong 2>/dev/null | head -n1 || true)"
    [[ -n "$exe" ]] || { echo "No Linux build in build/: build the linux-gtk preset first." >&2; exit 1; }
fi
(( $# )) || set -- --demo-library --demo-playing "Copperline#1@1:02"

icons=breeze
[[ "$scheme" == dark ]] && icons=breeze-dark
data="${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
if [[ ! -d "/usr/share/icons/$icons" ]]; then
    if [[ ! -d "$dir/root/usr/share/icons/$icons" ]]; then
        command -v apt-get >/dev/null || { echo "Install the Breeze icon theme first." >&2; exit 1; }
        echo "Fetching Breeze's icons into $dir" >&2
        mkdir -p "$dir/deb" "$dir/root"
        # Its name since KDE Frameworks 6, then the one before.
        (cd "$dir/deb" && { apt-get download kf6-breeze-icon-theme || apt-get download breeze-icon-theme; }) >&2
        for deb in "$dir"/deb/*.deb; do dpkg-deb -x "$deb" "$dir/root"; done
        [[ -d "$dir/root/usr/share/icons/$icons" ]] || { echo "The package has no $icons icons." >&2; exit 1; }
    fi
    data="$dir/root/usr/share:$data"
fi

config="$dir/config-$scheme"
mkdir -p "$config/glib-2.0/settings"
cat >"$config/glib-2.0/settings/keyfile" <<KEYS
[org/gnome/desktop/interface]
icon-theme='$icons'
color-scheme='prefer-$scheme'
KEYS
# Settings from that file, rather than this desktop's through its portal.
exec env XDG_CONFIG_HOME="$config" XDG_DATA_DIRS="$data" GSETTINGS_BACKEND=keyfile \
    ADW_DISABLE_PORTAL=1 GDK_DEBUG=no-portals "$exe" "$@"

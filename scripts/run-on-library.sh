#!/usr/bin/env bash
# Runs a build of the GTK app on a real library without changing it: the app sees the folder as
# its own and can play, edit and delete, but what it writes goes to a layer in memory that's gone
# when it quits. The rest of the disk is read-only to it, and it has no network, so nothing syncs
# or scrobbles.
#
#   scripts/run-on-library.sh [<library folder>] [<kithsong>]
#
# With no folder it takes the installed app's library, and with no binary the newest Linux build in
# build/. Settings are fresh each time. Quit Kithsong first.
#
# Needs bubblewrap 0.11 or newer.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
library="${1:-}"
exe="${2:-}"

if [[ -z "$library" ]]; then
    for settings in ~/.var/app/ng.kithso.Kithsong/config/kithsong/settings.json "${XDG_CONFIG_HOME:-$HOME/.config}/kithsong/settings.json"; do
        [[ -f "$settings" ]] || continue
        library="$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1])).get("library_dir", ""))' "$settings")"
        [[ -n "$library" ]] && break
    done
fi
[[ -f "$library/library.db" ]] || { echo "No Kithsong library in '$library'." >&2; exit 1; }
library="$(realpath -e -- "$library")"
if [[ -z "$exe" ]]; then
    exe="$(ls -t "$root"/build/*/desktop/linux/kithsong 2>/dev/null | head -n1 || true)"
fi
[[ -x "$exe" ]] || { echo "No Linux build in build/: build the linux-gtk preset first." >&2; exit 1; }
exe="$(realpath -e -- "$exe")"
bwrap --help 2>&1 | grep -q -- --tmp-overlay || { echo "Needs bubblewrap 0.11 or newer." >&2; exit 1; }
# One of each runs at a time, and the installed one may be writing to this library.
for id in ng.kithso.Kithsong ng.kithso.Kithsong.Debug; do
    if gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
        --method org.freedesktop.DBus.NameHasOwner "$id" 2>/dev/null | grep -q true; then
        echo "Kithsong is open. Quit it first." >&2
        exit 1
    fi
done

# A build in the checkout keeps its settings in kithsong-debug, an installed one in kithsong.
home=/tmp/kithsong-on-library
settings="$(python3 -c 'import json, sys; print(json.dumps({"library_dir": sys.argv[1]}))' "$library")"
exec 3<<<"$settings" 4<<<"$settings"
exec bwrap --die-with-parent --ro-bind / / --dev-bind /dev /dev --proc /proc --unshare-net \
    --tmpfs /tmp --ro-bind-try /tmp/.X11-unix /tmp/.X11-unix \
    --overlay-src "$library" --tmp-overlay "$library" \
    --dir "$home/config/kithsong" --dir "$home/config/kithsong-debug" --dir "$home/cache" --dir "$home/data" \
    --file 3 "$home/config/kithsong/settings.json" --file 4 "$home/config/kithsong-debug/settings.json" \
    --setenv XDG_CONFIG_HOME "$home/config" --setenv XDG_CACHE_HOME "$home/cache" --setenv XDG_DATA_HOME "$home/data" \
    "$exe"

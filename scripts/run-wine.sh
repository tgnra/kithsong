#!/usr/bin/env bash
# Runs the Windows app under Wine, to look over it from Linux. A basic check, not a stand-in for
# Windows: there's no Mica, and Wine draws the title bar and the standard controls its own way.
#
#   scripts/run-wine.sh [<kithsong.exe>] [the app's arguments...]
#
# With no exe it takes the newest of the windows-x64-cross preset's builds in build/. Try
# --demo-library for something to look at, and KITHSONG_THEME=dark or light. A build inside the
# checkout runs as a source run: its library is a throwaway one (kithcore/source_run.h).
#
# Everything is in a Wine prefix of its own, build/wine (or $KITHSONG_WINEPREFIX), made the first
# time: ~/.wine isn't used, and the prefix's Music and other folders are its own, not links to
# yours. It gets a font of icons in place of Segoe Fluent Icons (scripts/wine-icons.py) and
# stand-ins for Segoe UI. Delete the folder to start again.
#
# Needs wine, and python3 with venv: fontTools comes from PyPI into the prefix's folder. Without
# it the app runs with boxes for icons. Text is in Noto Sans CJK if installed, else Liberation Sans.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
command -v wine >/dev/null || { echo "wine isn't installed." >&2; exit 1; }

if [[ "${1:-}" == *.exe ]]; then
    exe="$(realpath -e -- "$1")"
    shift
else
    exe="$(ls -t "$root"/build/*windows*/desktop/windows/kithsong.exe 2>/dev/null | head -n1 || true)"
    [[ -n "$exe" ]] || { echo "No Windows build: cmake --workflow or --build the windows-x64-cross preset first." >&2; exit 1; }
fi

dir="${KITHSONG_WINEPREFIX:-$root/build/wine}"
export WINEPREFIX="$dir/prefix"
# No .NET or HTML engine to install, and no menu entries on this desktop.
export WINEDLLOVERRIDES="mscoree,mshtml=;winemenubuilder.exe="
export WINEDEBUG="${WINEDEBUG:-fixme-all}"

setup() {
    echo "Setting up Wine in $dir" >&2
    mkdir -p "$dir"
    WINEDEBUG=-all wineboot -i >/dev/null 2>&1
    WINEDEBUG=-all wineserver -w
    # Wine links the user's folders to the real ones, which a test shouldn't write to.
    local link
    for link in "$WINEPREFIX"/drive_c/users/*/*; do
        [[ -L "$link" ]] && rm "$link" && mkdir "$link"
    done

    if python3 -m venv "$dir/venv" && "$dir/venv/bin/pip" -q install fonttools; then
        "$dir/venv/bin/python" "$root/scripts/wine-icons.py" "$WINEPREFIX/drive_c/windows/Fonts/kithsong-wine-icons.ttf"
    else
        echo "warning: no fontTools, so no icons." >&2
    fi

    # One font for everything, so it's one with Japanese and the like in it if there is one.
    local face="Liberation Sans"
    [[ -n "$(fc-list "Noto Sans CJK JP" 2>/dev/null)" ]] && face="Noto Sans CJK JP"
    # MessageFont is a LOGFONTW: Segoe UI at 9 pt, as Windows has it.
    python3 - "$face" >"$dir/setup.reg" <<'PY'
import struct
import sys
face = sys.argv[1]
font = struct.pack("<5l8B64s", -12, 0, 0, 0, 400, 0, 0, 0, 1, 0, 0, 0, 0, "Segoe UI".encode("utf-16-le"))
font_hex = ",".join(f"{x:02x}" for x in font)
print(f"""Windows Registry Editor Version 5.00

[HKEY_CURRENT_USER\\Software\\Wine\\Fonts\\Replacements]
"Segoe UI"="{face}"
"Segoe UI Semibold"="{face}"
"Segoe UI Variable"="{face}"

[HKEY_CURRENT_USER\\Control Panel\\Desktop]
"FontSmoothing"="2"
"FontSmoothingType"=dword:00000002
"FontSmoothingGamma"=dword:00000578
"FontSmoothingOrientation"=dword:00000001

[HKEY_CURRENT_USER\\Control Panel\\Desktop\\WindowMetrics]
"MessageFont"=hex:{font_hex}
""")
PY
    WINEDEBUG=-all wine regedit /S "$dir/setup.reg" >/dev/null 2>&1
    WINEDEBUG=-all wineserver -w
    touch "$dir/ready"
}

[[ -f "$dir/ready" ]] || setup
exec wine "$exe" "$@"

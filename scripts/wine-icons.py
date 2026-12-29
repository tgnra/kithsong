#!/usr/bin/env python3
"""Makes a font with the icons the Windows app takes from Segoe Fluent Icons, which Wine doesn't
have, out of the Adwaita icons on this machine. For scripts/run-wine.sh, which runs it.

  wine-icons.py <out.ttf> [<Adwaita's symbolic folder>]

Needs fontTools. The result is for testing here, not for shipping. A glyph the app uses that
isn't listed below shows as an empty box: add it.
"""
import re
import sys
from pathlib import Path

from fontTools.fontBuilder import FontBuilder
from fontTools.pens.cu2quPen import Cu2QuPen
from fontTools.pens.transformPen import TransformPen
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.svgLib.path import SVGPath

FAMILY = "Segoe Fluent Icons"  # the name theme_icon_face() asks for
EM = 2048
ICONS = {
    0xE710: "list-add", 0xE711: "window-close", 0xE712: "view-more", 0xE713: "applications-system",
    0xE721: "system-search", 0xE72B: "go-previous", 0xE72C: "view-refresh", 0xE73E: "object-select",
    0xE74F: "audio-volume-muted", 0xE767: "audio-volume-high", 0xE768: "media-playback-start",
    0xE769: "media-playback-pause", 0xE76B: "go-previous", 0xE76C: "go-next", 0xE76F: "list-drag-handle",
    0xE77B: "avatar-default", 0xE7BA: "dialog-warning", 0xE80F: "go-home", 0xE838: "folder-open",
    0xE892: "media-skip-backward", 0xE893: "media-skip-forward", 0xE895: "view-refresh",
    0xE8B1: "media-playlist-shuffle", 0xE8B5: "list-add", 0xE8BB: "window-close", 0xE8D6: "folder-music",
    0xE8EA: "phone", 0xE8F1: "folder", 0xE8FD: "view-list", 0xE90B: "view-list", 0xE93C: "media-optical",
    0xE945: "starred", 0xE946: "help-about", 0xE977: "computer", 0xE992: "audio-volume-low",
    0xE993: "audio-volume-low", 0xE994: "audio-volume-medium", 0xE995: "audio-volume-high",
    0xE9D2: "x-office-spreadsheet",
}


def glyph(svg: Path):
    text = svg.read_text()
    box = re.search(r'viewBox="([^"]+)"', text)
    x, y, w, h = map(float, box.group(1).split()) if box else (0, 0, 16, 16)
    pen = TTGlyphPen(None)
    scale = EM / max(w, h)
    # SVG's y runs down and a font's up, which also turns the outlines the way TrueType has them.
    flipped = TransformPen(Cu2QuPen(pen, max_err=2), (scale, 0, 0, -scale, -x * scale, (y + h) * scale))
    SVGPath(str(svg)).draw(flipped)
    return pen.glyph()


def main():
    out = Path(sys.argv[1])
    icons = Path(sys.argv[2] if len(sys.argv) > 2 else "/usr/share/icons/Adwaita/symbolic")
    empty = TTGlyphPen(None).glyph()
    glyphs, cmap = {".notdef": empty}, {}
    for code, name in ICONS.items():
        svg = next(icons.glob(f"*/{name}-symbolic.svg"), None)
        if not svg:
            print(f"wine-icons: no {name}-symbolic.svg in {icons}", file=sys.stderr)
            continue
        cmap[code] = f"uni{code:04X}"
        glyphs[cmap[code]] = glyph(svg)
    font = FontBuilder(EM, isTTF=True)
    font.setupGlyphOrder(list(glyphs))
    font.setupCharacterMap(cmap)
    font.setupGlyf(glyphs)
    font.setupHorizontalMetrics({n: (EM, getattr(g, "xMin", 0) or 0) for n, g in glyphs.items()})
    font.setupHorizontalHeader(ascent=EM, descent=0)
    font.setupNameTable({"familyName": FAMILY, "styleName": "Regular", "fullName": FAMILY, "psName": "KithsongWineIcons"})
    font.setupOS2(sTypoAscender=EM, sTypoDescender=0, usWinAscent=EM, usWinDescent=0)
    font.setupPost()
    font.save(out)


main()

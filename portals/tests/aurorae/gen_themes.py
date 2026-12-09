#!/usr/bin/env python3
"""Generate the Portals / PortalsDark Aurorae window-decoration themes.

    python3 tests/aurorae/gen_themes.py

writes share/aurorae/themes/{Portals,PortalsDark}/ (metadata.desktop, <Name>rc,
decoration.svg and the button SVGs). The generated files are committed; this
script exists so both themes stay geometrically identical.

Format (checked against KWin Plasma/6.3 src/plugins/kdecorations/aurorae):
  * a theme is found via aurorae/themes/<Name>/metadata.desktop and loaded when
    aurorae/themes/<Name>/<Name>rc exists; the kwinrc theme id is
    "__aurorae__svg__<Name>".
  * colours etc. live in [General], all sizes in [Layout] (themeconfig.cpp).
  * decoration.svg is a KSvg FrameSvg with prefixes "decoration" and
    "decoration-inactive" -> elements <prefix>-{topleft,top,topright,left,
    center,right,bottomleft,bottom,bottomright}.
  * every button is a FrameSvg drawn with prefixes active / hover / pressed /
    inactive / deactivated (+ optional *-inactive); with only "<prefix>-center"
    present the centre element is stretched over the whole button.
  * the padding area of decoration.svg becomes the window shadow.
"""
import os

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
THEMES_DIR = os.path.join(ROOT, "share", "aurorae", "themes")

# ---- geometry (px at 96 dpi) -------------------------------------------------
P = 16          # padding on every side: room for the shadow
T = 32          # title bar height
R = 8           # top corner radius
SIDE = R        # left/right frame element width beyond the padding (covers the radius)
B = 4           # bottom frame element height beyond the padding (= KWin "Normal" border)
BW, BH = 46, 32  # caption button size
EDGE = 32       # length of stretchable edge / centre elements

THEMES = {
    "Portals": dict(
        name="Portals", comment="Portals Autumn window title bars (light)",
        bar="#E9D7C0", text="#3B2717", outline="#CDB79C",
        ibar="#F0E4D4", itext="#7A5C43", ioutline="#DDCDB9",
        hover=("#3B2717", 0.09), pressed=("#3B2717", 0.05),
        ihover=("#3B2717", 0.07),
        shadow=0.22, ishadow=0.13,
    ),
    "PortalsDark": dict(
        name="Portals Dark", comment="Portals Autumn window title bars (dark)",
        bar="#33231A", text="#F3E6D6", outline="#4E3A2C",
        ibar="#2B1D14", itext="#B79C82", ioutline="#3E2C20",
        hover=("#F3E6D6", 0.09), pressed=("#F3E6D6", 0.05),
        ihover=("#F3E6D6", 0.07),
        shadow=0.45, ishadow=0.30,
    ),
}
CLOSE_RED = "#C42B1C"


def rgb(hexcol):
    h = hexcol.lstrip("#")
    return ",".join(str(int(h[i:i + 2], 16)) for i in (0, 2, 4))


def svg_doc(width, height, body, defs=""):
    return (f'<?xml version="1.0" encoding="UTF-8"?>\n'
            f'<svg xmlns="http://www.w3.org/2000/svg" version="1.1" '
            f'width="{width}" height="{height}" viewBox="0 0 {width} {height}">\n'
            f'<defs>\n{defs}</defs>\n{body}</svg>\n')


# ---- decoration.svg ----------------------------------------------------------
SHADOW_STOPS = [(0.0, 1.0), (0.25, 0.55), (0.5, 0.22), (0.75, 0.06), (1.0, 0.0)]


def stops(alpha, inner=0.0):
    """Shadow fall-off; `inner` = gradient offset where the window edge is."""
    out = []
    if inner > 0:
        out.append(f'<stop offset="0" stop-color="#000" stop-opacity="{alpha:.3f}"/>')
    for t, k in SHADOW_STOPS:
        off = inner + (1 - inner) * t
        out.append(f'<stop offset="{off:.4f}" stop-color="#000" stop-opacity="{alpha * k:.3f}"/>')
    return "".join(out)


def decoration_svg(c):
    defs, body = [], []
    # elements are laid out in two rows (active, inactive), 3x3 grid each,
    # separated by gaps so that their bounding boxes never touch.
    LW = P + SIDE          # left / right element width
    TH = P + T             # top row height
    BHh = B + P            # bottom row height
    GAP = 10
    cols = [(0, LW), (LW + GAP, EDGE), (LW + GAP + EDGE + GAP, LW)]
    rows = [(0, TH), (TH + GAP, EDGE), (TH + GAP + EDGE + GAP, BHh)]
    set_h = rows[2][0] + BHh + 2 * GAP
    total_w = cols[2][0] + LW

    for si, (prefix, bar, outline, sh) in enumerate([
            ("decoration", c["bar"], c["outline"], c["shadow"]),
            ("decoration-inactive", c["ibar"], c["ioutline"], c["ishadow"])]):
        oy0 = si * set_h

        def el(name, col, row, parts):
            ox, w = cols[col]
            oy, h = rows[row]
            oy += oy0
            gid = f"{prefix}-{name}"
            # transparent rect pins the element's bounding box to w x h
            inner = [f'<rect x="{ox}" y="{oy}" width="{w}" height="{h}" fill="#000" fill-opacity="0"/>']
            inner += [p(ox, oy, w, h) for p in parts]
            body.append(f'<g id="{gid}">' + "".join(inner) + "</g>\n")

        def lin(gid, x1, y1, x2, y2):
            defs.append(f'<linearGradient id="{gid}" gradientUnits="userSpaceOnUse" '
                        f'x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}">{stops(sh)}</linearGradient>\n')
            return f"url(#{gid})"

        def rad(gid, cx, cy, r0, r1):
            defs.append(f'<radialGradient id="{gid}" gradientUnits="userSpaceOnUse" '
                        f'cx="{cx}" cy="{cy}" r="{r1}" fx="{cx}" fy="{cy}">'
                        f'{stops(sh, r0 / r1)}</radialGradient>\n')
            return f"url(#{gid})"

        g = f"g{si}"
        # -- top left: shadow ring around the rounded corner + rounded bar corner
        def topleft(ox, oy, w, h):
            cx, cy = ox + P + R, oy + P + R
            f = rad(f"{g}tl", cx, cy, R, R + P)
            return (f'<rect x="{ox}" y="{oy}" width="{P + R}" height="{P + R}" fill="{f}"/>'
                    f'<rect x="{ox}" y="{oy + P + R}" width="{P}" height="{h - P - R}" fill="{lin(g + "tll", ox + P, 0, ox, 0)}"/>'
                    f'<path d="M{ox + P},{oy + h} V{cy} A{R},{R} 0 0 1 {cx},{oy + P} H{ox + w} V{oy + h} Z" fill="{bar}"/>'
                    f'<path d="M{ox + P},{oy + h} V{cy} A{R},{R} 0 0 1 {cx},{oy + P} H{ox + w} V{oy + P + 1} '
                    f'H{cx} A{R - 1},{R - 1} 0 0 0 {ox + P + 1},{cy} V{oy + h} Z" fill="{outline}"/>')

        def topright(ox, oy, w, h):
            cx, cy = ox + w - P - R, oy + P + R
            f = rad(f"{g}tr", cx, cy, R, R + P)
            return (f'<rect x="{ox + w - P - R}" y="{oy}" width="{P + R}" height="{P + R}" fill="{f}"/>'
                    f'<rect x="{ox + w - P}" y="{oy + P + R}" width="{P}" height="{h - P - R}" fill="{lin(g + "trr", ox + w - P, 0, ox + w, 0)}"/>'
                    f'<path d="M{ox + w - P},{oy + h} V{cy} A{R},{R} 0 0 0 {cx},{oy + P} H{ox} V{oy + h} Z" fill="{bar}"/>'
                    f'<path d="M{ox + w - P},{oy + h} V{cy} A{R},{R} 0 0 0 {cx},{oy + P} H{ox} V{oy + P + 1} '
                    f'H{cx} A{R - 1},{R - 1} 0 0 1 {ox + w - P - 1},{cy} V{oy + h} Z" fill="{outline}"/>')

        def top(ox, oy, w, h):
            return (f'<rect x="{ox}" y="{oy}" width="{w}" height="{P}" fill="{lin(g + "t", 0, oy + P, 0, oy)}"/>'
                    f'<rect x="{ox}" y="{oy + P}" width="{w}" height="{h - P}" fill="{bar}"/>'
                    f'<rect x="{ox}" y="{oy + P}" width="{w}" height="1" fill="{outline}"/>')

        def left(ox, oy, w, h):
            return (f'<rect x="{ox}" y="{oy}" width="{P}" height="{h}" fill="{lin(g + "l", ox + P, 0, ox, 0)}"/>'
                    f'<rect x="{ox + P}" y="{oy}" width="{w - P}" height="{h}" fill="{bar}"/>'
                    f'<rect x="{ox + P}" y="{oy}" width="1" height="{h}" fill="{outline}"/>')

        def right(ox, oy, w, h):
            return (f'<rect x="{ox + w - P}" y="{oy}" width="{P}" height="{h}" fill="{lin(g + "r", ox + w - P, 0, ox + w, 0)}"/>'
                    f'<rect x="{ox}" y="{oy}" width="{w - P}" height="{h}" fill="{bar}"/>'
                    f'<rect x="{ox + w - P - 1}" y="{oy}" width="1" height="{h}" fill="{outline}"/>')

        def center(ox, oy, w, h):
            return f'<rect x="{ox}" y="{oy}" width="{w}" height="{h}" fill="{bar}"/>'

        def bottom(ox, oy, w, h):
            return (f'<rect x="{ox}" y="{oy + B}" width="{w}" height="{P}" fill="{lin(g + "b", 0, oy + B, 0, oy + B + P)}"/>'
                    f'<rect x="{ox}" y="{oy}" width="{w}" height="{B}" fill="{bar}"/>'
                    f'<rect x="{ox}" y="{oy + B - 1}" width="{w}" height="1" fill="{outline}"/>')

        def bottomleft(ox, oy, w, h):
            cx, cy = ox + P, oy + B
            return (f'<rect x="{ox}" y="{oy}" width="{P}" height="{B}" fill="{lin(g + "bll", ox + P, 0, ox, 0)}"/>'
                    f'<rect x="{ox}" y="{oy + B}" width="{P}" height="{P}" fill="{rad(g + "bl", cx, cy, 0, P)}"/>'
                    f'<rect x="{ox + P}" y="{oy + B}" width="{w - P}" height="{P}" fill="{lin(g + "blb", 0, oy + B, 0, oy + B + P)}"/>'
                    f'<rect x="{ox + P}" y="{oy}" width="{w - P}" height="{B}" fill="{bar}"/>'
                    f'<rect x="{ox + P}" y="{oy}" width="1" height="{B}" fill="{outline}"/>'
                    f'<rect x="{ox + P}" y="{oy + B - 1}" width="{w - P}" height="1" fill="{outline}"/>')

        def bottomright(ox, oy, w, h):
            cx, cy = ox + w - P, oy + B
            return (f'<rect x="{ox + w - P}" y="{oy}" width="{P}" height="{B}" fill="{lin(g + "brr", ox + w - P, 0, ox + w, 0)}"/>'
                    f'<rect x="{ox + w - P}" y="{oy + B}" width="{P}" height="{P}" fill="{rad(g + "br", cx, cy, 0, P)}"/>'
                    f'<rect x="{ox}" y="{oy + B}" width="{w - P}" height="{P}" fill="{lin(g + "brb", 0, oy + B, 0, oy + B + P)}"/>'
                    f'<rect x="{ox}" y="{oy}" width="{w - P}" height="{B}" fill="{bar}"/>'
                    f'<rect x="{ox + w - P - 1}" y="{oy}" width="1" height="{B}" fill="{outline}"/>'
                    f'<rect x="{ox}" y="{oy + B - 1}" width="{w - P}" height="1" fill="{outline}"/>')

        el("topleft", 0, 0, [topleft])
        el("top", 1, 0, [top])
        el("topright", 2, 0, [topright])
        el("left", 0, 1, [left])
        el("center", 1, 1, [center])
        el("right", 2, 1, [right])
        el("bottomleft", 0, 2, [bottomleft])
        el("bottom", 1, 2, [bottom])
        el("bottomright", 2, 2, [bottomright])

    # tile-free rendering of the stretchable edges (KSvg FrameSvg hint)
    body.append(f'<rect id="hint-stretch-borders" x="{total_w + 10}" y="0" width="4" height="4" fill="#000" fill-opacity="0"/>\n')
    return svg_doc(total_w + 20, 2 * set_h, "".join(body), "".join(defs))


# ---- buttons -----------------------------------------------------------------
def glyph(kind, color, opacity=1.0):
    """1px line glyphs inside a 10x10 box centred in a 46x32 button (local coords)."""
    base = f'fill="none" stroke="{color}" stroke-width="1" stroke-opacity="{opacity}"'
    s = base + ' stroke-linecap="square"'
    x0, y0 = 18, 11
    if kind == "minimize":
        return f'<path d="M{x0},{y0 + 5.5} H{x0 + 10}" {base} stroke-linecap="butt"/>'
    if kind == "maximize":
        return f'<rect x="{x0 + .5}" y="{y0 + .5}" width="9" height="9" rx="1.5" {s}/>'
    if kind == "restore":
        return (f'<rect x="{x0 + .5}" y="{y0 + 2.5}" width="7" height="7" rx="1.2" {s}/>'
                f'<path d="M{x0 + 2.5},{y0 + 2.5} V{y0 + 1.7} Q{x0 + 2.5},{y0 + .5} {x0 + 3.7},{y0 + .5} '
                f'H{x0 + 8.3} Q{x0 + 9.5},{y0 + .5} {x0 + 9.5},{y0 + 1.7} V{y0 + 6.3} '
                f'Q{x0 + 9.5},{y0 + 7.5} {x0 + 8.3},{y0 + 7.5} H{x0 + 7.5}" {base} stroke-linecap="butt"/>')
    if kind == "close":
        return (f'<path d="M{x0 + .5},{y0 + .5} L{x0 + 9.5},{y0 + 9.5} M{x0 + 9.5},{y0 + .5} '
                f'L{x0 + .5},{y0 + 9.5}" {base} stroke-linecap="round"/>')
    if kind == "help":
        return (f'<path d="M{x0 + 2.5},{y0 + 3} Q{x0 + 2.5},{y0 + .5} {x0 + 5},{y0 + .5} '
                f'Q{x0 + 7.5},{y0 + .5} {x0 + 7.5},{y0 + 3} Q{x0 + 7.5},{y0 + 4.7} {x0 + 5},{y0 + 5.6} V{y0 + 7}" {base} stroke-linecap="round"/>'
                f'<circle cx="{x0 + 5}" cy="{y0 + 9.2}" r=".8" fill="{color}" fill-opacity="{opacity}"/>')
    if kind == "alldesktops":   # pin
        return (f'<path d="M{x0 + 3.5},{y0 + .5} H{x0 + 6.5} M{x0 + 4},{y0 + .5} V{y0 + 4.5} L{x0 + 2},{y0 + 6.5} '
                f'H{x0 + 8} L{x0 + 6},{y0 + 4.5} V{y0 + .5} M{x0 + 5},{y0 + 6.5} V{y0 + 9.5}" {s} stroke-linejoin="round"/>')
    if kind == "keepabove":
        return (f'<path d="M{x0 + 1.5},{y0 + 6.5} L{x0 + 5},{y0 + 3} L{x0 + 8.5},{y0 + 6.5}" {s} stroke-linejoin="round"/>'
                f'<path d="M{x0 + .5},{y0 + .5} H{x0 + 9.5}" {base} stroke-linecap="butt"/>')
    if kind == "keepbelow":
        return (f'<path d="M{x0 + 1.5},{y0 + 3.5} L{x0 + 5},{y0 + 7} L{x0 + 8.5},{y0 + 3.5}" {s} stroke-linejoin="round"/>'
                f'<path d="M{x0 + .5},{y0 + 9.5} H{x0 + 9.5}" {base} stroke-linecap="butt"/>')
    if kind == "shade":
        return (f'<path d="M{x0 + .5},{y0 + 1.5} H{x0 + 9.5}" {base} stroke-linecap="butt"/>'
                f'<path d="M{x0 + 1.5},{y0 + 8} L{x0 + 5},{y0 + 4.5} L{x0 + 8.5},{y0 + 8}" {s} stroke-linejoin="round"/>')
    if kind == "appmenu":
        return (f'<path d="M{x0},{y0 + 2.5} H{x0 + 10} M{x0},{y0 + 5.5} H{x0 + 10} M{x0},{y0 + 8.5} H{x0 + 10}" '
                f'{base} stroke-linecap="butt"/>')
    raise ValueError(kind)


def translate_path_numbers(svg_fragment, dx):
    """Shift a local-coordinate fragment horizontally by wrapping it in a group
    (only used inside an element group, whose bbox is pinned by a plain rect)."""
    return f'<g transform="translate({dx},0)">{svg_fragment}</g>'


def button_svg(kind, c):
    is_close = kind == "close"
    states = [
        # prefix, background (colour, opacity) or None, glyph colour, glyph opacity
        ("active", None, c["text"], 1.0),
        ("hover", (CLOSE_RED, 1.0) if is_close else c["hover"], "#FFFFFF" if is_close else c["text"], 1.0),
        ("pressed", (CLOSE_RED, 0.85) if is_close else c["pressed"], "#FFFFFF" if is_close else c["text"], 0.75),
        ("inactive", None, c["itext"], 1.0),
        ("hover-inactive", (CLOSE_RED, 1.0) if is_close else c["ihover"], "#FFFFFF" if is_close else c["itext"], 1.0),
        ("deactivated", None, c["text"], 0.35),
        ("deactivated-inactive", None, c["itext"], 0.35),
    ]
    body = []
    GAP = 10
    for i, (prefix, bg, gcol, gop) in enumerate(states):
        ox = i * (BW + GAP)
        parts = [f'<rect x="{ox}" y="0" width="{BW}" height="{BH}" fill="#000" fill-opacity="0"/>']
        if bg:
            col, op = bg
            if is_close:
                # follow the window's rounded top-right corner (the close button
                # sits flush against it)
                parts.append(f'<path d="M{ox},0 H{ox + BW - R} A{R},{R} 0 0 1 {ox + BW},{R} V{BH} H{ox} Z" '
                             f'fill="{col}" fill-opacity="{op}"/>')
            else:
                parts.append(f'<rect x="{ox}" y="0" width="{BW}" height="{BH}" fill="{col}" fill-opacity="{op}"/>')
        parts.append(translate_path_numbers(glyph(kind, gcol, gop), ox))
        body.append(f'<g id="{prefix}-center">' + "".join(parts) + "</g>\n")
    return svg_doc(len(states) * (BW + GAP), BH, "".join(body))


BUTTONS = ["close", "minimize", "maximize", "restore", "help", "alldesktops",
           "keepabove", "keepbelow", "shade", "appmenu"]


def rc_file(c):
    return f"""[General]
ActiveTextColor={rgb(c['text'])}
InactiveTextColor={rgb(c['itext'])}
TitleAlignment=Left
TitleVerticalAlignment=Center
Animation=100
Shadow=true
UseTextShadow=false
HaloActive=false
HaloInactive=false
DecorationPosition=0

[Layout]
BorderLeft={B}
BorderRight={B}
BorderBottom={B}
BorderTop=0
TitleHeight={T}
TitleEdgeTop=0
TitleEdgeBottom=0
TitleEdgeLeft=10
TitleEdgeRight=0
TitleEdgeTopMaximized=0
TitleEdgeBottomMaximized=0
TitleEdgeLeftMaximized=10
TitleEdgeRightMaximized=0
TitleBorderLeft=8
TitleBorderRight=8
ButtonWidth={BW}
ButtonWidthMinimize={BW}
ButtonWidthMaximizeRestore={BW}
ButtonWidthClose={BW}
ButtonWidthAlldesktops={BW}
ButtonWidthKeepabove={BW}
ButtonWidthKeepbelow={BW}
ButtonWidthShade={BW}
ButtonWidthHelp={BW}
ButtonWidthMenu=16
ButtonWidthAppMenu={BW}
ButtonHeight={BH}
ButtonSpacing=0
ButtonMarginTop=0
ButtonMarginTopMaximized=0
ExplicitButtonSpacer=10
PaddingTop={P}
PaddingBottom={P}
PaddingLeft={P}
PaddingRight={P}
"""


def metadata(theme_id, c):
    return f"""[Desktop Entry]
Name={c['name']}
Comment={c['comment']}
X-KDE-PluginInfo-Author=Portals
X-KDE-PluginInfo-Name={theme_id}
X-KDE-PluginInfo-Version=1.0
X-KDE-PluginInfo-License=GPL-2.0-or-later
X-KDE-PluginInfo-Website=
X-KDE-PluginInfo-EnabledByDefault=true
"""


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def main():
    for theme_id, c in THEMES.items():
        d = os.path.join(THEMES_DIR, theme_id)
        write(os.path.join(d, "metadata.desktop"), metadata(theme_id, c))
        write(os.path.join(d, theme_id + "rc"), rc_file(c))
        write(os.path.join(d, "decoration.svg"), decoration_svg(c))
        for b in BUTTONS:
            write(os.path.join(d, b + ".svg"), button_svg(b, c))
        print("wrote", d)


if __name__ == "__main__":
    main()
